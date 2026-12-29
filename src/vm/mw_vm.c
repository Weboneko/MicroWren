#include "vm/mw_vm.h"
#include "vm/mw_math.h"
#include "vm/mw_mwb.h"
#include "core/mw_fiber.h"
#if MW_OPT_COMPILER
#include "compiler/mw_compiler.h"
#endif

#include <math.h>

/* ===========================================================================
 * Per-VM Runtime Table Registration (Zero Mutable Global State!)
 * =========================================================================== */
void mw_vm_set_runtime_tables(MwVM *vm, const MwPrimitiveFn *prims, uint32_t prim_count,
                              const MwFastcallFn *fastcalls, uint32_t fastcall_count) {
  vm->prim_table = (const void *)prims;
  vm->prim_count = prim_count;
  vm->fastcall_table = (const void *)fastcalls;
  vm->fastcall_count = fastcall_count;
}

static inline float mw_fma_f32_helper(float a, float b, float c) {
#if defined(__XTENSA__)
  /* Xtensa LX6/LX7 FPU: `(a * b) + c` contracts to single-cycle MADD.S without newlib fmaf() trap */
  return (a * b) + c;
#elif defined(FP_FAST_FMAF) || defined(__ARM_FEATURE_FMA) || \
      (defined(__riscv_flen) && (__riscv_flen >= 32)) || defined(__FMA__)
  /* Hardware VFMA.F32 (ARM VFPv4/v5/ARM64), fmadd.s (RV32IMFC/RV64FD), or x86 FMA */
  return fmaf(a, b, c);
#else
  return (a * b) + c;
#endif
}

/* ===========================================================================
 * Frame & Function Access Helpers
 * =========================================================================== */
static inline MwCallFrame *mw_cur_frame(MwVM *vm) {
  MwExecState *ex = mw_vm_exec(vm);
  MW_ASSERT(ex->frame_count > 0u);
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  return &mw_arr_frames(farr)[ex->frame_count - 1u];
}

static inline const MwObjFn *mw_callee_fn(const MwVM *vm, MwValue callee) {
  const MwObj *o = mw_as_obj(vm, callee);
  if (mw_hdr_type(o->hdr) == MW_OBJ_FN) {
    return (const MwObjFn *)o;
  }
  MW_ASSERT(mw_hdr_type(o->hdr) == MW_OBJ_CLOSURE);
  return (const MwObjFn *)mw_as_obj(vm, ((const MwObjClosure *)o)->fn);
}

static inline uint8_t mw_callee_seg(const MwVM *vm, MwValue callee) {
  if (mw_is_rom_obj(callee)) {
    return mw_rom_seg(callee);
  }
  const MwObj *o = mw_as_obj(vm, callee);
  if (mw_hdr_type(o->hdr) == MW_OBJ_CLOSURE) {
    MwValue fnv = ((const MwObjClosure *)o)->fn;
    if (mw_is_rom_obj(fnv)) {
      return mw_rom_seg(fnv);
    }
  }
  return 0u;
}

static inline uint16_t mw_remap_sym(const MwVM *vm, uint8_t seg, uint16_t sym_id) {
  if (MW_UNLIKELY(vm->has_sym_remap && seg != 0u && sym_id >= MW_SYM_CORE_BASE)) {
    MwValue rv = mw_rom_remap_at(vm, seg);
    if (mw_is_ram_obj(rv)) {
      const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, rv);
      uint32_t idx = (uint32_t)sym_id - MW_SYM_CORE_BASE;
      uint32_t cnt = mw_hdr_aux24(rb->hdr) >> 1u;
      if (idx < cnt) {
        return ((const uint16_t *)mw_raw_data_const(rb))[idx];
      }
    }
  }
  return sym_id;
}

static inline MwValue mw_resolve_kval(const MwVM *vm, MwValue kv, uint8_t seg) {
  if (MW_UNLIKELY(mw_is_rom_obj(kv))) {
    uint8_t kseg = mw_rom_seg(kv);
    if (kseg == MW_ROM_SEG_CORE_CLASS) {
      uint32_t cid = mw_rom_off(kv) >> 2u;
      const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
      return ((const MwValue *)(ct + 1))[cid];
    }
    if (seg != 0u && kseg == 0u && mw_rom_off(kv) >= MW_MWB_DATA_MIN_OFF) {
      return mw_rom_stamp(kv, seg);
    }
  }
  return kv;
}

static inline const uint32_t *mw_fn_code_ptr_seg(const MwVM *vm, const MwObjFn *fn, uint8_t seg) {
  MwValue cv = mw_rom_resolve(fn->code, seg);
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, cv);
  return (const uint32_t *)mw_raw_data_const(rb);
}

static inline const MwValue *mw_fn_kpool_ptr_seg(const MwVM *vm, const MwObjFn *fn, uint8_t seg) {
  if (!mw_is_obj(fn->constants)) {
    return NULL;
  }
  MwValue kv = mw_rom_resolve(fn->constants, seg);
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, kv);
  return (const MwValue *)(arr + 1);
}

static inline MwReg *mw_exec_regs_ptr(MwVM *vm, MwExecState *ex) {
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, ex->regs);
  return (MwReg *)mw_raw_data(rb);
}

static inline uint32_t mw_exec_regs_cap(const MwVM *vm, const MwExecState *ex) {
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, ex->regs);
  return mw_hdr_aux24(rb->hdr) / (uint32_t)sizeof(MwReg);
}

static void mw_load_active_frame(MwVM *vm, const uint32_t **out_pc, MwReg **out_base,
                                 const MwValue **out_kpool) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  uint8_t seg = mw_callee_seg(vm, cf->callee);
  const MwObjFn *fn = mw_callee_fn(vm, cf->callee);
  if (mw_is_ram_obj(fn->module)) {
    vm->active_module = fn->module;
  } else if (seg != 0u) {
    MwValue rm = mw_rom_mod_at(vm, seg);
    if (mw_is_ram_obj(rm)) {
      vm->active_module = rm;
    }
  }
  *out_pc = mw_fn_code_ptr_seg(vm, fn, seg) + cf->pc_off;
  *out_base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  *out_kpool = mw_fn_kpool_ptr_seg(vm, fn, seg);
}

static void mw_store_active_pc(MwVM *vm, const uint32_t *pc) {
  MwCallFrame *cf = mw_cur_frame(vm);
  uint8_t seg = mw_callee_seg(vm, cf->callee);
  const MwObjFn *fn = mw_callee_fn(vm, cf->callee);
  cf->pc_off = (uint16_t)(pc - mw_fn_code_ptr_seg(vm, fn, seg));
}

/* ===========================================================================
 * Stack & Frame Capacity Management (100% Moving-GC Safe)
 * =========================================================================== */
static bool mw_ensure_regs(MwVM *vm, uint32_t needed_regs) {
  MwExecState *ex = mw_vm_exec(vm);
  uint32_t cap = mw_exec_regs_cap(vm, ex);
  if (MW_LIKELY(needed_regs <= cap)) {
    return true;
  }
  uint32_t new_cap = (cap < 32u) ? 32u : cap;
  while (new_cap < needed_regs) {
    new_cap *= 2u;
  }
  uint32_t new_bytes = new_cap * (uint32_t)sizeof(MwReg);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + new_bytes);
  if (off == 0u) {
    return false;
  }
  MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
  nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, new_bytes);
  MwReg *dst = (MwReg *)mw_raw_data(nrb);

  /* Re-dereference ex after allocation! */
  ex = mw_vm_exec(vm);
  MwReg *src = mw_exec_regs_ptr(vm, ex);
  memcpy(dst, src, cap * sizeof(MwReg));
  for (uint32_t i = cap; i < new_cap; i++) {
    dst[i].val = MW_VAL_NULL;
  }
  ex->regs = mw_ram_val(off);
  return true;
}

static bool mw_ensure_frames(MwVM *vm, uint32_t needed_frames) {
  MwExecState *ex = mw_vm_exec(vm);
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  uint32_t cap = mw_arr_cap(farr);
  if (MW_LIKELY(needed_frames <= cap)) {
    return true;
  }
  uint32_t new_cap = (cap < 8u) ? 8u : (cap * 2u);
  while (new_cap < needed_frames) {
    new_cap *= 2u;
  }
  uint32_t off =
      mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + new_cap * (uint32_t)sizeof(MwCallFrame));
  if (off == 0u) {
    return false;
  }
  MwObjArray *narr = (MwObjArray *)(vm->heap_base + off);
  narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_CALL_FRAME, new_cap);
  MwCallFrame *dst = mw_arr_frames(narr);

  ex = mw_vm_exec(vm);
  farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  memcpy(dst, mw_arr_frames(farr), cap * sizeof(MwCallFrame));
  memset(dst + cap, 0, (new_cap - cap) * sizeof(MwCallFrame));
  ex->frames = mw_ram_val(off);
  return true;
}

/* ===========================================================================
 * Public VM Setup, Budget & Error API
 * =========================================================================== */
void mw_vm_set_budget(MwVM *vm, uint32_t max_steps) {
  vm->budget_limit = max_steps;
  vm->budget = (max_steps == 0u) ? INT32_MAX : (int32_t)max_steps;
}

uint32_t mw_vm_get_budget_remaining(const MwVM *vm) {
  if (vm->budget_limit == 0u) {
    return 0u;
  }
  return (vm->budget > 0) ? (uint32_t)vm->budget : 0u;
}

#if MW_OPT_DEBUG_NAMES
static int mw_decode_debug_line(const MwVM *vm, const MwObjFn *fn, uint8_t seg, uint32_t pc_off) {
  if (mw_is_null(fn->debug_lines)) {
    return -1;
  }
  MwValue lv = mw_rom_resolve(fn->debug_lines, seg);
  if (!mw_is_obj(lv)) {
    return -1;
  }
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, lv);
  if (mw_hdr_type(rb->hdr) != MW_OBJ_RAW_BYTES) {
    return -1;
  }
  uint32_t nbytes = mw_hdr_aux24(rb->hdr);
  const uint8_t *p = mw_raw_data_const(rb);
  uint32_t target = (pc_off > 0u) ? (pc_off - 1u) : 0u;
  uint32_t acc = 0u;
  int last_line = 1;
  for (uint32_t i = 0u; i + 4u <= nbytes; i += 4u) {
    uint32_t cnt = (uint32_t)mw_read_u16_le(p + i);
    int ln = (int)mw_read_u16_le(p + i + 2u);
    last_line = ln;
    acc += cnt;
    if (target < acc) {
      return ln;
    }
  }
  return last_line;
}
#endif

static void mw_report_runtime_error(MwVM *vm, MwValue err_val) {
  if (vm->config.error_fn == NULL) {
    return;
  }
  char msg_buf[192];
  const char *msg = "Runtime error.";
  if (mw_is_string(vm, err_val)) {
    uint8_t sc[4];
    MwStrSlice sl = mw_str_view(vm, err_val, sc);
    size_t n = (sl.len < sizeof(msg_buf) - 1u) ? (size_t)sl.len : (sizeof(msg_buf) - 1u);
    memcpy(msg_buf, sl.ptr, n);
    msg_buf[n] = '\0';
    msg = msg_buf;
  }
  vm->config.error_fn(vm, MW_ERROR_RUNTIME, NULL, -1, msg);

#if MW_OPT_DEBUG_NAMES
  MwExecState *ex = mw_vm_exec(vm);
  if (ex->frame_count > 0u && mw_is_ram_obj(ex->frames)) {
    const MwObjArray *farr = (const MwObjArray *)mw_as_obj(vm, ex->frames);
    const MwCallFrame *frames = (const MwCallFrame *)(farr + 1);
    for (uint32_t idx = ex->frame_count; idx > 0u; idx--) {
      const MwCallFrame *cf = &frames[idx - 1u];
      uint8_t seg = mw_callee_seg(vm, cf->callee);
      const MwObjFn *fn = mw_callee_fn(vm, cf->callee);
      int line = mw_decode_debug_line(vm, fn, seg, cf->pc_off);

      char mod_buf[96];
      const char *mod_name = "main";
      MwValue mod_v = mw_is_obj(fn->module) ? fn->module : mw_rom_mod_at(vm, seg);
      if (mw_is_obj(mod_v)) {
        const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mod_v);
        if (mw_is_string(vm, mo->name)) {
          uint8_t sc[4];
          MwStrSlice sl = mw_str_view(vm, mo->name, sc);
          size_t n = (sl.len < sizeof(mod_buf) - 1u) ? (size_t)sl.len : (sizeof(mod_buf) - 1u);
          memcpy(mod_buf, sl.ptr, n);
          mod_buf[n] = '\0';
          mod_name = mod_buf;
        }
      }

      char fn_buf[96];
      const char *fn_name = "(script)";
      MwValue dnv = mw_rom_resolve(fn->debug_name, seg);
      if (mw_is_string(vm, dnv)) {
        uint8_t sc[4];
        MwStrSlice sl = mw_str_view(vm, dnv, sc);
        size_t n = (sl.len < sizeof(fn_buf) - 1u) ? (size_t)sl.len : (sizeof(fn_buf) - 1u);
        memcpy(fn_buf, sl.ptr, n);
        fn_buf[n] = '\0';
        fn_name = fn_buf;
      }

      vm->config.error_fn(vm, MW_ERROR_STACK_TRACE, mod_name, line, fn_name);
    }
  }
#endif
}

MwResult mw_vm_runtime_error(MwVM *vm, MwValue err_val) {
  MwExecState *ex = mw_vm_exec(vm);
  if (vm->heap.oom_flag || err_val == MW_ROM_STR_OOM) {
    ex->error = MW_ROM_STR_OOM;
    vm->heap.oom_flag = false;
    if (vm->config.error_fn != NULL) {
      vm->config.error_fn(vm, MW_ERROR_OUT_OF_MEMORY, NULL, -1, "Out of memory.");
    }
    return MW_RESULT_OUT_OF_MEMORY;
  }
  if (!mw_is_null(err_val)) {
    ex->error = err_val;
  } else if (mw_is_null(ex->error)) {
    MwValue msg = MW_VAL_NULL;
    if (mw_make_cstring(vm, "Runtime error.", &msg)) {
      mw_vm_exec(vm)->error = msg;
    }
  }
#if MW_OPT_FIBERS
  if (mw_fiber_handle_error(vm, mw_vm_exec(vm)->error)) {
    return MW_RESULT_OK; /* Caught by fiber.try()! */
  }
#endif
  mw_report_runtime_error(vm, mw_vm_exec(vm)->error);
  return MW_RESULT_RUNTIME_ERROR;
}

bool mw_vm_prepare_call(MwVM *vm, MwValue callee, uint32_t initial_regs, uint32_t initial_frames) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rcal = mw_root_push(&rs, callee);
  const MwObjFn *fn = mw_callee_fn(vm, callee);
  uint32_t need_r = (initial_regs > fn->max_regs) ? initial_regs : (uint32_t)fn->max_regs;
  if (need_r < 32u) { need_r = 32u; }
  if (initial_frames < 8u) { initial_frames = 8u; }

#if MW_OPT_FIBERS
  MwValue fib = MW_VAL_NULL;
  if (!mw_new_fiber(vm, mw_root_get(&rs, rcal), need_r, initial_frames, &fib)) {
    mw_roots_leave(&rs);
    return false;
  }
  vm->fiber = fib;
#else
  uint32_t reg_bytes = need_r * (uint32_t)sizeof(MwReg);
  uint32_t roff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + reg_bytes);
  if (roff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjRawBytes *rrb = (MwObjRawBytes *)(vm->heap_base + roff);
  rrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, reg_bytes);
  MwReg *regs = (MwReg *)mw_raw_data(rrb);
  for (uint32_t i = 0u; i < need_r; i++) {
    regs[i].val = MW_VAL_NULL;
  }
  vm->exec.regs = mw_ram_val(roff);

  uint32_t foff = mw_alloc_raw(
      vm, (uint32_t)sizeof(MwObjArray) + initial_frames * (uint32_t)sizeof(MwCallFrame));
  if (foff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjArray *farr = (MwObjArray *)(vm->heap_base + foff);
  farr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_CALL_FRAME, initial_frames);
  memset(mw_arr_frames(farr), 0, initial_frames * sizeof(MwCallFrame));
  vm->exec.frames = mw_ram_val(foff);
  vm->exec.open_upvalues = MW_VAL_NULL;
  vm->exec.error = MW_VAL_NULL;

  MwCallFrame *cf = &mw_arr_frames(farr)[0];
  cf->callee = mw_root_get(&rs, rcal);
  cf->pc_off = 0u;
  cf->reg_base = 0u;
  cf->owner_class_id = 0u;
  cf->ret_reg = 0u;
  cf->field_base = 0u;
  vm->exec.frame_count = 1u;
#endif

  mw_cur_frame(vm)->ret_reg = 0u;
  const MwObjFn *entry_fn = mw_callee_fn(vm, mw_root_get(&rs, rcal));
  if (mw_is_ram_obj(entry_fn->module)) {
    vm->active_module = entry_fn->module;
  }
  mw_roots_leave(&rs);
  return true;
}

static bool mw_mlc_lookup(MwVM *vm, uint16_t class_id, uint16_t sym_id, MwMethodEntry *out);
static uint8_t mw_class_field_base(const MwVM *vm, uint16_t class_id);
static MwForeignMethodFn mw_get_foreign_allocator(const MwVM *vm, uint16_t cid);
static MwResult mw_invoke_foreign_fn(MwVM *vm, MwForeignMethodFn fn, uint32_t abs_base,
                                     uint8_t arity);

MwResult mw_vm_call_symbol(MwVM *vm, uint16_t sym_id, uint8_t arity) {
  MwExecState *ex = mw_vm_exec(vm);
  uint32_t ab = (uint32_t)ex->api_slot_base;
  if (!mw_is_ram_obj(ex->regs)) {
    return MW_RESULT_RUNTIME_ERROR;
  }
  MwValue recv = mw_exec_regs_ptr(vm, ex)[ab].val;
  uint16_t cid = mw_val_class_id(vm, recv);
  uint16_t inst_cid = cid;

  MwMethodEntry m;
  bool found = false;
  if (mw_is_obj(recv) && mw_hdr_type(mw_as_obj(vm, recv)->hdr) == MW_OBJ_CLASS) {
    const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, recv);
    if (mw_is_obj(cls->metaclass)) {
      uint16_t meta_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, cls->metaclass));
      found = mw_mlc_lookup(vm, meta_cid, sym_id, &m);
    }
    if (!found) { found = mw_mlc_lookup(vm, cid, sym_id, &m); }
    if (!found && cid != MW_CLS_CLASS) { found = mw_mlc_lookup(vm, MW_CLS_CLASS, sym_id, &m); }
  } else {
    found = mw_mlc_lookup(vm, cid, sym_id, &m);
  }
  if (!found) {
    MwValue emsg = MW_VAL_NULL;
    (void)mw_make_cstring(vm, "Method not found in mw_call().", &emsg);
    return mw_vm_runtime_error(vm, emsg);
  }

  if (m.type == MW_METHOD_PRIMITIVE) {
    if (m.payload >= vm->prim_count || vm->prim_table == NULL) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
    if (!prims[m.payload](vm, ab, arity)) {
      MwValue err = vm->heap.oom_flag ? MW_ROM_STR_OOM : mw_vm_exec(vm)->error;
      return mw_vm_runtime_error(vm, err);
    }
    return MW_RESULT_OK;
  }
  if (m.type == MW_METHOD_FOREIGN) {
    if (!mw_is_ram_obj(vm->foreign_methods) || m.payload >= vm->foreign_method_count) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwObjRawBytes *fmb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
    MwForeignMethodFn ffn = NULL;
    memcpy(&ffn, mw_raw_data_const(fmb) + (size_t)m.payload * sizeof(MwForeignMethodFn),
           sizeof(MwForeignMethodFn));
    return (ffn != NULL) ? mw_invoke_foreign_fn(vm, ffn, ab, arity)
                         : mw_vm_runtime_error(vm, MW_VAL_NULL);
  }

  MwValue callee = MW_VAL_NULL;
  uint16_t owner = inst_cid;
  uint16_t entry_pc = 0u;
  MwRootScope rs = mw_roots_enter(vm);

  if (m.type == MW_METHOD_FN_CALL) {
    callee = recv;
    const MwObjFn *fn = mw_callee_fn(vm, callee);
    if (arity < fn->arity) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    if (mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
    }
    entry_pc = fn->entry_unchecked;
  } else if (m.type == MW_METHOD_CTOR_RAM || m.type == MW_METHOD_CTOR_ROM) {
    callee = (m.type == MW_METHOD_CTOR_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
    MwRoot rcal_tmp = mw_root_push(&rs, callee);
    MwForeignMethodFn falloc = mw_get_foreign_allocator(vm, inst_cid);
    if (falloc != NULL) {
      MwResult ar = mw_invoke_foreign_fn(vm, falloc, ab, arity);
      if (ar != MW_RESULT_OK) {
        mw_roots_leave(&rs);
        return ar;
      }
    } else {
      MwValue inst = MW_VAL_NULL;
      if (!mw_new_instance(vm, inst_cid, &inst)) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
      }
      mw_exec_regs_ptr(vm, mw_vm_exec(vm))[ab].val = inst;
    }
    callee = mw_root_get(&rs, rcal_tmp);
  } else if (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM) {
    callee = (m.type == MW_METHOD_BLOCK_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
    if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
    }
  } else {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }

  MwRoot rcal = mw_root_push(&rs, callee);
  const MwObjFn *fn = mw_callee_fn(vm, callee);
  uint8_t num_raw = fn->num_raw_regs;
  uint8_t max_r = fn->max_regs;
  uint8_t fbase = mw_class_field_base(vm, owner);

  ex = mw_vm_exec(vm);
  if (!mw_ensure_frames(vm, (uint32_t)ex->frame_count + 1u) ||
      !mw_ensure_regs(vm, ab + (uint32_t)max_r + 16u)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }

  ex = mw_vm_exec(vm);
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  uint16_t saved_fc = ex->frame_count;
  MwCallFrame *nf = &mw_arr_frames(farr)[ex->frame_count++];
  nf->callee = mw_root_get(&rs, rcal);
  nf->pc_off = entry_pc;
  nf->reg_base = (uint16_t)ab;
  nf->owner_class_id = owner;
  nf->ret_reg = 0u;
  nf->field_base = fbase;

  MwReg *regs = mw_exec_regs_ptr(vm, ex) + ab;
  if (entry_pc == 0u && num_raw > 0u && num_raw < max_r) {
    uint32_t n_in = (uint32_t)arity + 1u;
    if ((uint32_t)num_raw + n_in > max_r) { n_in = (uint32_t)max_r - num_raw; }
    memmove(&regs[num_raw], &regs[0], n_in * sizeof(MwReg));
    memset(&regs[0], 0, (size_t)num_raw * sizeof(MwReg));
  }
  uint32_t arg_end = (num_raw == max_r) ? (uint32_t)max_r : ((uint32_t)num_raw + arity + 1u);
  for (uint32_t i = arg_end; i < max_r; i++) {
    regs[i].val = MW_VAL_NULL;
  }
  mw_roots_leave(&rs);

  MwResult res = mw_vm_run(vm);
  if (res == MW_RESULT_OK && saved_fc == 0u && ab != 0u) {
    ex = mw_vm_exec(vm);
    MwReg *rall = mw_exec_regs_ptr(vm, ex);
    rall[ab] = rall[0];
  }
  return res;
}

MwResult mw_vm_exec_fn(MwVM *vm, MwValue callee, MwReg *out_result) {
  if (!mw_vm_prepare_call(vm, callee, 64u, 16u)) {
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwResult res = mw_vm_run(vm);
  if (res == MW_RESULT_OK && out_result != NULL) {
#if MW_OPT_FIBERS
    if (mw_is_null(vm->fiber)) {
      out_result->val = MW_VAL_NULL;
    } else
#endif
    {
      MwExecState *ex = mw_vm_exec(vm);
      *out_result = mw_exec_regs_ptr(vm, ex)[0];
    }
  }
  return res;
}

/* ===========================================================================
 * Cold MW_NOINLINE Slow-Path Helpers (Keeps mw_vm_run Hot Loop Tiny!)
 * =========================================================================== */

static MW_NOINLINE bool mw_slow_eq_val(const MwVM *vm, MwValue a, MwValue b) {
  if (mw_is_num(vm, a) && mw_is_num(vm, b)) {
    /* IEEE-754 Num.== semantics: NaN != NaN, 0 == -0 */
    MwFloat da = mw_as_num(vm, a);
    MwFloat db = mw_as_num(vm, b);
    return da == db;
  }
  return mw_values_equal(vm, a, b);
}

static MW_NOINLINE MwResult mw_slow_cmp_lt_checked(MwVM *vm, MwValue a, MwValue b, bool *out_lt) {
  if (mw_is_num(vm, a) && mw_is_num(vm, b)) {
    *out_lt = mw_as_num(vm, a) < mw_as_num(vm, b);
    return MW_RESULT_OK;
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_cmp_le_checked(MwVM *vm, MwValue a, MwValue b, bool *out_le) {
  if (mw_is_num(vm, a) && mw_is_num(vm, b)) {
    *out_le = mw_as_num(vm, a) <= mw_as_num(vm, b);
    return MW_RESULT_OK;
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE bool mw_slow_cmp_lt(const MwVM *vm, MwValue a, MwValue b) {
  if (mw_is_num(vm, a) && mw_is_num(vm, b)) {
    return mw_as_num(vm, a) < mw_as_num(vm, b);
  }
  return false;
}

static MW_NOINLINE bool mw_slow_cmp_lt_imm(const MwVM *vm, MwValue a, int32_t imm) {
  if (mw_is_num(vm, a)) {
    return mw_as_num(vm, a) < (MwFloat)imm;
  }
  return false;
}

static MW_NOINLINE bool mw_slow_cmp_gt_imm(const MwVM *vm, MwValue a, int32_t imm) {
  if (mw_is_num(vm, a)) {
    return mw_as_num(vm, a) > (MwFloat)imm;
  }
  return false;
}

static MW_NOINLINE MwResult mw_push_or_tail_frame(MwVM *vm, uint32_t call_base, uint32_t ret_reg,
                                                  MwValue callee, uint16_t owner_cid,
                                                  uint16_t entry_pc, bool is_tail);

static bool mw_mlc_lookup(MwVM *vm, uint16_t class_id, uint16_t sym_id,
                          MwMethodEntry *out);

static MW_NOINLINE MwResult mw_slow_binop(MwVM *vm, uint32_t dst, uint32_t rb, uint32_t rc,
                                          uint16_t sym) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue vb = base[rb].val;
  MwValue vc = base[rc].val;

  if (mw_is_num(vm, vb) && mw_is_num(vm, vc)) {
    MwFloat da = mw_as_num(vm, vb);
    MwFloat db = mw_as_num(vm, vc);
    MwFloat res = MW_F(0.0);
    switch (sym) {
      case MW_SYM_ADD: res = da + db; break;
      case MW_SYM_SUB: res = da - db; break;
      case MW_SYM_MUL: res = da * db; break;
      case MW_SYM_DIV: res = da / db; break;
      case MW_SYM_MOD:
#if MW_OPT_FLOAT64
        res = fmod(da, db);
#else
        res = fmodf(da, db);
#endif
        break;
      default: break;
    }
    MwValue out = MW_VAL_NULL;
    if (!mw_make_num(vm, res, &out)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    /* Re-dereference base after allocation! */
    ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = out;
    return MW_RESULT_OK;
  }

  /* Fast string concatenation for untyped `a + b` */
  if (sym == MW_SYM_ADD && mw_is_string(vm, vb) && mw_is_string(vm, vc)) {
    uint8_t s0[4], s1[4];
    MwStrSlice a = mw_str_view(vm, vb, s0);
    MwStrSlice b = mw_str_view(vm, vc, s1);
    uint32_t total = a.len + b.len;
    if (total <= 3u) {
      uint8_t tmp[4];
      memcpy(tmp, a.ptr, a.len);
      memcpy(tmp + a.len, b.ptr, b.len);
      MwValue out = MW_VAL_NULL;
      (void)mw_make_string(vm, tmp, total, &out);
      base[dst].val = out;
      return MW_RESULT_OK;
    }
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot ra = mw_root_push(&rs, vb);
    MwRoot rb_r = mw_root_push(&rs, vc);
    uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + total + 1u);
    if (off == 0u) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    a = mw_str_view(vm, mw_root_get(&rs, ra), s0);
    b = mw_str_view(vm, mw_root_get(&rs, rb_r), s1);
    MwObjString *str = (MwObjString *)(vm->heap_base + off);
    uint8_t *dst_b = mw_str_bytes_mut(str);
    memcpy(dst_b, a.ptr, a.len);
    memcpy(dst_b + a.len, b.ptr, b.len);
    dst_b[total] = 0u;
    bool is_ascii = false;
    uint32_t hash = mw_hash_bytes_ascii(dst_b, total, &is_ascii);
    str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, total);
    str->hash = hash;
    ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = mw_ram_val(off);
    mw_roots_leave(&rs);
    return MW_RESULT_OK;
  }

  /* Dispatch overloaded operator (`List +`, `List *`, `String *`, user & static class ops!) */
  uint16_t cid = mw_val_class_id(vm, vb);
  uint16_t lookup_cid = cid;
  if (mw_is_obj(vb) && mw_hdr_type(mw_as_obj(vm, vb)->hdr) == MW_OBJ_CLASS) {
    MwValue meta = ((const MwObjClass *)mw_as_obj(vm, vb))->metaclass;
    if (mw_is_obj(meta)) {
      lookup_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, meta));
    }
  }
  MwMethodEntry m;
  if (mw_mlc_lookup(vm, lookup_cid, sym, &m)) {
    const MwObjFn *cur_fn = mw_callee_fn(vm, cf->callee);
    uint32_t scratch_base = (uint32_t)cur_fn->max_regs;
    uint32_t abs_scratch = (uint32_t)cf->reg_base + scratch_base;
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rvb = mw_root_push(&rs, vb);
    MwRoot rvc = mw_root_push(&rs, vc);
    if (!mw_ensure_regs(vm, abs_scratch + 2u)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    MwReg *regs = mw_exec_regs_ptr(vm, ex);
    regs[abs_scratch].val = mw_root_get(&rs, rvb);
    regs[abs_scratch + 1u].val = mw_root_get(&rs, rvc);
    if (m.type == MW_METHOD_PRIMITIVE) {
      const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
      bool ok = (m.payload < vm->prim_count && prims != NULL &&
                 prims[m.payload](vm, abs_scratch, 1u));
      if (!ok) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, vm->heap.oom_flag ? MW_ROM_STR_OOM : mw_vm_exec(vm)->error);
      }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val =
          mw_exec_regs_ptr(vm, ex)[abs_scratch].val;
      mw_roots_leave(&rs);
      return MW_RESULT_OK;
    }
    if (m.type == MW_METHOD_FOREIGN) {
      mw_roots_leave(&rs);
      if (!mw_is_ram_obj(vm->foreign_methods) || m.payload >= vm->foreign_method_count) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      const MwObjRawBytes *fmb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
      MwForeignMethodFn ffn = NULL;
      memcpy(&ffn, mw_raw_data_const(fmb) + (size_t)m.payload * sizeof(MwForeignMethodFn),
             sizeof(MwForeignMethodFn));
      if (ffn == NULL) { return mw_vm_runtime_error(vm, MW_VAL_NULL); }
      MwResult fr = mw_invoke_foreign_fn(vm, ffn, abs_scratch, m.arity);
      if (fr != MW_RESULT_OK) { return fr; }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val =
          mw_exec_regs_ptr(vm, ex)[abs_scratch].val;
      return MW_RESULT_OK;
    }
    if (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM) {
      MwValue callee = (m.type == MW_METHOD_BLOCK_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
      uint16_t owner = cid;
      if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
        owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
      }
      MwResult r = mw_push_or_tail_frame(vm, scratch_base, dst, callee, owner, 0u, false);
      mw_roots_leave(&rs);
      return r;
    }
    mw_roots_leave(&rs);
  }

  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static inline uint16_t mw_lookup_recv_cid(const MwVM *vm, MwValue v) {
  if (mw_is_obj(v) && mw_hdr_type(mw_as_obj(vm, v)->hdr) == MW_OBJ_CLASS) {
    MwValue meta = ((const MwObjClass *)mw_as_obj(vm, v))->metaclass;
    if (mw_is_obj(meta)) {
      return mw_class_id((const MwObjClass *)mw_as_obj(vm, meta));
    }
  }
  return mw_val_class_id(vm, v);
}

static MW_NOINLINE MwResult mw_slow_dispatch_op(MwVM *vm, uint32_t dst, MwValue recv, MwValue arg,
                                                bool has_arg, uint16_t sym, bool user_only,
                                                bool *out_dispatched) {
  *out_dispatched = false;
  uint16_t cid = mw_val_class_id(vm, recv);
  uint16_t lookup_cid = mw_lookup_recv_cid(vm, recv);
  MwMethodEntry m;
  if (!mw_mlc_lookup(vm, lookup_cid, sym, &m)) {
    return MW_RESULT_OK;
  }
  if (user_only && m.type != MW_METHOD_BLOCK_RAM && m.type != MW_METHOD_BLOCK_ROM) {
    return MW_RESULT_OK;
  }
  *out_dispatched = true;

  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  const MwObjFn *cur_fn = mw_callee_fn(vm, cf->callee);
  uint32_t scratch_base = (uint32_t)cur_fn->max_regs;
  uint32_t abs_scratch = (uint32_t)cf->reg_base + scratch_base;
  uint32_t need = has_arg ? 2u : 1u;

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rrecv = mw_root_push(&rs, recv);
  MwRoot rarg = mw_root_push(&rs, arg);
  if (!mw_ensure_regs(vm, abs_scratch + need)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  ex = mw_vm_exec(vm);
  MwReg *regs = mw_exec_regs_ptr(vm, ex);
  regs[abs_scratch].val = mw_root_get(&rs, rrecv);
  if (has_arg) {
    regs[abs_scratch + 1u].val = mw_root_get(&rs, rarg);
  }

  if (m.type == MW_METHOD_PRIMITIVE) {
    const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
    bool ok = (m.payload < vm->prim_count && prims != NULL &&
               prims[m.payload](vm, abs_scratch, has_arg ? 1u : 0u));
    if (!ok) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, vm->heap.oom_flag ? MW_ROM_STR_OOM : mw_vm_exec(vm)->error);
    }
    ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val =
        mw_exec_regs_ptr(vm, ex)[abs_scratch].val;
    mw_roots_leave(&rs);
    return MW_RESULT_OK;
  }

  if (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM) {
    MwValue callee = (m.type == MW_METHOD_BLOCK_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
    uint16_t owner = cid;
    if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
    }
    MwResult r = mw_push_or_tail_frame(vm, scratch_base, dst, callee, owner, 0u, false);
    mw_roots_leave(&rs);
    return r;
  }

  mw_roots_leave(&rs);
  *out_dispatched = false;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_add_imm(MwVM *vm, uint32_t dst, uint32_t rb, int32_t imm) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwValue vb = mw_exec_regs_ptr(vm, ex)[cf->reg_base + rb].val;
  if (mw_is_num(vm, vb)) {
    MwValue out = MW_VAL_NULL;
    if (!mw_make_num(vm, mw_as_num(vm, vb) + (MwFloat)imm, &out)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = out;
    return MW_RESULT_OK;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rvb = mw_root_push(&rs, vb);
  MwValue rhs = MW_VAL_NULL;
  if (!mw_make_i32(vm, imm, &rhs)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  bool dispatched = false;
  MwResult r = mw_slow_dispatch_op(vm, dst, mw_root_get(&rs, rvb), rhs, true,
                                   MW_SYM_ADD, false, &dispatched);
  mw_roots_leave(&rs);
  if (dispatched) {
    return r;
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_neg(MwVM *vm, uint32_t dst, uint32_t rb) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwValue vb = mw_exec_regs_ptr(vm, ex)[cf->reg_base + rb].val;
  if (mw_is_num(vm, vb)) {
    MwValue out = MW_VAL_NULL;
    if (!mw_make_num(vm, -mw_as_num(vm, vb), &out)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = out;
    return MW_RESULT_OK;
  }
  bool dispatched = false;
  MwResult r = mw_slow_dispatch_op(vm, dst, vb, MW_VAL_NULL, false, MW_SYM_NEG, false, &dispatched);
  if (dispatched) {
    return r;
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_not(MwVM *vm, uint32_t dst, uint32_t rb) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwValue vb = mw_exec_regs_ptr(vm, ex)[cf->reg_base + rb].val;
  bool dispatched = false;
  MwResult r = mw_slow_dispatch_op(vm, dst, vb, MW_VAL_NULL, false, MW_SYM_NOT, true, &dispatched);
  if (dispatched) {
    return r;
  }
  ex = mw_vm_exec(vm);
  cf = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = mw_bool_val(mw_is_falsy(vb));
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_eq_op(MwVM *vm, uint32_t dst, uint32_t rb, uint32_t rc) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue vb = base[rb].val;
  MwValue vc = base[rc].val;
  bool dispatched = false;
  MwResult r = mw_slow_dispatch_op(vm, dst, vb, vc, true, MW_SYM_EQ, true, &dispatched);
  if (dispatched) {
    return r;
  }
  ex = mw_vm_exec(vm);
  cf = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = mw_bool_val(mw_slow_eq_val(vm, vb, vc));
  return MW_RESULT_OK;
}

static MW_NOINLINE void mw_slow_close_upvalues(MwVM *vm, uint32_t last_slot) {
  MwExecState *ex = mw_vm_exec(vm);
  MwReg *regs = mw_exec_regs_ptr(vm, ex);
  MwValue cur = ex->open_upvalues;

  while (mw_is_ram_obj(cur)) {
    MwObjUpvalue *uv = (MwObjUpvalue *)mw_as_ram_ptr(vm, cur);
    uint32_t fl = mw_hdr_flags(uv->hdr);
    uint32_t aux = mw_hdr_aux24(uv->hdr);
    bool is_raw = (fl & MW_UV_FLAG_RAW) != 0u;
    uint32_t slot = is_raw ? (aux & 0xFFFFu) : aux;
    if (slot < last_slot) {
      break;
    }
    MwValue next = uv->next;
    if (is_raw) {
      uint32_t wc = (aux >> 16u) & 0xFFu;
      if (wc == 0u) { wc = 1u; }
      memcpy(&uv->val_or_fiber, &regs[slot], wc * 4u);
    } else {
      uv->val_or_fiber = regs[slot].val;
      uv->next = MW_VAL_NULL;
    }
    uv->hdr.word |= (MW_UV_FLAG_CLOSED << MW_HDR_FLAGS_SHIFT);
    cur = next;
  }
  ex->open_upvalues = cur;
}

static MW_NOINLINE void mw_slow_get_upval(MwVM *vm, MwReg *base, uint32_t dst, uint32_t uv_idx) {
  MwCallFrame *cf = mw_cur_frame(vm);
  MwObjClosure *cl = (MwObjClosure *)mw_as_ram_ptr(vm, cf->callee);
  MwObjUpvalue *uv = (MwObjUpvalue *)mw_as_ram_ptr(vm, mw_closure_upvalues(cl)[uv_idx]);
  uint32_t fl = mw_hdr_flags(uv->hdr);
  if ((fl & MW_UV_FLAG_CLOSED) != 0u) {
    if ((fl & MW_UV_FLAG_RAW) != 0u) {
      memcpy(&base[dst], &uv->val_or_fiber, 4u);
    } else {
      base[dst].val = uv->val_or_fiber;
    }
  } else {
    uint32_t aux = mw_hdr_aux24(uv->hdr);
    uint32_t slot = ((fl & MW_UV_FLAG_RAW) != 0u) ? (aux & 0xFFFFu) : aux;
    MwExecState *ex = mw_vm_exec(vm);
    base[dst] = mw_exec_regs_ptr(vm, ex)[slot];
  }
}

static MW_NOINLINE void mw_slow_set_upval(MwVM *vm, MwReg *base, uint32_t src, uint32_t uv_idx) {
  MwCallFrame *cf = mw_cur_frame(vm);
  MwObjClosure *cl = (MwObjClosure *)mw_as_ram_ptr(vm, cf->callee);
  MwObjUpvalue *uv = (MwObjUpvalue *)mw_as_ram_ptr(vm, mw_closure_upvalues(cl)[uv_idx]);
  uint32_t fl = mw_hdr_flags(uv->hdr);
  if ((fl & MW_UV_FLAG_CLOSED) != 0u) {
    if ((fl & MW_UV_FLAG_RAW) != 0u) {
      memcpy(&uv->val_or_fiber, &base[src], 4u);
    } else {
      uv->val_or_fiber = base[src].val;
    }
  } else {
    uint32_t aux = mw_hdr_aux24(uv->hdr);
    uint32_t slot = ((fl & MW_UV_FLAG_RAW) != 0u) ? (aux & 0xFFFFu) : aux;
    MwExecState *ex = mw_vm_exec(vm);
    mw_exec_regs_ptr(vm, ex)[slot] = base[src];
  }
}

/* Lookup method via 512B Global MLC first, falling back to sorted class-chain binary search */
static bool mw_mlc_lookup(MwVM *vm, uint16_t class_id, uint16_t sym_id, MwMethodEntry *out) {
  uint32_t key = ((uint32_t)class_id << 16u) | (uint32_t)sym_id;
  uint32_t idx = (((uint32_t)class_id << 3u) ^ (uint32_t)class_id ^ (uint32_t)sym_id) & MW_MLC_MASK;
  MwMlcEntry *e = &vm->mlc[idx];
  if (MW_LIKELY(e->key == key && key != 0u)) {
    uint32_t t = e->target;
    uint32_t tag = t & 7u;
    out->symbol = sym_id;
    out->arity = 0u;
    if ((t & 3u) == 0u) {
      out->type = MW_METHOD_BLOCK_RAM;
      out->payload = t;
    } else if (tag == 2u) {
      out->type = MW_METHOD_BLOCK_ROM;
      out->payload = t;
    } else if ((t & 3u) == 1u) {
      out->type = MW_METHOD_PRIMITIVE;
      out->payload = t >> 2u;
    } else {
      /* Rare types (CTOR / FOREIGN / FN_CALL) fall through to class table */
      goto miss;
    }
    return true;
  }

miss:
  if (!mw_class_lookup_method(vm, class_id, sym_id, out)) {
    return false;
  }
  /* Populate MLC for cacheable hot method kinds */
  if (key != 0u) {
    if (out->type == MW_METHOD_BLOCK_RAM) {
      e->key = key;
      e->target = out->payload;
    } else if (out->type == MW_METHOD_BLOCK_ROM) {
      e->key = key;
      e->target = out->payload;
    } else if (out->type == MW_METHOD_PRIMITIVE) {
      e->key = key;
      e->target = (out->payload << 2u) | 1u;
    }
  }
  return true;
}

static uint8_t mw_class_field_base(const MwVM *vm, uint16_t class_id) {
  if (!mw_is_obj(vm->class_table)) {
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

static MW_NOINLINE MwResult mw_push_or_tail_frame(MwVM *vm, uint32_t call_base, uint32_t ret_reg,
                                                  MwValue callee, uint16_t owner_cid,
                                                  uint16_t entry_pc, bool is_tail) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rcal = mw_root_push(&rs, callee);

  const MwObjFn *fn = mw_callee_fn(vm, callee);
  uint32_t max_r = fn->max_regs;
  uint32_t num_raw = fn->num_raw_regs;
  uint32_t arity = fn->arity;
  uint8_t fbase = mw_class_field_base(vm, owner_cid);

  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cur = mw_cur_frame(vm);

  if (is_tail) {
    uint32_t cur_base = cur->reg_base;
    /* Close any open upvalues in current frame before reusing it */
    if (mw_is_ram_obj(ex->open_upvalues)) {
      mw_slow_close_upvalues(vm, cur_base);
    }
    if (!mw_ensure_regs(vm, cur_base + max_r)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    cur = mw_cur_frame(vm);
    MwReg *regs = mw_exec_regs_ptr(vm, ex) + cur_base;
    uint32_t copy_cnt = (arity + 1u > num_raw) ? (arity + 1u) : num_raw;
    if (call_base != 0u && copy_cnt > 0u) {
      memmove(&regs[0], &regs[call_base], copy_cnt * sizeof(MwReg));
    }
    /* Shift incoming tagged args [recv, arg1..argN] up to [num_raw..] on dynamic entry! */
    if (entry_pc == 0u && num_raw > 0u && num_raw < max_r) {
      uint32_t n_in = arity + 1u;
      if (num_raw + n_in > max_r) {
        n_in = max_r - num_raw;
      }
      memmove(&regs[num_raw], &regs[0], n_in * sizeof(MwReg));
      memset(&regs[0], 0, num_raw * sizeof(MwReg));
    }
    /* Zero uninitialized ref locals in [arg_end .. max_r) */
    uint32_t zstart = (num_raw == max_r) ? max_r : (num_raw + arity + 1u);
    for (uint32_t i = zstart; i < max_r; i++) {
      regs[i].val = MW_VAL_NULL;
    }
    cur->callee = mw_root_get(&rs, rcal);
    cur->pc_off = entry_pc;
    cur->owner_class_id = owner_cid;
    cur->field_base = fbase;
    mw_roots_leave(&rs);
    return MW_RESULT_OK;
  }

  uint32_t new_reg_base = (uint32_t)cur->reg_base + call_base;
  if (!mw_ensure_frames(vm, (uint32_t)ex->frame_count + 1u) ||
      !mw_ensure_regs(vm, new_reg_base + max_r)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }

  ex = mw_vm_exec(vm);
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  MwCallFrame *nf = &mw_arr_frames(farr)[ex->frame_count++];
  nf->callee = mw_root_get(&rs, rcal);
  nf->pc_off = entry_pc;
  nf->reg_base = (uint16_t)new_reg_base;
  nf->owner_class_id = owner_cid;
  nf->ret_reg = (uint8_t)ret_reg;
  nf->field_base = fbase;

  /* Shift incoming tagged args [recv, arg1..argN] up to [num_raw..] on dynamic entry! */
  MwReg *regs = mw_exec_regs_ptr(vm, ex) + new_reg_base;
  if (entry_pc == 0u && num_raw > 0u && num_raw < max_r) {
    uint32_t n_in = arity + 1u;
    if (num_raw + n_in > max_r) {
      n_in = max_r - num_raw;
    }
    memmove(&regs[num_raw], &regs[0], n_in * sizeof(MwReg));
    memset(&regs[0], 0, num_raw * sizeof(MwReg));
  }

  /* Zero uninitialized ref slots in callee window so GC never sees stale bits */
  uint32_t arg_end = num_raw + arity + 1u;
  if (num_raw == max_r) {
    arg_end = max_r; /* Pure-raw frame: 0 ref slots to zero! */
  }
  for (uint32_t i = arg_end; i < max_r; i++) {
    regs[i].val = MW_VAL_NULL;
  }

  mw_roots_leave(&rs);
  return MW_RESULT_OK;
}

static bool mw_register_foreign_method(MwVM *vm, MwForeignMethodFn fn, uint32_t *out_idx) {
  uint32_t cnt = vm->foreign_method_count;
  uint32_t cap = 0u;
  if (mw_is_ram_obj(vm->foreign_methods)) {
    const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
    cap = mw_hdr_aux24(rb->hdr) / (uint32_t)sizeof(MwForeignMethodFn);
  }
  if (cnt >= cap) {
    uint32_t new_cap = (cap < 8u) ? 8u : (cap * 2u);
    uint32_t nbytes = new_cap * (uint32_t)sizeof(MwForeignMethodFn);
    uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + nbytes);
    if (off == 0u) {
      return false;
    }
    MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
    nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, nbytes);
    memset(mw_raw_data(nrb), 0, nbytes);
    if (cnt > 0u && mw_is_ram_obj(vm->foreign_methods)) {
      const MwObjRawBytes *orb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
      memcpy(mw_raw_data(nrb), mw_raw_data_const(orb), (size_t)cnt * sizeof(MwForeignMethodFn));
    }
    vm->foreign_methods = mw_ram_val(off);
  }
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, vm->foreign_methods);
  memcpy(mw_raw_data(rb) + (size_t)cnt * sizeof(MwForeignMethodFn), &fn, sizeof(MwForeignMethodFn));
  vm->foreign_method_count = cnt + 1u;
  *out_idx = cnt;
  return true;
}

static bool mw_set_foreign_class_hooks(MwVM *vm, uint16_t cid, MwForeignClassMethods fcm) {
  if (fcm.allocate != NULL) {
    uint32_t cap = 0u;
    if (mw_is_ram_obj(vm->foreign_allocs)) {
      const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_allocs);
      cap = mw_hdr_aux24(rb->hdr) / (uint32_t)sizeof(MwForeignMethodFn);
    }
    if ((uint32_t)cid >= cap) {
      uint32_t new_cap = (cap < 32u) ? 32u : (cap * 2u);
      while (new_cap <= (uint32_t)cid) { new_cap *= 2u; }
      uint32_t nbytes = new_cap * (uint32_t)sizeof(MwForeignMethodFn);
      uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + nbytes);
      if (off == 0u) { return false; }
      MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
      nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, nbytes);
      memset(mw_raw_data(nrb), 0, nbytes);
      if (cap > 0u && mw_is_ram_obj(vm->foreign_allocs)) {
        const MwObjRawBytes *orb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_allocs);
        memcpy(mw_raw_data(nrb), mw_raw_data_const(orb), (size_t)cap * sizeof(MwForeignMethodFn));
      }
      vm->foreign_allocs = mw_ram_val(off);
    }
    MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, vm->foreign_allocs);
    memcpy(mw_raw_data(rb) + (size_t)cid * sizeof(MwForeignMethodFn),
           &fcm.allocate, sizeof(MwForeignMethodFn));
  }
  if (fcm.finalize != NULL) {
    uint32_t cap = 0u;
    if (mw_is_ram_obj(vm->foreign_finalizers)) {
      const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_finalizers);
      cap = mw_hdr_aux24(rb->hdr) / (uint32_t)sizeof(MwForeignFinalizerFn);
    }
    if ((uint32_t)cid >= cap) {
      uint32_t new_cap = (cap < 32u) ? 32u : (cap * 2u);
      while (new_cap <= (uint32_t)cid) { new_cap *= 2u; }
      uint32_t nbytes = new_cap * (uint32_t)sizeof(MwForeignFinalizerFn);
      uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + nbytes);
      if (off == 0u) { return false; }
      MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
      nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, nbytes);
      memset(mw_raw_data(nrb), 0, nbytes);
      if (cap > 0u && mw_is_ram_obj(vm->foreign_finalizers)) {
        const MwObjRawBytes *orb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_finalizers);
        memcpy(mw_raw_data(nrb), mw_raw_data_const(orb),
               (size_t)cap * sizeof(MwForeignFinalizerFn));
      }
      vm->foreign_finalizers = mw_ram_val(off);
    }
    MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, vm->foreign_finalizers);
    memcpy(mw_raw_data(rb) + (size_t)cid * sizeof(MwForeignFinalizerFn),
           &fcm.finalize, sizeof(MwForeignFinalizerFn));
  }
  return true;
}

static MwForeignMethodFn mw_get_foreign_allocator(const MwVM *vm, uint16_t cid) {
  if (!mw_is_ram_obj(vm->foreign_allocs)) {
    return NULL;
  }
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_allocs);
  uint32_t cap = mw_hdr_aux24(rb->hdr) / (uint32_t)sizeof(MwForeignMethodFn);
  if ((uint32_t)cid >= cap) {
    return NULL;
  }
  MwForeignMethodFn fn = NULL;
  memcpy(&fn, mw_raw_data_const(rb) + (size_t)cid * sizeof(MwForeignMethodFn),
         sizeof(MwForeignMethodFn));
  return fn;
}

static MwResult mw_invoke_foreign_fn(MwVM *vm, MwForeignMethodFn fn, uint32_t abs_base,
                                     uint8_t arity) {
  MwExecState *ex = mw_vm_exec(vm);
  uint16_t saved_slot_base = ex->api_slot_base;
  uint32_t saved_reg_top = ex->reg_top;
  ex->api_slot_base = (uint16_t)abs_base;
  if (abs_base + (uint32_t)arity + 1u > ex->reg_top) {
    ex->reg_top = abs_base + (uint32_t)arity + 1u;
  }
  ex->error = MW_VAL_NULL;
  fn(vm);
  ex = mw_vm_exec(vm);
  ex->api_slot_base = saved_slot_base;
  ex->reg_top = saved_reg_top;
  if (vm->heap.oom_flag || !mw_is_null(ex->error)) {
    MwValue err = vm->heap.oom_flag ? MW_ROM_STR_OOM : ex->error;
    return mw_vm_runtime_error(vm, err);
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_call_method(MwVM *vm, uint32_t call_base, uint8_t arity,
                                                uint16_t sym_id, bool is_ctor, bool is_tail) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cur = mw_cur_frame(vm);
  sym_id = mw_remap_sym(vm, mw_callee_seg(vm, cur->callee), sym_id);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cur->reg_base;
  MwValue recv = base[call_base].val;
  uint16_t cid = mw_val_class_id(vm, recv);
  uint16_t inst_cid = cid;

  MwMethodEntry m;
  bool found = false;
  if (mw_is_obj(recv) && mw_hdr_type(mw_as_obj(vm, recv)->hdr) == MW_OBJ_CLASS) {
    const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, recv);
    if (mw_is_obj(cls->metaclass)) {
      uint16_t meta_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, cls->metaclass));
      found = mw_mlc_lookup(vm, meta_cid, sym_id, &m);
    }
    if (!found) {
      found = mw_mlc_lookup(vm, cid, sym_id, &m);
    }
    if (!found && cid != MW_CLS_CLASS) {
      found = mw_mlc_lookup(vm, MW_CLS_CLASS, sym_id, &m);
    }
  } else {
    found = mw_mlc_lookup(vm, cid, sym_id, &m);
  }

  if (MW_UNLIKELY(!found)) {
    /* Format exact Wren 0.4 error: "<ClassName> does not implement '<sig>'." */
    char ebuf[160];
    size_t pos = 0u;
    uint8_t sc[4];
    const char *cname = "Object";
    size_t clen = 6u;
    if (mw_is_obj(vm->class_table)) {
      const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
      uint16_t err_cid = cid;
      if (mw_is_obj(recv) && mw_hdr_type(mw_as_obj(vm, recv)->hdr) == MW_OBJ_CLASS) {
        const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, recv);
        if (mw_is_obj(cls->metaclass)) {
          err_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, cls->metaclass));
        }
      }
      if (err_cid < mw_arr_cap(ct)) {
        MwValue cv = ((const MwValue *)(ct + 1))[err_cid];
        if (mw_is_obj(cv)) {
          const MwObjClass *c = (const MwObjClass *)mw_as_obj(vm, cv);
          if (mw_is_string(vm, c->name)) {
            MwStrSlice sl = mw_str_view(vm, c->name, sc);
            cname = (const char *)sl.ptr;
            clen = sl.len;
          }
        }
      }
    }
    if (clen > 60u) { clen = 60u; }
    memcpy(ebuf + pos, cname, clen);
    pos += clen;
    memcpy(ebuf + pos, " does not implement '", 21u);
    pos += 21u;
    const char *sname = "?";
    size_t slen = 1u;
    static const char *const k_err_core_sigs[30] = {
      "+(_)", "-(_)", "*(_)", "/(_)", "%(_)", "-", "==(_)", "!=(_)", "<(_)", "<=(_)",
      ">(_)", ">=(_)", "!", "&(_)", "|(_)", "^(_)", "~", "<<(_)", ">>(_)", "[_]",
      "[_]=(_)", "iterate(_)", "iteratorValue(_)", "toString", "add(_)", "count",
      "..(_)", "...(_)", "is(_)", "print(_)"
    };
    if (sym_id < 30u) {
      sname = k_err_core_sigs[sym_id];
      slen = strlen(sname);
    } else if (sym_id >= MW_SYM_CORE_BASE && mw_is_obj(vm->method_names)) {
      uint32_t dyn_idx = (uint32_t)sym_id - MW_SYM_CORE_BASE;
      if (dyn_idx < vm->method_count) {
        const MwObjArray *marr = (const MwObjArray *)mw_as_obj(vm, vm->method_names);
        MwValue sv = ((const MwValue *)(marr + 1))[dyn_idx];
        if (mw_is_string(vm, sv)) {
          MwStrSlice sl = mw_str_view(vm, sv, sc);
          sname = (const char *)sl.ptr;
          slen = sl.len;
        }
      }
    }
    if (slen > 64u) { slen = 64u; }
    memcpy(ebuf + pos, sname, slen);
    pos += slen;
    ebuf[pos++] = '\'';
    ebuf[pos++] = '.';
    MwValue emsg = MW_VAL_NULL;
    (void)mw_make_string(vm, (const uint8_t *)ebuf, pos, &emsg);
    return mw_vm_runtime_error(vm, emsg);
  }

  if (m.type == MW_METHOD_FN_CALL) {
    if (!mw_is_obj(recv)) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwObjFn *fn = mw_callee_fn(vm, recv);
    uint8_t call_arity = m.arity;
    if (call_arity < fn->arity) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    uint16_t owner = 0u;
    if (mw_hdr_type(mw_as_obj(vm, recv)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, recv));
    }
    return mw_push_or_tail_frame(vm, call_base, call_base, recv, owner, fn->entry_unchecked, is_tail);
  }

  if (m.type == MW_METHOD_PRIMITIVE) {
    if (m.payload >= vm->prim_count || vm->prim_table == NULL) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
    uint8_t eff_arity = (arity != 0u) ? arity : m.arity;
    uint32_t abs_base = (uint32_t)cur->reg_base + call_base;
    if (!prims[m.payload](vm, abs_base, eff_arity)) {
      MwValue err = vm->heap.oom_flag ? MW_ROM_STR_OOM : mw_vm_exec(vm)->error;
      return mw_vm_runtime_error(vm, err);
    }
    return MW_RESULT_OK;
  }

  if (m.type == MW_METHOD_FOREIGN) {
    if (!mw_is_ram_obj(vm->foreign_methods) || m.payload >= vm->foreign_method_count) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwObjRawBytes *fmb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
    MwForeignMethodFn ffn = NULL;
    memcpy(&ffn, mw_raw_data_const(fmb) + (size_t)m.payload * sizeof(MwForeignMethodFn),
           sizeof(MwForeignMethodFn));
    if (ffn == NULL) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    uint8_t eff_arity = (arity != 0u) ? arity : m.arity;
    return mw_invoke_foreign_fn(vm, ffn, (uint32_t)cur->reg_base + call_base, eff_arity);
  }

  if (is_ctor || m.type == MW_METHOD_CTOR_RAM || m.type == MW_METHOD_CTOR_ROM) {
    /* Constructor Fusion: allocate instance (or invoke foreign allocator!) & jump into init fn! */
    MwValue callee = (m.type == MW_METHOD_CTOR_ROM || m.type == MW_METHOD_BLOCK_ROM)
                         ? (MwValue)m.payload
                         : mw_ram_val(m.payload);
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rcal = mw_root_push(&rs, callee);

    MwForeignMethodFn falloc = mw_get_foreign_allocator(vm, inst_cid);
    if (falloc != NULL) {
      uint8_t eff_arity = (arity != 0u) ? arity : m.arity;
      MwResult ar = mw_invoke_foreign_fn(vm, falloc, (uint32_t)cur->reg_base + call_base, eff_arity);
      if (ar != MW_RESULT_OK) {
        mw_roots_leave(&rs);
        return ar;
      }
    } else {
      MwValue inst = MW_VAL_NULL;
      if (!mw_new_instance(vm, inst_cid, &inst)) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
      }
      /* Re-dereference base & place new instance into receiver slot R[call_base]! */
      ex = mw_vm_exec(vm);
      cur = mw_cur_frame(vm);
      mw_exec_regs_ptr(vm, ex)[cur->reg_base + call_base].val = inst;
    }
    MwResult r = mw_push_or_tail_frame(vm, call_base, call_base, mw_root_get(&rs, rcal), inst_cid,
                                       0u, is_tail);
    mw_roots_leave(&rs);
    return r;
  }

  if (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM) {
    MwValue callee = (m.type == MW_METHOD_BLOCK_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
    uint16_t owner = inst_cid;
    if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
    }
    return mw_push_or_tail_frame(vm, call_base, call_base, callee, owner, 0u, is_tail);
  }

  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_call_super(MwVM *vm, uint32_t call_base, uint16_t sym_id) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cur = mw_cur_frame(vm);
  sym_id = mw_remap_sym(vm, mw_callee_seg(vm, cur->callee), sym_id);
  if (!mw_is_obj(vm->class_table)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  if (cur->owner_class_id >= mw_arr_cap(ct)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwValue owner_v = ((const MwValue *)(ct + 1))[cur->owner_class_id];
  if (!mw_is_obj(owner_v)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwValue sup_v = ((const MwObjClass *)mw_as_obj(vm, owner_v))->superclass;
  if (!mw_is_obj(sup_v)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwObjClass *sup_cls = (const MwObjClass *)mw_as_obj(vm, sup_v);
  uint16_t sup_cid = mw_class_id(sup_cls);
  MwValue recv = mw_exec_regs_ptr(vm, ex)[cur->reg_base + call_base].val;
  bool is_static = (mw_is_obj(recv) && mw_hdr_type(mw_as_obj(vm, recv)->hdr) == MW_OBJ_CLASS);

  MwMethodEntry m;
  bool found = false;
  if (is_static && mw_is_obj(sup_cls->metaclass)) {
    uint16_t sm_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, sup_cls->metaclass));
    found = mw_mlc_lookup(vm, sm_cid, sym_id, &m);
  }
  if (!found) {
    found = mw_mlc_lookup(vm, sup_cid, sym_id, &m);
  }
  if (!found && mw_is_obj(sup_cls->metaclass)) {
    /* Allow `super.ctor(...)` inside subclass constructors without exposing ctor on instances! */
    uint16_t sm_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, sup_cls->metaclass));
    if (mw_mlc_lookup(vm, sm_cid, sym_id, &m) &&
        (m.type == MW_METHOD_CTOR_RAM || m.type == MW_METHOD_CTOR_ROM)) {
      found = true;
    }
  }
  if (!found) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  if (m.type == MW_METHOD_PRIMITIVE) {
    const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
    uint32_t abs_base = (uint32_t)cur->reg_base + call_base;
    if (m.payload >= vm->prim_count || prims == NULL || !prims[m.payload](vm, abs_base, m.arity)) {
      return mw_vm_runtime_error(vm, vm->heap.oom_flag ? MW_ROM_STR_OOM : mw_vm_exec(vm)->error);
    }
    return MW_RESULT_OK;
  }
  if (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM ||
      m.type == MW_METHOD_CTOR_RAM || m.type == MW_METHOD_CTOR_ROM) {
    MwValue callee = (m.type == MW_METHOD_BLOCK_ROM || m.type == MW_METHOD_CTOR_ROM)
                         ? (MwValue)m.payload
                         : mw_ram_val(m.payload);
    uint16_t owner = sup_cid;
    if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
    }
    return mw_push_or_tail_frame(vm, call_base, call_base, callee, owner, 0u, false);
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_call_direct(MwVM *vm, uint32_t call_base, uint32_t ret_reg,
                                                MwValue callee, bool is_tail) {
  const MwObjFn *fn = mw_callee_fn(vm, callee);
  uint16_t owner = 0u;
  if (mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
    owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
  }
  return mw_push_or_tail_frame(vm, call_base, ret_reg, callee, owner, fn->entry_unchecked, is_tail);
}

static MW_NOINLINE MwResult mw_slow_call_direct_mixed(MwVM *vm, uint32_t call_base,
                                                      uint32_t ret_reg, MwValue callee,
                                                      uint32_t aux) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rcal = mw_root_push(&rs, callee);
  const MwObjFn *fn = mw_callee_fn(vm, callee);
  uint32_t p_raw = (aux >> 24u) & 0xFFu;
  uint32_t raw_src = (aux >> 16u) & 0xFFu;
  uint32_t p_ref = (aux >> 8u) & 0xFFu;
  uint32_t ref_src = aux & 0xFFu;
  uint32_t num_raw = fn->num_raw_regs;
  uint32_t max_r = fn->max_regs;
  uint16_t entry = fn->entry_unchecked;

  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cur = mw_cur_frame(vm);
  uint32_t new_base = (uint32_t)cur->reg_base + call_base;

  /* Check stack/frame capacity FIRST (last possible GC safepoint before copying raw args!) */
  if (!mw_ensure_frames(vm, (uint32_t)ex->frame_count + 1u) ||
      !mw_ensure_regs(vm, new_base + max_r)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }

  ex = mw_vm_exec(vm);
  cur = mw_cur_frame(vm);
  MwReg *regs = mw_exec_regs_ptr(vm, ex);
  MwReg *caller_r = regs + cur->reg_base;
  MwReg *callee_r = regs + new_base;

  if (p_raw > 0u) {
    memmove(&callee_r[0], &caller_r[raw_src], p_raw * sizeof(MwReg));
  }
  if (p_ref > 0u) {
    memmove(&callee_r[num_raw], &caller_r[ref_src], p_ref * sizeof(MwReg));
  }
  for (uint32_t i = num_raw + p_ref; i < max_r; i++) {
    callee_r[i].val = MW_VAL_NULL;
  }

  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  MwCallFrame *nf = &mw_arr_frames(farr)[ex->frame_count++];
  nf->callee = mw_root_get(&rs, rcal);
  nf->pc_off = entry;
  nf->reg_base = (uint16_t)new_base;
  nf->owner_class_id = 0u;
  nf->ret_reg = (uint8_t)ret_reg;
  nf->field_base = 0u;

  mw_roots_leave(&rs);
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_call_ctor_typed(MwVM *vm, uint32_t call_base, uint32_t ret_reg,
                                                    MwValue init_fn, uint16_t class_id) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rfn = mw_root_push(&rs, init_fn);
  MwValue inst = MW_VAL_NULL;
  if (!mw_new_instance(vm, class_id, &inst)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cur = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cur->reg_base + call_base].val = inst;
  const MwObjFn *fn = mw_callee_fn(vm, mw_root_get(&rs, rfn));
  MwResult res = mw_push_or_tail_frame(vm, call_base, ret_reg, mw_root_get(&rs, rfn), class_id,
                                       fn->entry_unchecked, false);
  mw_roots_leave(&rs);
  return res;
}

static MW_NOINLINE MwResult mw_slow_fastcall(MwVM *vm, uint32_t dst, uint32_t arg_base,
                                             uint32_t fc_id) {
  if (fc_id >= vm->fastcall_count || vm->fastcall_table == NULL) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwFastcallFn *fcs = (const MwFastcallFn *)vm->fastcall_table;
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  if (!fcs[fc_id](vm, &base[dst], &base[arg_base])) {
    return mw_vm_runtime_error(vm, vm->heap.oom_flag ? MW_ROM_STR_OOM : MW_VAL_NULL);
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwValue mw_slow_get_this(MwVM *vm, MwReg *base) {
  const MwObjFn *fn = mw_callee_fn(vm, mw_cur_frame(vm)->callee);
  return base[fn->num_raw_regs].val;
}

static MW_NOINLINE MwResult mw_slow_return(MwVM *vm, MwValue ret_val, bool is_struct,
                                           uint8_t src_reg, uint8_t n_slots) {
  MwExecState *ex = mw_vm_exec(vm);
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  MwCallFrame *cf = &mw_arr_frames(farr)[ex->frame_count - 1u];
  uint32_t cur_base = cf->reg_base;
  uint8_t ret_reg = cf->ret_reg;
  uint8_t pop_raw = mw_callee_fn(vm, cf->callee)->num_raw_regs;

  if (mw_is_ram_obj(ex->open_upvalues)) {
    mw_slow_close_upvalues(vm, cur_base);
  }
  ex->frame_count--;

  MwReg *regs = mw_exec_regs_ptr(vm, ex);
  if (ex->frame_count == 0u) {
#if MW_OPT_FIBERS
    if (!is_struct && mw_fiber_handle_return(vm, ret_val)) {
      return MW_RESULT_OK;
    }
#endif
    if (is_struct) {
      memmove(&regs[0], &regs[cur_base + src_reg], (size_t)n_slots * sizeof(MwReg));
    } else {
      regs[0].val = ret_val;
    }
    return MW_RESULT_OK;
  }

  if (is_struct) {
    if (ret_reg != 0xFFu) {
      MwCallFrame *caller = &mw_arr_frames(farr)[ex->frame_count - 1u];
      memmove(&regs[caller->reg_base + ret_reg], &regs[cur_base + src_reg],
              (size_t)n_slots * sizeof(MwReg));
    }
    /* Scrub callee's raw slots that may overlap caller's GC-traced ref partition */
    for (uint32_t zi = 0u; zi < pop_raw; zi++) {
      regs[cur_base + zi].val = MW_VAL_NULL;
    }
  } else {
    /* Scrub callee's raw slots BEFORE storing tagged return value */
    for (uint32_t zi = 0u; zi < pop_raw; zi++) {
      regs[cur_base + zi].val = MW_VAL_NULL;
    }
    if (ret_reg != 0xFFu) {
      MwCallFrame *caller = &mw_arr_frames(farr)[ex->frame_count - 1u];
      regs[caller->reg_base + ret_reg].val = ret_val;
    }
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_return_raw(MwVM *vm, MwReg ret_reg_val) {
  MwExecState *ex = mw_vm_exec(vm);
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, ex->frames);
  MwCallFrame *cf = &mw_arr_frames(farr)[ex->frame_count - 1u];
  uint32_t cur_base = cf->reg_base;
  uint8_t ret_reg = cf->ret_reg;
  uint8_t pop_raw = mw_callee_fn(vm, cf->callee)->num_raw_regs;
  ex->frame_count--;

  MwReg *regs = mw_exec_regs_ptr(vm, ex);
  if (ex->frame_count == 0u) {
    regs[0] = ret_reg_val;
    return MW_RESULT_OK;
  }
  for (uint32_t zi = 0u; zi < pop_raw; zi++) {
    regs[cur_base + zi].val = MW_VAL_NULL;
  }
  if (ret_reg != 0xFFu) {
    MwCallFrame *caller = &mw_arr_frames(farr)[ex->frame_count - 1u];
    regs[caller->reg_base + ret_reg] = ret_reg_val;
  }
  return MW_RESULT_OK;
}

static MwValue mw_resolve_active_module(MwVM *vm, const MwCallFrame *cf, const MwObjFn *fn) {
  if (mw_is_obj(fn->module)) {
    return fn->module;
  }
  uint8_t seg = mw_callee_seg(vm, cf->callee);
  if (seg != 0u) {
    MwValue rm = mw_rom_mod_at(vm, seg);
    if (mw_is_ram_obj(rm)) {
      return rm;
    }
    if (mw_is_obj(vm->modules)) {
#if MW_VALUE_BITS == 32
      MwValue seg_key = mw_int31_val((int32_t)seg);
#else
      MwValue seg_key = mw_double_val((double)seg);
#endif
      MwValue mod = MW_VAL_NULL;
      if (mw_map_get(vm, vm->modules, seg_key, &mod, NULL)) {
        return mod;
      }
    }
  }
  return MW_VAL_NULL;
}

static MW_NOINLINE MwResult mw_slow_get_module_var(MwVM *vm, uint32_t dst, uint16_t var_idx) {
  MwCallFrame *cf = mw_cur_frame(vm);
  const MwObjFn *fn = mw_callee_fn(vm, cf->callee);
  MwValue mod_v = mw_resolve_active_module(vm, cf, fn);
  if (!mw_is_obj(mod_v)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwObjModule *mod = (const MwObjModule *)mw_as_obj(vm, mod_v);
  if (var_idx >= mod->var_count || !mw_is_obj(mod->variables)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, mod->variables);
  MwExecState *ex = mw_vm_exec(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = ((const MwValue *)(arr + 1))[var_idx];
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_set_module_var(MwVM *vm, uint32_t src, uint16_t var_idx) {
  MwCallFrame *cf = mw_cur_frame(vm);
  const MwObjFn *fn = mw_callee_fn(vm, cf->callee);
  MwValue mod_v = mw_resolve_active_module(vm, cf, fn);
  if (!mw_is_ram_obj(mod_v)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwObjModule *mod = (MwObjModule *)mw_as_ram_ptr(vm, mod_v);
  if (var_idx >= mod->var_count || !mw_is_ram_obj(mod->variables)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, mod->variables);
  MwExecState *ex = mw_vm_exec(vm);
  mw_arr_vals(arr)[var_idx] = mw_exec_regs_ptr(vm, ex)[cf->reg_base + src].val;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_list_new(MwVM *vm, uint32_t dst, uint32_t start_reg,
                                             uint32_t count) {
  MwValue list = MW_VAL_NULL;
  if (!mw_new_list(vm, count, &list)) {
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  if (count > 0u) {
    MwObjList *lo = (MwObjList *)mw_as_ram_ptr(vm, list);
    MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, lo->data);
    MwValue *vals = mw_arr_vals(arr);
    for (uint32_t i = 0u; i < count; i++) {
      vals[i] = base[start_reg + i].val;
    }
    lo->count = count;
  }
  base[dst].val = list;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_list_get(MwVM *vm, uint32_t dst, uint32_t lreg, uint32_t ireg) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue lv = base[lreg].val;
  MwValue iv = base[ireg].val;
  if (mw_is_obj(lv)) {
    MwObjType t = mw_hdr_type(mw_as_obj(vm, lv)->hdr);
    if (t == MW_OBJ_MAP) {
      if (!mw_map_is_valid_key(vm, iv)) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      MwValue out = MW_VAL_NULL;
      (void)mw_map_get(vm, lv, iv, &out, NULL);
      base[dst].val = out;
      return MW_RESULT_OK;
    }
    if (t == MW_OBJ_LIST && mw_is_num(vm, iv)) {
      MwFloat d = mw_as_num(vm, iv);
      if (isnan(d) || isinf(d) || mw_floor(d) != d) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      MwValue out = MW_VAL_NULL;
      if (!mw_list_get(vm, lv, mw_num_to_i32(vm, iv), &out)) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      base[dst].val = out;
      return MW_RESULT_OK;
    }
  }
  /* Fallback: dispatch `[_]` method (String[i], Range slicing, user & static classes!) */
  uint16_t cid = mw_val_class_id(vm, lv);
  uint16_t lookup_cid = mw_lookup_recv_cid(vm, lv);
  MwMethodEntry m;
  if (mw_mlc_lookup(vm, lookup_cid, MW_SYM_SUBSCRIPT_GET, &m)) {
    const MwObjFn *cur_fn = mw_callee_fn(vm, cf->callee);
    uint32_t scratch_base = (uint32_t)cur_fn->max_regs;
    uint32_t abs_scratch = (uint32_t)cf->reg_base + scratch_base;
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rlv = mw_root_push(&rs, lv);
    MwRoot riv = mw_root_push(&rs, iv);
    if (!mw_ensure_regs(vm, abs_scratch + 2u)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    MwReg *regs = mw_exec_regs_ptr(vm, ex);
    regs[abs_scratch].val = mw_root_get(&rs, rlv);
    regs[abs_scratch + 1u].val = mw_root_get(&rs, riv);
    if (m.type == MW_METHOD_PRIMITIVE) {
      const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
      bool ok = (m.payload < vm->prim_count && prims != NULL &&
                 prims[m.payload](vm, abs_scratch, 1u));
      if (!ok) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, vm->heap.oom_flag ? MW_ROM_STR_OOM : MW_VAL_NULL);
      }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val =
          mw_exec_regs_ptr(vm, ex)[abs_scratch].val;
      mw_roots_leave(&rs);
      return MW_RESULT_OK;
    }
    if (m.type == MW_METHOD_FOREIGN) {
      mw_roots_leave(&rs);
      if (!mw_is_ram_obj(vm->foreign_methods) || m.payload >= vm->foreign_method_count) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      const MwObjRawBytes *fmb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
      MwForeignMethodFn ffn = NULL;
      memcpy(&ffn, mw_raw_data_const(fmb) + (size_t)m.payload * sizeof(MwForeignMethodFn),
             sizeof(MwForeignMethodFn));
      if (ffn == NULL) { return mw_vm_runtime_error(vm, MW_VAL_NULL); }
      MwResult fr = mw_invoke_foreign_fn(vm, ffn, abs_scratch, m.arity);
      if (fr != MW_RESULT_OK) { return fr; }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val =
          mw_exec_regs_ptr(vm, ex)[abs_scratch].val;
      return MW_RESULT_OK;
    }
    if (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM) {
      MwValue callee = (m.type == MW_METHOD_BLOCK_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
      uint16_t owner = cid;
      if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
        owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
      }
      MwResult r = mw_push_or_tail_frame(vm, scratch_base, dst, callee, owner, 0u, false);
      mw_roots_leave(&rs);
      return r;
    }
    mw_roots_leave(&rs);
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_list_set(MwVM *vm, uint32_t lreg, uint32_t ireg, uint32_t vreg) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue lv = base[lreg].val;
  MwValue iv = base[ireg].val;
  MwValue vv = base[vreg].val;
  if (mw_is_ram_obj(lv)) {
    MwObjType t = mw_hdr_type(mw_as_obj(vm, lv)->hdr);
    if (t == MW_OBJ_MAP) {
      if (!mw_map_is_valid_key(vm, iv)) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      if (!mw_map_set(vm, lv, iv, vv)) {
        return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
      }
      return MW_RESULT_OK;
    }
    if (t == MW_OBJ_LIST && mw_is_num(vm, iv)) {
      MwFloat d = mw_as_num(vm, iv);
      if (isnan(d) || isinf(d) || mw_floor(d) != d) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      if (!mw_list_set(vm, lv, mw_num_to_i32(vm, iv), vv)) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      return MW_RESULT_OK;
    }
  }
  /* Fallback: dispatch `[_]=(_)` method on user & static classes */
  uint16_t cid = mw_val_class_id(vm, lv);
  uint16_t lookup_cid = mw_lookup_recv_cid(vm, lv);
  MwMethodEntry m;
  if (mw_mlc_lookup(vm, lookup_cid, MW_SYM_SUBSCRIPT_SET, &m) &&
      (m.type == MW_METHOD_BLOCK_RAM || m.type == MW_METHOD_BLOCK_ROM ||
       m.type == MW_METHOD_PRIMITIVE || m.type == MW_METHOD_FOREIGN)) {
    const MwObjFn *cur_fn = mw_callee_fn(vm, cf->callee);
    uint32_t scratch_base = (uint32_t)cur_fn->max_regs;
    uint32_t abs_scratch = (uint32_t)cf->reg_base + scratch_base;
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rlv = mw_root_push(&rs, lv);
    MwRoot riv = mw_root_push(&rs, iv);
    MwRoot rvv = mw_root_push(&rs, vv);
    if (!mw_ensure_regs(vm, abs_scratch + 3u)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    MwReg *regs = mw_exec_regs_ptr(vm, ex);
    regs[abs_scratch].val = mw_root_get(&rs, rlv);
    regs[abs_scratch + 1u].val = mw_root_get(&rs, riv);
    regs[abs_scratch + 2u].val = mw_root_get(&rs, rvv);
    mw_roots_leave(&rs);
    if (m.type == MW_METHOD_PRIMITIVE) {
      if (m.payload >= vm->prim_count || vm->prim_table == NULL) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      const MwPrimitiveFn *prims = (const MwPrimitiveFn *)vm->prim_table;
      if (!prims[m.payload](vm, abs_scratch, 2u)) {
        MwValue err = vm->heap.oom_flag ? MW_ROM_STR_OOM : mw_vm_exec(vm)->error;
        return mw_vm_runtime_error(vm, err);
      }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      regs = mw_exec_regs_ptr(vm, ex);
      regs[cf->reg_base + vreg].val = regs[abs_scratch].val;
      return MW_RESULT_OK;
    }
    if (m.type == MW_METHOD_FOREIGN) {
      if (!mw_is_ram_obj(vm->foreign_methods) || m.payload >= vm->foreign_method_count) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      const MwObjRawBytes *fmb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_methods);
      MwForeignMethodFn ffn = NULL;
      memcpy(&ffn, mw_raw_data_const(fmb) + (size_t)m.payload * sizeof(MwForeignMethodFn),
             sizeof(MwForeignMethodFn));
      if (ffn == NULL) { return mw_vm_runtime_error(vm, MW_VAL_NULL); }
      MwResult fr = mw_invoke_foreign_fn(vm, ffn, abs_scratch, 2u);
      if (fr != MW_RESULT_OK) { return fr; }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      regs = mw_exec_regs_ptr(vm, ex);
      regs[cf->reg_base + vreg].val = regs[abs_scratch].val;
      return MW_RESULT_OK;
    }
    MwValue callee = (m.type == MW_METHOD_BLOCK_ROM) ? (MwValue)m.payload : mw_ram_val(m.payload);
    uint16_t owner = cid;
    if (mw_is_obj(callee) && mw_hdr_type(mw_as_obj(vm, callee)->hdr) == MW_OBJ_CLOSURE) {
      owner = mw_closure_owner_class_id((const MwObjClosure *)mw_as_obj(vm, callee));
    }
    MwResult r = mw_push_or_tail_frame(vm, scratch_base, vreg, callee, owner, 0u, false);
    return r;
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_list_add(MwVM *vm, uint32_t lreg, uint32_t vreg) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  if (!mw_list_add(vm, base[lreg].val, base[vreg].val)) {
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_map_new(MwVM *vm, uint32_t dst, uint32_t cap_hint) {
  MwValue m = MW_VAL_NULL;
  if (!mw_new_map(vm, cap_hint, &m)) {
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = m;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_map_get(MwVM *vm, uint32_t dst, uint32_t mreg, uint32_t kreg) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue kv = base[kreg].val;
  if (!mw_map_is_valid_key(vm, kv)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwValue out = MW_VAL_NULL;
  (void)mw_map_get(vm, base[mreg].val, kv, &out, NULL);
  base[dst].val = out;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_map_set(MwVM *vm, uint32_t mreg, uint32_t kreg, uint32_t vreg) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue kv = base[kreg].val;
  if (!mw_map_is_valid_key(vm, kv)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  if (!mw_map_set(vm, base[mreg].val, kv, base[vreg].val)) {
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_struct_load(MwVM *vm, uint32_t dst, uint32_t breg,
                                                uint32_t words) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue container = base[breg].val;
  int32_t idx = base[breg + 1u].i32;
  if (!mw_is_obj(container)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwObjList *list = (const MwObjList *)mw_as_obj(vm, container);
  if (idx < 0 || (uint32_t)idx >= list->count) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, list->data);
  const uint8_t *src = mw_raw_data_const(rb) + (size_t)idx * (size_t)words * 4u;
  for (uint32_t i = 0u; i < words; i++) {
    uint32_t w;
    memcpy(&w, src + i * 4u, 4u);
    base[dst + i].u32 = w;
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_struct_store(MwVM *vm, uint32_t src_reg, uint32_t breg,
                                                 uint32_t words) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue container = base[breg].val;
  int32_t idx = base[breg + 1u].i32;
  if (!mw_is_ram_obj(container)) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, container);
  if (idx < 0 || (uint32_t)idx >= list->count) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, list->data);
  uint8_t *dst = mw_raw_data(rb) + (size_t)idx * (size_t)words * 4u;
  for (uint32_t i = 0u; i < words; i++) {
    uint32_t w = base[src_reg + i].u32;
    memcpy(dst + i * 4u, &w, 4u);
  }
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_guard_num(MwVM *vm, MwReg *base, uint32_t dst, uint32_t src,
                                              uint32_t kind) {
  MwValue v = base[src].val;
  if ((kind & 0x80u) != 0u) {
    /* Unbox POD value struct (`slots = (kind & 0x7F) + 1`) from MW_OBJ_RAW_BYTES(STRUCT_POD) */
    uint32_t slots = (kind & 0x7Fu) + 1u;
    if (!mw_is_obj(v)) {
      MwValue emsg = MW_VAL_NULL;
      (void)mw_make_cstring(vm, "TypeError: Expected value struct.", &emsg);
      return mw_vm_runtime_error(vm, emsg);
    }
    const MwObj *o = mw_as_obj(vm, v);
    if (mw_hdr_type(o->hdr) != MW_OBJ_RAW_BYTES ||
        mw_hdr_flags(o->hdr) != MW_RAW_FLAG_STRUCT_POD ||
        (mw_hdr_aux24(o->hdr) & 0xFFu) != slots) {
      MwValue emsg = MW_VAL_NULL;
      (void)mw_make_cstring(vm, "TypeError: Struct type mismatch.", &emsg);
      return mw_vm_runtime_error(vm, emsg);
    }
    const uint8_t *raw = mw_raw_data_const((const MwObjRawBytes *)o);
    for (uint32_t i = 0u; i < slots; i++) {
      uint32_t w;
      memcpy(&w, raw + i * 4u, 4u);
      base[dst + i].u32 = w;
    }
    return MW_RESULT_OK;
  }
  if (kind == MW_RAW_BOOL) {
    if (!mw_is_bool(v)) {
      MwValue emsg = MW_VAL_NULL;
      (void)mw_make_cstring(vm, "TypeError: Expected Bool.", &emsg);
      return mw_vm_runtime_error(vm, emsg);
    }
    base[dst].u32 = mw_as_bool(v) ? 1u : 0u;
    return MW_RESULT_OK;
  }
  if (!mw_is_num(vm, v)) {
    MwValue emsg = MW_VAL_NULL;
    (void)mw_make_cstring(vm, "TypeError: Expected Num.", &emsg);
    return mw_vm_runtime_error(vm, emsg);
  }
  if (kind == MW_RAW_I32) {
    MwFloat d = mw_as_num(vm, v);
    int32_t i = mw_num_to_i32(vm, v);
    if ((MwFloat)i != d) {
      MwValue emsg = MW_VAL_NULL;
      (void)mw_make_cstring(vm, "TypeError: Expected Int.", &emsg);
      return mw_vm_runtime_error(vm, emsg);
    }
    base[dst].i32 = i;
    return MW_RESULT_OK;
  }
  if (kind == MW_RAW_U32) {
    MwFloat d = mw_as_num(vm, v);
    if (d < MW_F(0.0) || d > MW_F(4294967295.0)) {
      MwValue emsg = MW_VAL_NULL;
      (void)mw_make_cstring(vm, "TypeError: Expected U32.", &emsg);
      return mw_vm_runtime_error(vm, emsg);
    }
    base[dst].u32 = mw_num_to_u32(vm, v);
    return MW_RESULT_OK;
  }
  if (kind == MW_RAW_U8) {
    MwFloat d = mw_as_num(vm, v);
    int32_t i = mw_num_to_i32(vm, v);
    if ((MwFloat)i != d || i < 0 || i > 255) {
      MwValue emsg = MW_VAL_NULL;
      (void)mw_make_cstring(vm, "TypeError: Expected U8.", &emsg);
      return mw_vm_runtime_error(vm, emsg);
    }
    base[dst].u32 = (uint32_t)i;
    return MW_RESULT_OK;
  }
  if (kind == MW_RAW_F32) {
    base[dst].f32 = (float)mw_as_num(vm, v);
    return MW_RESULT_OK;
  }
  return mw_vm_runtime_error(vm, MW_VAL_NULL);
}

static MW_NOINLINE MwResult mw_slow_box_raw(MwVM *vm, uint32_t dst, uint32_t src, uint32_t kind) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  if ((kind & 0x80u) != 0u) {
    /* Box POD value struct (`slots = (kind & 0x7F) + 1`) into MW_OBJ_RAW_BYTES(STRUCT_POD) */
    uint32_t slots = (kind & 0x7Fu) + 1u;
    uint32_t nbytes = slots * 4u;
    uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + nbytes);
    if (off == 0u) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    const MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
    MwObjRawBytes *rb = (MwObjRawBytes *)(vm->heap_base + off);
    rb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_STRUCT_POD, slots);
    uint8_t *outp = mw_raw_data(rb);
    for (uint32_t i = 0u; i < slots; i++) {
      uint32_t w = base[src + i].u32;
      memcpy(outp + i * 4u, &w, 4u);
    }
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = mw_ram_val(off);
    return MW_RESULT_OK;
  }
  MwReg raw = mw_exec_regs_ptr(vm, ex)[cf->reg_base + src];
  MwValue out = MW_VAL_NULL;

  if (kind == MW_RAW_I32) {
    if (!mw_make_i32(vm, raw.i32, &out)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
  } else if (kind == MW_RAW_U32 || kind == MW_RAW_U8) {
    if (!mw_make_u32(vm, raw.u32, &out)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
  } else if (kind == MW_RAW_F32) {
    if (!mw_make_num(vm, (MwFloat)raw.f32, &out)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
  } else if (kind == MW_RAW_BOOL) {
    out = mw_bool_val(raw.u32 != 0u);
  }
  ex = mw_vm_exec(vm);
  cf = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = out;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_is_type(MwVM *vm, uint32_t dst, uint32_t vreg, uint32_t creg) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue val = base[vreg].val;
  MwValue target = base[creg].val;
  /* Check user/static `is(_)` operator override BEFORE built-in class check! */
  if (mw_is_obj(val)) {
    MwObjType vt = mw_hdr_type(mw_as_obj(vm, val)->hdr);
    if (vt == MW_OBJ_INSTANCE || vt == MW_OBJ_CLASS) {
      bool dispatched = false;
      MwResult r = mw_slow_dispatch_op(vm, dst, val, target, true, MW_SYM_IS, true, &dispatched);
      if (dispatched) {
        return r;
      }
      ex = mw_vm_exec(vm);
      cf = mw_cur_frame(vm);
      base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
    }
  }
  if (!mw_is_obj(target) || mw_hdr_type(mw_as_obj(vm, target)->hdr) != MW_OBJ_CLASS) {
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }
  uint16_t target_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, target));
  uint16_t cur_cid = mw_val_class_id(vm, val);
  /* For a Class object `Foo`, `Foo is Class` and `Foo is Object` walk `Foo.metaclass` -> Class -> Object! */
  if (mw_is_obj(val) && mw_hdr_type(mw_as_obj(vm, val)->hdr) == MW_OBJ_CLASS) {
    MwValue meta = ((const MwObjClass *)mw_as_obj(vm, val))->metaclass;
    cur_cid = mw_is_obj(meta) ? mw_class_id((const MwObjClass *)mw_as_obj(vm, meta)) : MW_CLS_CLASS;
  }
  bool match = (cur_cid == target_cid);
  if (!match && mw_is_obj(vm->class_table)) {
    const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
    if (cur_cid < mw_arr_cap(ct)) {
      MwValue cv = ((const MwValue *)(ct + 1))[cur_cid];
      while (mw_is_obj(cv)) {
        const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, cv);
        if (mw_class_id(cls) == target_cid) {
          match = true;
          break;
        }
        cv = cls->superclass;
      }
    }
  }
  base[dst].val = mw_bool_val(match);
  return MW_RESULT_OK;
}

static MW_NOINLINE bool mw_capture_upvalue(MwVM *vm, uint32_t abs_slot, bool is_raw,
                                           MwValue *out_uv) {
  MwExecState *ex = mw_vm_exec(vm);
  MwValue prev = MW_VAL_NULL;
  MwValue cur = ex->open_upvalues;
  while (mw_is_ram_obj(cur)) {
    const MwObjUpvalue *u = (const MwObjUpvalue *)mw_as_ram_ptr(vm, cur);
    uint32_t fl = mw_hdr_flags(u->hdr);
    uint32_t aux = mw_hdr_aux24(u->hdr);
    uint32_t uslot = ((fl & MW_UV_FLAG_RAW) != 0u) ? (aux & 0xFFFFu) : aux;
    if (uslot == abs_slot) {
      *out_uv = cur;
      return true;
    }
    if (uslot < abs_slot) {
      break;
    }
    prev = cur;
    cur = u->next;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rprev = mw_root_push(&rs, prev);
  MwRoot rcur = mw_root_push(&rs, cur);
  MwValue fib = MW_VAL_NULL;
#if MW_OPT_FIBERS
  fib = vm->fiber;
#endif
  MwValue uv_val = MW_VAL_NULL;
  if (!mw_new_upvalue(vm, fib, abs_slot, is_raw, 1u, &uv_val)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjUpvalue *nuv = (MwObjUpvalue *)mw_as_ram_ptr(vm, uv_val);
  nuv->next = mw_root_get(&rs, rcur);
  MwValue pv = mw_root_get(&rs, rprev);
  if (mw_is_ram_obj(pv)) {
    ((MwObjUpvalue *)mw_as_ram_ptr(vm, pv))->next = uv_val;
  } else {
    mw_vm_exec(vm)->open_upvalues = uv_val;
  }
  *out_uv = uv_val;
  mw_roots_leave(&rs);
  return true;
}

static MW_NOINLINE MwResult mw_slow_closure(MwVM *vm, uint32_t dst, uint16_t kidx) {
  MwCallFrame *cf = mw_cur_frame(vm);
  uint8_t seg = mw_callee_seg(vm, cf->callee);
  const MwObjFn *cur_fn = mw_callee_fn(vm, cf->callee);
  const MwValue *kp = mw_fn_kpool_ptr_seg(vm, cur_fn, seg);
  MwValue fn_val = mw_resolve_kval(vm, kp[kidx], seg);
  uint8_t num_uv = ((const MwObjFn *)mw_as_obj(vm, fn_val))->num_upvalues;

  MwRootScope rs = mw_roots_enter(vm);
  MwValue cl = MW_VAL_NULL;
  if (!mw_new_closure(vm, fn_val, cf->owner_class_id, &cl)) {
    mw_roots_leave(&rs);
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  MwRoot rcl = mw_root_push(&rs, cl);

  if (num_uv > 0u) {
    /* Upvalue descriptor table (uint16_t[num_uv]) sits in kpool[kidx + 1] */
    for (uint32_t i = 0u; i < num_uv; i++) {
      cf = mw_cur_frame(vm);
      seg = mw_callee_seg(vm, cf->callee);
      cur_fn = mw_callee_fn(vm, cf->callee);
      kp = mw_fn_kpool_ptr_seg(vm, cur_fn, seg);
      MwValue desc_v = mw_resolve_kval(vm, kp[kidx + 1u], seg);
      const MwObjRawBytes *desc_rb = (const MwObjRawBytes *)mw_as_obj(vm, desc_v);
      uint16_t d = 0u;
      memcpy(&d, mw_raw_data_const(desc_rb) + i * 2u, 2u);
      bool is_local = (d & 0x8000u) != 0u;
      bool is_raw = (d & 0x4000u) != 0u;
      uint32_t idx = d & 0x3FFFu;
      MwValue uv_val = MW_VAL_NULL;
      if (is_local) {
        if (!mw_capture_upvalue(vm, (uint32_t)cf->reg_base + idx, is_raw, &uv_val)) {
          mw_roots_leave(&rs);
          return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
        }
      } else {
        const MwObjClosure *encl = (const MwObjClosure *)mw_as_ram_ptr(vm, cf->callee);
        uv_val = ((const MwValue *)(encl + 1))[idx];
      }
      MwObjClosure *clo = (MwObjClosure *)mw_as_ram_ptr(vm, mw_root_get(&rs, rcl));
      mw_closure_upvalues(clo)[i] = uv_val;
    }
  }

  MwExecState *ex = mw_vm_exec(vm);
  cf = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = mw_root_get(&rs, rcl);
  mw_roots_leave(&rs);
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_range_new(MwVM *vm, uint32_t dst, uint32_t breg, bool incl) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwValue from_v = base[breg].val;
  MwValue to_v = base[breg + 1u].val;
  if (!mw_is_num(vm, from_v) || !mw_is_num(vm, to_v)) {
    MwValue emsg = MW_VAL_NULL;
    (void)mw_make_cstring(vm, "Right operand must be a number.", &emsg);
    return mw_vm_runtime_error(vm, emsg);
  }
  MwValue r = MW_VAL_NULL;
  if (!mw_new_range(vm, from_v, to_v, incl, &r)) {
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  ex = mw_vm_exec(vm);
  cf = mw_cur_frame(vm);
  mw_exec_regs_ptr(vm, ex)[cf->reg_base + dst].val = r;
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_str_interp(MwVM *vm, uint32_t dst, uint32_t start,
                                               uint32_t count) {
  MwExecState *ex = mw_vm_exec(vm);
  MwCallFrame *cf = mw_cur_frame(vm);
  MwReg *base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  size_t total = 0u;
  uint8_t scratch[4];
  for (uint32_t i = 0u; i < count; i++) {
    if (!mw_is_string(vm, base[start + i].val)) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    total += mw_str_view(vm, base[start + i].val, scratch).len;
  }
  if (total <= 3u) {
    uint8_t tmp[4];
    size_t pos = 0u;
    for (uint32_t i = 0u; i < count; i++) {
      MwStrSlice sl = mw_str_view(vm, base[start + i].val, scratch);
      memcpy(tmp + pos, sl.ptr, sl.len);
      pos += sl.len;
    }
    MwValue out = MW_VAL_NULL;
    (void)mw_make_string(vm, tmp, total, &out);
    base[dst].val = out;
    return MW_RESULT_OK;
  }
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + (uint32_t)total + 1u);
  if (off == 0u) {
    return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }
  /* Re-dereference base after allocation! */
  ex = mw_vm_exec(vm);
  cf = mw_cur_frame(vm);
  base = mw_exec_regs_ptr(vm, ex) + cf->reg_base;
  MwObjString *s = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst_bytes = mw_str_bytes_mut(s);
  size_t pos = 0u;
  for (uint32_t i = 0u; i < count; i++) {
    MwStrSlice sl = mw_str_view(vm, base[start + i].val, scratch);
    if (sl.len > 0u) {
      memcpy(dst_bytes + pos, sl.ptr, sl.len);
      pos += sl.len;
    }
  }
  dst_bytes[total] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst_bytes, total, &is_ascii);
  s->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, (uint32_t)total);
  s->hash = hash;
  base[dst].val = mw_ram_val(off);
  return MW_RESULT_OK;
}

static MW_NOINLINE MwResult mw_slow_meta_def(MwVM *vm, uint32_t a, uint32_t b, uint32_t c,
                                             uint32_t aux) {
  MwCallFrame *cf = mw_cur_frame(vm);
  uint8_t seg = mw_callee_seg(vm, cf->callee);
  const MwObjFn *cur_fn = mw_callee_fn(vm, cf->callee);
  const MwValue *kp = mw_fn_kpool_ptr_seg(vm, cur_fn, seg);

  if (c == 0u) {
    /* META_DEF_CLASS: R[a] = new class(name=K[aux & 0xFFFF], super=R[b] or Object, fields=(aux>>16)&0xFF, foreign=(aux>>24)&1) */
    uint16_t name_k = (uint16_t)(aux & 0xFFFFu);
    uint8_t num_fields = (uint8_t)((aux >> 16u) & 0xFFu);
    bool is_foreign_cls = ((aux >> 24u) & 1u) != 0u;
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rname = mw_root_push(&rs, mw_resolve_kval(vm, kp[name_k], seg));

    /* During core bootstrap, reopen existing core/builtin classes (`Sequence`, `String`, `List`, `Map`, `System`, `Random`)! */
    if (vm->core_bootstrap && mw_is_ram_obj(vm->class_table)) {
      const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
      uint32_t cap = mw_arr_cap(ct);
      for (uint32_t cid = 0u; cid < vm->class_count && cid < cap; cid++) {
        MwValue cv = ((const MwValue *)(ct + 1))[cid];
        if (mw_is_ram_obj(cv)) {
          const MwObjClass *existing = (const MwObjClass *)mw_as_obj(vm, cv);
          if (mw_values_equal(vm, existing->name, mw_root_get(&rs, rname))) {
            MwExecState *ex = mw_vm_exec(vm);
            mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val = cv;
            mw_roots_leave(&rs);
            return MW_RESULT_OK;
          }
        }
      }
    }
    MwValue sup = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->class_table))[MW_CLS_OBJECT];
    if (b != 0xFFu) {
      MwExecState *ex = mw_vm_exec(vm);
      sup = mw_exec_regs_ptr(vm, ex)[cf->reg_base + b].val;
      if (!mw_is_obj(sup) || mw_hdr_type(mw_as_obj(vm, sup)->hdr) != MW_OBJ_CLASS) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      uint16_t sup_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, sup));
      /* Wren 0.4 forbids inheriting from sealed core classes */
      if (sup_cid == MW_CLS_BOOL || sup_cid == MW_CLS_CLASS || sup_cid == MW_CLS_FIBER ||
          sup_cid == MW_CLS_FN || sup_cid == MW_CLS_NULL || sup_cid == MW_CLS_NUM ||
          sup_cid == MW_CLS_RANGE || sup_cid == MW_CLS_STRING || sup_cid == MW_CLS_SYSTEM ||
          sup_cid == MW_CLS_LIST || sup_cid == MW_CLS_MAP) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      /* Reject foreign class inheriting from a class with fields, or total fields > 255 */
      const MwObjClass *sc_obj = (const MwObjClass *)mw_as_obj(vm, sup);
      uint32_t sup_total = (uint32_t)sc_obj->field_base + (uint32_t)mw_class_num_fields(sc_obj);
      if (is_foreign_cls && sup_total > 0u) {
        mw_roots_leave(&rs);
        MwValue emsg = MW_VAL_NULL;
        (void)mw_make_cstring(vm, "Foreign class may not inherit from a class with fields.", &emsg);
        return mw_vm_runtime_error(vm, emsg);
      }
      if (sup_total + (uint32_t)num_fields > 255u) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
    }
    MwRoot rsup = mw_root_push(&rs, sup);

    /* Allocate class + its metaclass ("<Name> metaclass", inherits from Class) */
    uint16_t cls_cid = 0xFFFFu;
    MwValue cls_val = MW_VAL_NULL;
    if (!mw_new_class(vm, mw_root_get(&rs, rname), mw_root_get(&rs, rsup), num_fields,
                      0xFFFFFFFFu, is_foreign_cls, &cls_cid, &cls_val)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    MwRoot rcls = mw_root_push(&rs, cls_val);

    /* Query embedder for foreign class allocate/finalize hooks */
    if (is_foreign_cls) {
      if (vm->config.bind_foreign_class_fn == NULL) {
        mw_roots_leave(&rs);
        MwValue emsg = MW_VAL_NULL;
        (void)mw_make_cstring(vm, "Could not find foreign class.", &emsg);
        return mw_vm_runtime_error(vm, emsg);
      }
      char mod_buf[96], cls_buf[96];
      const char *mname_c = "main";
      cf = mw_cur_frame(vm);
      cur_fn = mw_callee_fn(vm, cf->callee);
      MwValue mv = mw_resolve_active_module(vm, cf, cur_fn);
      if (mw_is_obj(mv)) {
        const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mv);
        if (mw_is_string(vm, mo->name)) {
          uint8_t sc[4];
          MwStrSlice sl = mw_str_view(vm, mo->name, sc);
          size_t n = (sl.len < sizeof(mod_buf) - 1u) ? (size_t)sl.len : (sizeof(mod_buf) - 1u);
          memcpy(mod_buf, sl.ptr, n);
          mod_buf[n] = '\0';
          mname_c = mod_buf;
        }
      }
      uint8_t sc2[4];
      MwStrSlice csl = mw_str_view(vm, mw_root_get(&rs, rname), sc2);
      size_t cn = (csl.len < sizeof(cls_buf) - 1u) ? (size_t)csl.len : (sizeof(cls_buf) - 1u);
      memcpy(cls_buf, csl.ptr, cn);
      cls_buf[cn] = '\0';
      MwForeignClassMethods fcm = vm->config.bind_foreign_class_fn(vm, mname_c, cls_buf);
      if (fcm.allocate == NULL) {
        mw_roots_leave(&rs);
        MwValue emsg = MW_VAL_NULL;
        (void)mw_make_cstring(vm, "Could not find foreign class allocator.", &emsg);
        return mw_vm_runtime_error(vm, emsg);
      }
      if (!mw_set_foreign_class_hooks(vm, cls_cid, fcm)) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
      }
    }
    /* Build "<Name> metaclass" string */
    MwValue meta_name = mw_root_get(&rs, rname);
    {
      uint8_t sc[4];
      MwStrSlice nsl = mw_str_view(vm, meta_name, sc);
      uint8_t mbuf[96];
      size_t nlen = (nsl.len < 80u) ? (size_t)nsl.len : 80u;
      memcpy(mbuf, nsl.ptr, nlen);
      memcpy(mbuf + nlen, " metaclass", 10u);
      (void)mw_make_string(vm, mbuf, nlen + 10u, &meta_name);
    }
    MwRoot rmname = mw_root_push(&rs, meta_name);
    MwValue class_cls = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->class_table))[MW_CLS_CLASS];
    uint16_t meta_cid = 0xFFFFu;
    MwValue meta_val = MW_VAL_NULL;
    if (!mw_new_class(vm, mw_root_get(&rs, rmname), class_cls, 0u, 0u, false, &meta_cid, &meta_val)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    ((MwObjClass *)mw_as_ram_ptr(vm, mw_root_get(&rs, rcls)))->metaclass = meta_val;

    MwExecState *ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val = mw_root_get(&rs, rcls);
    mw_roots_leave(&rs);
    return MW_RESULT_OK;
  }

  if (c == 1u) {
    /* META_DEF_BIND_METHOD: bind K[aux >> 16] on R[a] (b: 0=inst, 1=static, 2=ctor, 3=foreign inst, 4=foreign static) at sym (aux & 0xFFFF) */
    uint16_t sym_id = mw_remap_sym(vm, seg, (uint16_t)(aux & 0xFFFFu));
    if (b == 3u || b == 4u) {
      if (vm->config.bind_foreign_method_fn == NULL) {
        MwValue emsg = MW_VAL_NULL;
        (void)mw_make_cstring(vm, "Could not find foreign method.", &emsg);
        return mw_vm_runtime_error(vm, emsg);
      }
      MwExecState *ex = mw_vm_exec(vm);
      MwValue cls_val = mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val;
      if (!mw_is_ram_obj(cls_val)) {
        return mw_vm_runtime_error(vm, MW_VAL_NULL);
      }
      bool is_static = (b == 4u);
      const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, cls_val);
      MwValue target_cls = is_static ? cls->metaclass : cls_val;
      if (!mw_is_ram_obj(target_cls)) { target_cls = cls_val; }

      char mod_buf[96], cls_buf[96], sig_buf[96];
      const char *mname_c = "main";
      MwValue mv = mw_resolve_active_module(vm, cf, cur_fn);
      if (mw_is_obj(mv)) {
        const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mv);
        if (mw_is_string(vm, mo->name)) {
          uint8_t sc[4];
          MwStrSlice sl = mw_str_view(vm, mo->name, sc);
          size_t n = (sl.len < sizeof(mod_buf) - 1u) ? (size_t)sl.len : (sizeof(mod_buf) - 1u);
          memcpy(mod_buf, sl.ptr, n);
          mod_buf[n] = '\0';
          mname_c = mod_buf;
        }
      }
      {
        uint8_t sc[4];
        MwStrSlice csl = mw_str_view(vm, cls->name, sc);
        size_t n = (csl.len < sizeof(cls_buf) - 1u) ? (size_t)csl.len : (sizeof(cls_buf) - 1u);
        memcpy(cls_buf, csl.ptr, n);
        cls_buf[n] = '\0';
      }
      static const char *const k_core_sigs[30] = {
        "+(_)", "-(_)", "*(_)", "/(_)", "%(_)", "-", "==(_)", "!=(_)", "<(_)", "<=(_)",
        ">(_)", ">=(_)", "!", "&(_)", "|(_)", "^(_)", "~", "<<(_)", ">>(_)", "[_]",
        "[_]=(_)", "iterate(_)", "iteratorValue(_)", "toString", "add(_)", "count",
        "..(_)", "...(_)", "is(_)", "print(_)"
      };
      const char *sig_c = "";
      if (sym_id < 30u) {
        sig_c = k_core_sigs[sym_id];
      } else if (sym_id >= MW_SYM_CORE_BASE && mw_is_obj(vm->method_names)) {
        uint32_t dyn_idx = (uint32_t)sym_id - MW_SYM_CORE_BASE;
        if (dyn_idx < vm->method_count) {
          const MwObjArray *marr = (const MwObjArray *)mw_as_obj(vm, vm->method_names);
          MwValue sv = ((const MwValue *)(marr + 1))[dyn_idx];
          if (mw_is_string(vm, sv)) {
            uint8_t sc[4];
            MwStrSlice sl = mw_str_view(vm, sv, sc);
            size_t n = (sl.len < sizeof(sig_buf) - 1u) ? (size_t)sl.len : (sizeof(sig_buf) - 1u);
            memcpy(sig_buf, sl.ptr, n);
            sig_buf[n] = '\0';
            sig_c = sig_buf;
          }
        }
      }
      MwForeignMethodFn ffn = vm->config.bind_foreign_method_fn(vm, mname_c, cls_buf, is_static, sig_c);
      if (ffn == NULL) {
        MwValue emsg = MW_VAL_NULL;
        (void)mw_make_cstring(vm, "Could not find foreign method.", &emsg);
        return mw_vm_runtime_error(vm, emsg);
      }
      MwRootScope rs = mw_roots_enter(vm);
      MwRoot rtcls = mw_root_push(&rs, target_cls);
      uint32_t fidx = 0u;
      if (!mw_register_foreign_method(vm, ffn, &fidx)) {
        mw_roots_leave(&rs);
        return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
      }
      uint8_t farity = 0u;
      for (const char *p = sig_c; *p != '\0'; p++) {
        if (*p == '_') { farity++; }
      }
      MwMethodEntry me;
      me.symbol = sym_id;
      me.type = (uint8_t)MW_METHOD_FOREIGN;
      me.arity = farity;
      me.payload = fidx;
      bool ok = mw_class_bind_method(vm, mw_root_get(&rs, rtcls), me);
      mw_roots_leave(&rs);
      return ok ? MW_RESULT_OK : mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    uint16_t fn_k = (uint16_t)((aux >> 16u) & 0xFFFFu);
    MwExecState *ex = mw_vm_exec(vm);
    MwValue cls_val = mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val;
    MwValue fn_val = mw_resolve_kval(vm, kp[fn_k], seg);
    if (!mw_is_ram_obj(cls_val)) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    MwObjClass *cls = (MwObjClass *)mw_as_ram_ptr(vm, cls_val);
    uint16_t owner_cid = mw_class_id(cls);
    MwValue target_cls = (b == 0u) ? cls_val : cls->metaclass;
    if (!mw_is_ram_obj(target_cls)) {
      target_cls = cls_val;
    }

    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rcls = mw_root_push(&rs, cls_val);
    MwRoot rtcls = mw_root_push(&rs, target_cls);
    MwValue cl_val = MW_VAL_NULL;
    if (!mw_new_closure(vm, fn_val, owner_cid, &cl_val)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    const MwObjFn *fno = (const MwObjFn *)mw_as_obj(vm, ((MwObjClosure *)mw_as_ram_ptr(vm, cl_val))->fn);
    MwMethodEntry me;
    me.symbol = sym_id;
    me.type = (b == 2u) ? (uint8_t)MW_METHOD_CTOR_RAM : (uint8_t)MW_METHOD_BLOCK_RAM;
    me.arity = fno->arity;
    me.payload = mw_as_ram_off(cl_val);
    MwRoot rcl = mw_root_push(&rs, cl_val);
    bool ok = mw_class_bind_method(vm, mw_root_get(&rs, rtcls), me);
    MW_UNUSED(rcl);
    MW_UNUSED(rcls);
    mw_roots_leave(&rs);
    return ok ? MW_RESULT_OK : mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
  }

  if (c == 2u) {
    /* META_DEF_TYPED_LIST: R[a] = TypedList(shift=b, prim_kind=(aux>>16)&0xFF, cap=aux&0xFFFF) */
    MwValue tl = MW_VAL_NULL;
    if (!mw_new_typed_list(vm, (uint8_t)b, (uint8_t)((aux >> 16u) & 0xFFu), aux & 0xFFFFu, &tl)) {
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    MwExecState *ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val = tl;
    return MW_RESULT_OK;
  }

  if (c == 3u) {
    /* META_DEF_IMPORT: R[a] = loaded MwObjModule for name K[aux & 0xFFFF] */
    uint16_t name_k = (uint16_t)(aux & 0xFFFFu);
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rmname = mw_root_push(&rs, mw_resolve_kval(vm, kp[name_k], seg));

    /* Resolve relative paths ("./a", "../b") against importer's module name for shared/cyclic caching! */
    uint8_t sc1[4], sc2[4];
    MwStrSlice nsl = mw_str_view(vm, mw_root_get(&rs, rmname), sc1);
    char raw_name[256];
    size_t nlen = (nsl.len < 255u) ? (size_t)nsl.len : 255u;
    memcpy(raw_name, nsl.ptr, nlen);
    raw_name[nlen] = '\0';

    char imp_buf[256];
    imp_buf[0] = '\0';
    MwValue cur_mod_v = mw_resolve_active_module(vm, cf, cur_fn);
    if (mw_is_obj(cur_mod_v)) {
      const MwObjModule *cm = (const MwObjModule *)mw_as_obj(vm, cur_mod_v);
      if (mw_is_string(vm, cm->name)) {
        MwStrSlice isl = mw_str_view(vm, cm->name, sc2);
        size_t ilen = (isl.len < 255u) ? (size_t)isl.len : 255u;
        memcpy(imp_buf, isl.ptr, ilen);
        imp_buf[ilen] = '\0';
      }
    }

    char resolved[512];
    if (raw_name[0] == '.' && (raw_name[1] == '/' || (raw_name[1] == '.' && raw_name[2] == '/'))) {
      /* Join dir(imp_buf) + raw_name and normalize `.` and `..` segments */
      char joined[512];
      size_t jlen = 0u;
      const char *slash = strrchr(imp_buf, '/');
      if (slash != NULL) {
        size_t dlen = (size_t)(slash - imp_buf + 1);
        if (dlen < 250u) {
          memcpy(joined, imp_buf, dlen);
          jlen = dlen;
        }
      }
      memcpy(joined + jlen, raw_name, nlen);
      jlen += nlen;
      joined[jlen] = '\0';

      const char *segs[64];
      size_t slens[64];
      size_t nsegs = 0u;
      bool abs_path = (joined[0] == '/');
      size_t p = abs_path ? 1u : 0u;
      while (p < jlen) {
        while (p < jlen && joined[p] == '/') { p++; }
        size_t st = p;
        while (p < jlen && joined[p] != '/') { p++; }
        size_t sl = p - st;
        if (sl == 0u || (sl == 1u && joined[st] == '.')) {
          continue;
        }
        if (sl == 2u && joined[st] == '.' && joined[st + 1u] == '.') {
          if (nsegs > 0u) { nsegs--; }
          continue;
        }
        if (nsegs < 64u) {
          segs[nsegs] = joined + st;
          slens[nsegs] = sl;
          nsegs++;
        }
      }
      size_t rp = 0u;
      if (abs_path) { resolved[rp++] = '/'; }
      for (size_t s = 0u; s < nsegs; s++) {
        if (s > 0u && rp < sizeof(resolved) - 1u) { resolved[rp++] = '/'; }
        size_t cp = slens[s];
        if (rp + cp >= sizeof(resolved)) { cp = sizeof(resolved) - 1u - rp; }
        memcpy(resolved + rp, segs[s], cp);
        rp += cp;
      }
      resolved[rp] = '\0';
    } else {
      memcpy(resolved, raw_name, nlen + 1u);
    }

    MwValue key_val = MW_VAL_NULL;
    if (!mw_make_cstring(vm, resolved, &key_val)) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_ROM_STR_OOM);
    }
    MwRoot rkey = mw_root_push(&rs, key_val);

    MwValue mod_v = MW_VAL_NULL;
    bool found = false;
    if (mw_is_obj(vm->modules)) {
      (void)mw_map_get(vm, vm->modules, mw_root_get(&rs, rkey), &mod_v, &found);
    }
    if (!found && vm->config.load_module_fn != NULL) {
#if MW_OPT_COMPILER
      size_t src_len = 0u;
      const char *src = vm->config.load_module_fn(vm, imp_buf[0] ? imp_buf : NULL, resolved, &src_len);
      if (src != NULL) {
        MwValue mfn = MW_VAL_NULL;
        MwResult cr = mw_compile_source(vm, resolved, src, src_len, &mfn);
        if (vm->config.load_module_complete_fn != NULL) {
          vm->config.load_module_complete_fn(vm, resolved, src);
        }
        if (cr != MW_RESULT_OK) {
          mw_roots_leave(&rs);
          return cr;
        }
        MwRoot rmfn = mw_root_push(&rs, mfn);
        MwValue new_mod = ((const MwObjFn *)mw_as_obj(vm, mfn))->module;
        MwRoot rnewmod = mw_root_push(&rs, new_mod);
        (void)mw_map_set(vm, vm->modules, mw_root_get(&rs, rkey), mw_root_get(&rs, rnewmod));

        /* Execute imported module in isolated fiber/exec state, preserving caller fiber & active_module! */
        MwRoot rsaved_mod = mw_root_push(&rs, vm->active_module);
#if MW_OPT_FIBERS
        MwRoot rsaved_fib = mw_root_push(&rs, vm->fiber);
        MwResult er = mw_vm_exec_fn(vm, mw_root_get(&rs, rmfn), NULL);
        vm->fiber = mw_root_get(&rs, rsaved_fib);
#else
        MwResult er = MW_RESULT_OK;
        MW_UNUSED(rmfn);
#endif
        vm->active_module = mw_root_get(&rs, rsaved_mod);
        if (er != MW_RESULT_OK) {
          mw_roots_leave(&rs);
          return er;
        }
        mod_v = mw_root_get(&rs, rnewmod);
        found = true;
      }
#endif
    }
    if (!found) {
      mw_roots_leave(&rs);
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    MwExecState *ex = mw_vm_exec(vm);
    cf = mw_cur_frame(vm);
    mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val = mod_v;
    mw_roots_leave(&rs);
    return MW_RESULT_OK;
  }

  if (c == 4u) {
    /* META_DEF_IMPORT_VAR: R[a] = mod(R[b]).var(K[aux & 0xFFFF]) */
    uint16_t vname_k = (uint16_t)(aux & 0xFFFFu);
    MwExecState *ex = mw_vm_exec(vm);
    MwValue mod_v = mw_exec_regs_ptr(vm, ex)[cf->reg_base + b].val;
    MwValue vname = mw_resolve_kval(vm, kp[vname_k], seg);
    if (!mw_is_obj(mod_v) || mw_hdr_type(mw_as_obj(vm, mod_v)->hdr) != MW_OBJ_MODULE) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwObjModule *mod = (const MwObjModule *)mw_as_obj(vm, mod_v);
    if (!mw_is_obj(mod->var_names) || !mw_is_obj(mod->variables)) {
      return mw_vm_runtime_error(vm, MW_VAL_NULL);
    }
    const MwObjArray *narr = (const MwObjArray *)mw_as_obj(vm, mod->var_names);
    const MwObjArray *varr = (const MwObjArray *)mw_as_obj(vm, mod->variables);
    const MwValue *names = (const MwValue *)(narr + 1);
    const MwValue *vals = (const MwValue *)(varr + 1);
    uint32_t lim = (mod->var_count < mw_arr_cap(narr)) ? mod->var_count : mw_arr_cap(narr);
    for (uint32_t i = 0u; i < lim; i++) {
      if (!mw_is_null(names[i]) && mw_values_equal(vm, names[i], vname)) {
        mw_exec_regs_ptr(vm, ex)[cf->reg_base + a].val = vals[i];
        return MW_RESULT_OK;
      }
    }
    return mw_vm_runtime_error(vm, MW_VAL_NULL);
  }

  return MW_RESULT_OK;
}

/* ===========================================================================
 * 3-Backend Dispatch Loop (TAILCALL | COMPUTED-GOTO | ARM TBH SWITCH)
 * =========================================================================== */

#define MW_RELOAD_FRAME() mw_load_active_frame(vm, &pc, &base, &kpool)

#define MW_BUDGET_CHECK()                                                   \
  do {                                                                      \
    if (MW_UNLIKELY(--vm->budget <= 0)) {                                   \
      if (vm->budget_limit != 0u) {                                         \
        mw_store_active_pc(vm, pc);                                         \
        MW_RETURN(MW_RESULT_INSTRUCTION_LIMIT);                             \
      }                                                                     \
      vm->budget = INT32_MAX;                                               \
    }                                                                       \
  } while (0)

#if MW_OPT_FIBERS
#define MW_CHECK_FIBER_SUSPENDED()                                          \
  do {                                                                      \
    if (MW_UNLIKELY(mw_is_null(vm->fiber))) {                               \
      MW_RETURN(MW_RESULT_OK);                                              \
    }                                                                       \
  } while (0)
#else
#define MW_CHECK_FIBER_SUSPENDED() ((void)0)
#endif

#define MW_CALL_SLOW(expr)                                                  \
  do {                                                                      \
    mw_store_active_pc(vm, pc);                                             \
    MwResult _res = (expr);                                                 \
    if (MW_UNLIKELY(_res != MW_RESULT_OK)) {                                \
      MW_RETURN(_res);                                                      \
    }                                                                       \
    MW_CHECK_FIBER_SUSPENDED();                                             \
    MW_RELOAD_FRAME();                                                      \
  } while (0)

#define MW_CALL_FRAME_CHANGE(expr) MW_CALL_SLOW(expr)

#if MW_DISPATCH_MODE == MW_DISPATCH_TAILCALL
/* -------- Backend 1: Clang preserve_none + musttail (0 spills on 64b) -------- */
#define MW_OP_CC    __attribute__((preserve_none))
#define MW_MUSTTAIL __attribute__((musttail))
#define MW_VM_PARAMS                                                        \
  MwVM *vm, const uint32_t *pc, MwReg *base, uint8_t *heap_base,            \
      const MwValue *kpool, uint32_t insn
#define MW_VM_ARGS vm, pc, base, heap_base, kpool, insn

typedef MwResult(MW_OP_CC *MwOpHandler)(MW_VM_PARAMS);

#define MW_DECL_OP(name) static MwResult MW_OP_CC mw_op_##name(MW_VM_PARAMS);
#define MW_TBL_OP(name)  mw_op_##name,
MW_OP_LIST(MW_DECL_OP)
static const MwOpHandler MW_DISPATCH_TABLE_ATTR mw_dispatch_table[MW_OP_COUNT] = { MW_OP_LIST(MW_TBL_OP) };
#undef MW_DECL_OP
#undef MW_TBL_OP

#define MW_OP(name)                                                         \
  static MwResult MW_OP_CC mw_op_##name(MW_VM_PARAMS) {                     \
    (void)vm; (void)pc; (void)base; (void)heap_base; (void)kpool; (void)insn;
#define MW_NEXT()                                                           \
  do {                                                                      \
    insn = *pc++;                                                           \
    MW_MUSTTAIL return mw_dispatch_table[MW_INSN_OP(insn)](MW_VM_ARGS);     \
  } while (0)
#define MW_RETURN(res) return (res)
#define MW_END_OP()    }

#include "vm/mw_vm_ops.inc"

MW_HOT_FUNC MwResult mw_vm_run(MwVM *vm) {
  const uint32_t *pc = NULL;
  MwReg *base = NULL;
  const MwValue *kpool = NULL;
  uint8_t *heap_base = vm->heap_base;
  mw_load_active_frame(vm, &pc, &base, &kpool);
  uint32_t insn = *pc++;
  return mw_dispatch_table[MW_INSN_OP(insn)](MW_VM_ARGS);
}

#elif MW_DISPATCH_MODE == MW_DISPATCH_GOTO
/* -------- Backend 2: GCC/Clang Computed-Goto (.rodata table) -------- */
#define MW_GOTO_NEXT()                                                      \
  do {                                                                      \
    insn = *pc++;                                                           \
    _Pragma("GCC diagnostic push")                                          \
    _Pragma("GCC diagnostic ignored \"-Wpedantic\"")                        \
    goto *mw_dispatch_table[MW_INSN_OP(insn)];                              \
    _Pragma("GCC diagnostic pop")                                           \
  } while (0)

MW_HOT_FUNC MwResult mw_vm_run(MwVM *vm) {
#define MW_LBL_OP(name) &&mw_lbl_##name,
  _Pragma("GCC diagnostic push")
  _Pragma("GCC diagnostic ignored \"-Wpedantic\"")
  static const void *const MW_DISPATCH_TABLE_ATTR mw_dispatch_table[MW_OP_COUNT] = { MW_OP_LIST(MW_LBL_OP) };
  _Pragma("GCC diagnostic pop")
#undef MW_LBL_OP

  const uint32_t *pc = NULL;
  MwReg *base = NULL;
  const MwValue *kpool = NULL;
  uint8_t *heap_base = vm->heap_base;
  mw_load_active_frame(vm, &pc, &base, &kpool);
  uint32_t insn = 0u;

  MW_GOTO_NEXT();

#define MW_OP(name)    mw_lbl_##name: {
#define MW_NEXT()      MW_GOTO_NEXT()
#define MW_RETURN(res) return (res)
#define MW_END_OP()    }

#include "vm/mw_vm_ops.inc"
}

#else
/* -------- Backend 3: Strict ISO C99 Switch (ARM Cortex-M0+/M4 TBH) -------- */
MW_HOT_FUNC MwResult mw_vm_run(MwVM *vm) {
  const uint32_t *pc = NULL;
  MwReg *base = NULL;
  const MwValue *kpool = NULL;
  uint8_t *heap_base = vm->heap_base;
  mw_load_active_frame(vm, &pc, &base, &kpool);
  uint32_t insn = 0u;

mw_dispatch_top:
  insn = *pc++;
  switch (MW_INSN_OP(insn)) {
#define MW_OP(name)    case MW_OP_##name: {
#define MW_NEXT()      goto mw_dispatch_top
#define MW_RETURN(res) return (res)
#define MW_END_OP()    } goto mw_dispatch_top;

#include "vm/mw_vm_ops.inc"

    default:
      MW_UNREACHABLE();
  }
}
#endif
