#include "core/mw_fiber.h"

#if MW_OPT_FIBERS

/* ===========================================================================
 * Internal Fiber Header & Callee Helpers (100% Moving-GC Safe)
 * =========================================================================== */

static inline uint32_t fiber_get_state(const MwObjFiber *fib) {
  return mw_hdr_flags(fib->hdr);
}

static inline void fiber_set_state(MwObjFiber *fib, uint32_t state) {
  fib->hdr.word = (fib->hdr.word & ~MW_HDR_FLAGS_MASK) |
                  ((state & 3u) << MW_HDR_FLAGS_SHIFT);
}

static inline uint32_t fiber_get_resume_slot(const MwObjFiber *fib) {
  return mw_hdr_aux24(fib->hdr);
}

static inline void fiber_set_resume_slot(MwObjFiber *fib, uint32_t slot) {
  MW_ASSERT((slot & ~0x00FFFFFFu) == 0u);
  fib->hdr.word = (fib->hdr.word & 0x000000FFu) | (slot << MW_HDR_AUX_SHIFT);
}

static inline const MwObjFn *fiber_callee_fn(const MwVM *vm, MwValue callee) {
  const MwObj *o = mw_as_obj(vm, callee);
  if (mw_hdr_type(o->hdr) == MW_OBJ_FN) {
    return (const MwObjFn *)o;
  }
  MW_ASSERT(mw_hdr_type(o->hdr) == MW_OBJ_CLOSURE);
  return (const MwObjFn *)mw_as_obj(vm, ((const MwObjClosure *)o)->fn);
}

static uint8_t fiber_class_field_base(const MwVM *vm, uint16_t class_id) {
  if (class_id == 0u || !mw_is_obj(vm->class_table)) {
    return 0u;
  }
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  if (class_id >= mw_arr_cap(ct)) {
    return 0u;
  }
  MwValue cv = ((const MwValue *)(ct + 1))[class_id];
  if (!mw_is_obj(cv)) {
    return 0u;
  }
  return ((const MwObjClass *)mw_as_obj(vm, cv))->field_base;
}

/* Keep vm->active_module synced with the newly active fiber's top frame */
static void fiber_sync_active_module(MwVM *vm) {
  if (!mw_is_ram_obj(vm->fiber)) {
    return;
  }
  const MwObjFiber *fib = (const MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber);
  if (fib->exec.frame_count == 0u || !mw_is_ram_obj(fib->exec.frames)) {
    return;
  }
  const MwObjArray *farr = (const MwObjArray *)mw_as_ram_ptr(vm, fib->exec.frames);
  const MwCallFrame *cf = &((const MwCallFrame *)(farr + 1))[fib->exec.frame_count - 1u];
  const MwObjFn *fn = fiber_callee_fn(vm, cf->callee);
  if (mw_is_ram_obj(fn->module)) {
    vm->active_module = fn->module;
  } else {
    uint8_t seg = mw_is_rom_obj(cf->callee) ? mw_rom_seg(cf->callee) : 0u;
    if (seg == 0u && mw_is_ram_obj(cf->callee)) {
      const MwObj *co = mw_as_obj(vm, cf->callee);
      if (mw_hdr_type(co->hdr) == MW_OBJ_CLOSURE && mw_is_rom_obj(((const MwObjClosure *)co)->fn)) {
        seg = mw_rom_seg(((const MwObjClosure *)co)->fn);
      }
    }
    if (seg != 0u) {
      MwValue rm = mw_rom_mod_at(vm, seg);
      if (mw_is_ram_obj(rm)) {
        vm->active_module = rm;
      }
    }
  }
}

/* Allocate a Wren error string, record it on the active fiber, and return false.
 * Safe across compacting GC because mw_vm_exec(vm) is re-dereferenced after alloc. */
static bool fiber_set_error_cstr(MwVM *vm, const char *msg) {
  MwValue s = MW_VAL_NULL;
  if (!mw_make_cstring(vm, msg, &s)) {
    return false;
  }
  mw_vm_exec(vm)->error = s;
  return false;
}

/* Shared switch logic for call / call(v) / try / try(v) / transfer / transfer(v).
 * All validation errors happen BEFORE any state mutation (and before zero-alloc switch). */
static bool fiber_run(MwVM *vm, uint32_t ab, bool is_call, bool is_try, bool has_value,
                      const char *err_aborted, const char *err_finished) {
  MwValue target_val = mw_vm_reg_at(vm, ab)->val;
  if (!mw_is_ram_obj(target_val) ||
      mw_hdr_type(mw_as_ram_ptr(vm, target_val)->hdr) != MW_OBJ_FIBER) {
    return fiber_set_error_cstr(vm, "Receiver must be a fiber.");
  }
  MwValue arg_val = has_value ? mw_vm_reg_at(vm, ab + 1u)->val : MW_VAL_NULL;

  const MwObjFiber *target_ro = (const MwObjFiber *)mw_as_ram_ptr(vm, target_val);
  if (!mw_is_null(target_ro->exec.error)) {
    return fiber_set_error_cstr(vm, err_aborted);
  }
  if (is_call) {
    if (!mw_is_null(target_ro->caller)) {
      return fiber_set_error_cstr(vm, "Fiber has already been called.");
    }
    if (fiber_get_state(target_ro) == MW_FIBER_STATE_ROOT) {
      return fiber_set_error_cstr(vm, "Cannot call root fiber.");
    }
    if (target_val == vm->fiber) {
      return fiber_set_error_cstr(vm, "Fiber has already been called.");
    }
  }
  if (target_ro->exec.frame_count == 0u) {
    return fiber_set_error_cstr(vm, err_finished);
  }

  /* Zero-allocation fiber switch from here on. */
  MwValue cur_val = vm->fiber;
  MwObjFiber *cur = (MwObjFiber *)mw_as_ram_ptr(vm, cur_val);
  MwObjFiber *target = (MwObjFiber *)mw_as_ram_ptr(vm, target_val);

  /* Record the return register slot in the outgoing fiber BEFORE reading target's
   * resume slot so self-transfer (F.transfer(v)) works seamlessly! */
  fiber_set_resume_slot(cur, ab);

  if (is_call) {
    target->caller = cur_val;
    fiber_set_state(target, is_try ? MW_FIBER_STATE_TRY : MW_FIBER_STATE_OTHER);
  }

  MwObjArray *tfarr = (MwObjArray *)mw_as_ram_ptr(vm, target->exec.frames);
  MwCallFrame *frame0 = &mw_arr_frames(tfarr)[0];
  MwObjRawBytes *trb = (MwObjRawBytes *)mw_as_ram_ptr(vm, target->exec.regs);
  MwReg *tregs = (MwReg *)mw_raw_data(trb);

  if (target->exec.frame_count == 1u && frame0->pc_off == 0u) {
    /* Starting fiber for the first time: bind receiver & optional parameter. */
    const MwObjFn *fn = fiber_callee_fn(vm, frame0->callee);
    tregs[fn->num_raw_regs].val = frame0->callee;
    if (fn->arity == 1u) {
      tregs[(uint32_t)fn->num_raw_regs + 1u].val = arg_val;
    }
  } else {
    /* Resuming fiber from yield / call / try / transfer: deliver result value. */
    uint32_t ret_slot = fiber_get_resume_slot(target);
    tregs[ret_slot].val = arg_val;
  }

  vm->fiber = target_val;
  fiber_sync_active_module(vm);
  return true;
}

static bool fiber_yield_impl(MwVM *vm, uint32_t ab, bool has_value) {
  MwValue val = has_value ? mw_vm_reg_at(vm, ab + 1u)->val : MW_VAL_NULL;
  MwObjFiber *cur = (MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber);

  /* Save slot so resuming this yielded fiber writes the resumed value into R[ab]. */
  fiber_set_resume_slot(cur, ab);

  MwValue caller_val = cur->caller;
  cur->caller = MW_VAL_NULL;
  fiber_set_state(cur, MW_FIBER_STATE_OTHER);

  vm->fiber = caller_val;
  if (mw_is_ram_obj(caller_val)) {
    MwObjFiber *caller = (MwObjFiber *)mw_as_ram_ptr(vm, caller_val);
    uint32_t caller_ret_slot = fiber_get_resume_slot(caller);
    mw_vm_reg_at(vm, caller_ret_slot)->val = val;
    fiber_sync_active_module(vm);
  }
  return true;
}

/* ===========================================================================
 * Static Fiber Primitives
 * =========================================================================== */

bool mw_fiber_prim_new(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue fn_arg = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_obj(fn_arg)) {
    return fiber_set_error_cstr(vm, "Argument must be a function.");
  }
  MwObjType t = mw_hdr_type(mw_as_obj(vm, fn_arg)->hdr);
  if (t != MW_OBJ_FN && t != MW_OBJ_CLOSURE) {
    return fiber_set_error_cstr(vm, "Argument must be a function.");
  }

  const MwObjFn *fn = fiber_callee_fn(vm, fn_arg);
  if (fn->arity > 1u) {
    return fiber_set_error_cstr(vm, "Function cannot take more than one parameter.");
  }

  uint32_t num_raw = fn->num_raw_regs;
  uint32_t need_r = num_raw + (uint32_t)fn->arity + 1u;
  if (fn->max_regs > need_r) {
    need_r = fn->max_regs;
  }
  if (need_r < 32u) {
    need_r = 32u;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rfn = mw_root_push(&rs, fn_arg);

  MwValue fib_val = MW_VAL_NULL;
  if (!mw_new_fiber(vm, mw_root_get(&rs, rfn), need_r, 8u, &fib_val)) {
    mw_roots_leave(&rs);
    return false;
  }

  /* Re-dereference everything after allocation! */
  MwValue cal = mw_root_get(&rs, rfn);
  MwObjFiber *fib = (MwObjFiber *)mw_as_ram_ptr(vm, fib_val);
  fiber_set_state(fib, MW_FIBER_STATE_OTHER);

  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, fib->exec.frames);
  MwCallFrame *cf = &mw_arr_frames(farr)[0];
  if (mw_is_obj(cal) && mw_hdr_type(mw_as_obj(vm, cal)->hdr) == MW_OBJ_CLOSURE) {
    uint16_t owner_cid = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, cal));
    cf->owner_class_id = owner_cid;
    cf->field_base = fiber_class_field_base(vm, owner_cid);
  }

  MwObjRawBytes *rrb = (MwObjRawBytes *)mw_as_ram_ptr(vm, fib->exec.regs);
  MwReg *fregs = (MwReg *)mw_raw_data(rrb);
  fregs[num_raw].val = cal;

  mw_vm_reg_at(vm, ab)->val = fib_val;
  mw_roots_leave(&rs);
  return true;
}

bool mw_fiber_prim_current(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = vm->fiber;
  return true;
}

bool mw_fiber_prim_abort(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue msg = mw_vm_reg_at(vm, ab + 1u)->val;
  if (mw_is_null(msg)) {
    /* Aborting with null is a no-op in Wren 0.4! */
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
    return true;
  }
  mw_vm_exec(vm)->error = msg;
  return false;
}

bool mw_fiber_prim_suspend(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwObjFiber *cur = (MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber);
  fiber_set_resume_slot(cur, ab);
  vm->fiber = MW_VAL_NULL;
  return true;
}

bool mw_fiber_prim_yield0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_yield_impl(vm, ab, false);
}

bool mw_fiber_prim_yield1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_yield_impl(vm, ab, true);
}

/* ===========================================================================
 * Instance Fiber Primitives
 * =========================================================================== */

bool mw_fiber_prim_call0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_run(vm, ab, true, false, false,
                   "Cannot call an aborted fiber.",
                   "Cannot call a finished fiber.");
}

bool mw_fiber_prim_call1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_run(vm, ab, true, false, true,
                   "Cannot call an aborted fiber.",
                   "Cannot call a finished fiber.");
}

bool mw_fiber_prim_try0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_run(vm, ab, true, true, false,
                   "Cannot try an aborted fiber.",
                   "Cannot try a finished fiber.");
}

bool mw_fiber_prim_try1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_run(vm, ab, true, true, true,
                   "Cannot try an aborted fiber.",
                   "Cannot try a finished fiber.");
}

bool mw_fiber_prim_transfer0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_run(vm, ab, false, false, false,
                   "Cannot transfer to an aborted fiber.",
                   "Cannot transfer to a finished fiber.");
}

bool mw_fiber_prim_transfer1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return fiber_run(vm, ab, false, false, true,
                   "Cannot transfer to an aborted fiber.",
                   "Cannot transfer to a finished fiber.");
}

bool mw_fiber_prim_transfer_error(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue err = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!fiber_run(vm, ab, false, false, true,
                 "Cannot transfer to an aborted fiber.",
                 "Cannot transfer to a finished fiber.")) {
    return false;
  }
  /* vm->fiber is now the target fiber! */
  if (mw_is_null(err)) {
    return true;
  }
  mw_vm_exec(vm)->error = err;
  return false;
}

bool mw_fiber_prim_error(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue fval = mw_vm_reg_at(vm, ab)->val;
  if (!mw_is_ram_obj(fval) ||
      mw_hdr_type(mw_as_ram_ptr(vm, fval)->hdr) != MW_OBJ_FIBER) {
    return fiber_set_error_cstr(vm, "Receiver must be a fiber.");
  }
  const MwObjFiber *fib = (const MwObjFiber *)mw_as_ram_ptr(vm, fval);
  mw_vm_reg_at(vm, ab)->val = fib->exec.error;
  return true;
}

bool mw_fiber_prim_is_done(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue fval = mw_vm_reg_at(vm, ab)->val;
  if (!mw_is_ram_obj(fval) ||
      mw_hdr_type(mw_as_ram_ptr(vm, fval)->hdr) != MW_OBJ_FIBER) {
    return fiber_set_error_cstr(vm, "Receiver must be a fiber.");
  }
  const MwObjFiber *fib = (const MwObjFiber *)mw_as_ram_ptr(vm, fval);
  bool done = (fib->exec.frame_count == 0u) || !mw_is_null(fib->exec.error);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(done);
  return true;
}

/* ===========================================================================
 * VM Lifecycle Hooks (Return Unwind & Error/Try Propagation)
 * =========================================================================== */

bool mw_fiber_handle_return(MwVM *vm, MwValue ret_val) {
  if (!mw_is_ram_obj(vm->fiber)) {
    return false;
  }
  MwObjFiber *cur = (MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber);
  MwValue caller_val = cur->caller;
  if (!mw_is_ram_obj(caller_val)) {
    return false;
  }

  cur->caller = MW_VAL_NULL;
  fiber_set_state(cur, MW_FIBER_STATE_OTHER);

  vm->fiber = caller_val;
  MwObjFiber *caller = (MwObjFiber *)mw_as_ram_ptr(vm, caller_val);
  uint32_t caller_ret_slot = fiber_get_resume_slot(caller);
  mw_vm_reg_at(vm, caller_ret_slot)->val = ret_val;
  fiber_sync_active_module(vm);
  return true;
}

bool mw_fiber_handle_error(MwVM *vm, MwValue err_val) {
  if (!mw_is_ram_obj(vm->fiber)) {
    return false;
  }

  /* Preserve an error already stored on the active fiber, or supply a non-null fallback */
  if (mw_is_null(err_val)) {
    const MwObjFiber *top = (const MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber);
    if (!mw_is_null(top->exec.error)) {
      err_val = top->exec.error;
    } else {
      MwValue fallback = MW_VAL_NULL;
      if (mw_make_cstring(vm, "Runtime error.", &fallback)) {
        err_val = fallback;
      } else {
        /* Avoid polluting oom_flag on fallback error formatting; use zero-alloc ROM string */
        vm->heap.oom_flag = false;
        err_val = MW_ROM_STR_OOM;
      }
    }
  }

  MwValue cur_val = vm->fiber;
  while (mw_is_ram_obj(cur_val)) {
    MwObjFiber *cur = (MwObjFiber *)mw_as_ram_ptr(vm, cur_val);
    cur->exec.error = err_val;

    if (fiber_get_state(cur) == MW_FIBER_STATE_TRY && mw_is_ram_obj(cur->caller)) {
      MwValue caller_val = cur->caller;
      cur->caller = MW_VAL_NULL;
      fiber_set_state(cur, MW_FIBER_STATE_OTHER);

      vm->fiber = caller_val;
      MwObjFiber *caller = (MwObjFiber *)mw_as_ram_ptr(vm, caller_val);
      uint32_t caller_ret_slot = fiber_get_resume_slot(caller);
      mw_vm_reg_at(vm, caller_ret_slot)->val = err_val;
      fiber_sync_active_module(vm);
      return true;
    }

    MwValue next_caller = cur->caller;
    cur->caller = MW_VAL_NULL;
    if (fiber_get_state(cur) != MW_FIBER_STATE_ROOT) {
      fiber_set_state(cur, MW_FIBER_STATE_OTHER);
    }
    cur_val = next_caller;
  }

  return false;
}

/* ===========================================================================
 * Class Method Binding (MW_CLS_FIBER Static + Instance Primitives)
 * =========================================================================== */

typedef struct {
  const char *sig;
  uint8_t     arity;
  bool        is_static;
} MwFiberBindDesc;

static const MwFiberBindDesc k_fiber_binds[MW_FIBER_PRIM_COUNT] = {
  { "new(_)",           1u, true  },
  { "current",          0u, true  },
  { "abort(_)",         1u, true  },
  { "suspend()",        0u, true  },
  { "yield()",          0u, true  },
  { "yield(_)",         1u, true  },
  { "call()",           0u, false },
  { "call(_)",          1u, false },
  { "try()",            0u, false },
  { "try(_)",           1u, false },
  { "transfer()",       0u, false },
  { "transfer(_)",      1u, false },
  { "transferError(_)", 1u, false },
  { "error",            0u, false },
  { "isDone",           0u, false }
};

bool mw_fiber_bind_all(MwVM *vm, uint32_t prim_base) {
  for (uint32_t i = 0u; i < MW_FIBER_PRIM_COUNT; i++) {
    uint16_t sym = 0u;
    const char *sig = k_fiber_binds[i].sig;
    if (!mw_intern_symbol(vm, (const uint8_t *)sig, strlen(sig), &sym)) {
      return false;
    }
    /* Re-fetch MW_CLS_FIBER after mw_intern_symbol (GC safepoint!) */
    MwValue cls_val = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->class_table))[MW_CLS_FIBER];
    MwValue target_cls = cls_val;
    if (k_fiber_binds[i].is_static) {
      MwValue meta = ((const MwObjClass *)mw_as_ram_ptr(vm, cls_val))->metaclass;
      if (mw_is_ram_obj(meta)) {
        target_cls = meta;
      }
    }
    MwMethodEntry me;
    me.symbol = sym;
    me.type = MW_METHOD_PRIMITIVE;
    me.arity = k_fiber_binds[i].arity;
    me.payload = prim_base + i;
    if (!mw_class_bind_method(vm, target_cls, me)) {
      return false;
    }
  }
  return true;
}

#else /* !MW_OPT_FIBERS */

typedef int mw_fiber_empty_tu_t;

#endif /* MW_OPT_FIBERS */
