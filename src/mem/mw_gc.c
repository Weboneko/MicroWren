#include "mem/mw_mem.h"

/* ===========================================================================
 * Compressor Sliding Mark-Compact Garbage Collector
 *
 * 4 Deterministic, Zero-Malloc Passes:
 *   Pass 1 (Mark):      Fixed gray stack + leaf fast-path + header GRAY overflow scan.
 *   Pass 2 (Index):     Dense-prefix skip (first_dead_off), UAF-free FOREIGN finalizers,
 *                       live-word bitmap + 128B block-offset prefix sums.
 *   Pass 3 (Fixup):     O(1) popcount forwarding on roots & live objects + Pass 3 Epilogue
 *                       (defers klass->ref_bitmap_ext and class_table[] until after heap scan).
 *   Pass 4 (Slide):     Linear memmove starting at first_dead_off + MLC flush.
 *                       Under MW_STRESS_GC=1, alternates heap_start 8 <-> 16 with overlap-safe
 *                       pre-memmove and 0xDE tail poisoning so 100% of objects move every GC.
 * =========================================================================== */

/* ---------------------------------------------------------------------------
 * O(1) Loop-Free Popcount Forwarding Function
 * --------------------------------------------------------------------------- */
static inline uint32_t mw_gc_forward(const MwHeap *h, uint32_t old_off) {
  MW_ASSERT(old_off >= h->start && old_off < h->top);
  MW_ASSERT((old_off & (MW_HEAP_ALIGN - 1u)) == 0u);
  if (old_off < h->first_dead_off) {
    return old_off;
  }
  uint32_t word_idx = old_off >> 2u;
  uint32_t blk = word_idx >> 5u;
  uint32_t bit = word_idx & 31u;
  MW_ASSERT(blk < h->num_blocks);
  MW_ASSERT((h->live_bitmap[blk] & (1u << bit)) != 0u);
  uint32_t mask = (bit == 0u) ? 0u : ((1u << bit) - 1u);
  uint32_t before = mw_popcount32(h->live_bitmap[blk] & mask);
  uint32_t base_w = h->wide_blocks ? h->block_off32[blk] : (uint32_t)h->block_off16[blk];
  return (base_w + before) << 2u;
}

static inline void mw_gc_fix_val(const MwHeap *h, MwValue *slot) {
  MwValue v = *slot;
  if (!mw_is_ram_obj(v)) {
    return;
  }
  uint32_t old_off = mw_as_ram_off(v);
  if (old_off < h->first_dead_off) {
    return;
  }
  *slot = mw_ram_val(mw_gc_forward(h, old_off));
}

/* Helper to look up a class by 16-bit class_id via vm->class_table (pre-Epilogue!) */
static const MwObjClass *gc_lookup_class(const MwVM *vm, uint16_t class_id) {
  if (!mw_is_obj(vm->class_table)) {
    return NULL;
  }
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  if (class_id >= mw_arr_cap(ct)) {
    return NULL;
  }
  const MwValue *vals = (const MwValue *)(ct + 1);
  MwValue cv = vals[class_id];
  if (!mw_is_obj(cv)) {
    return NULL;
  }
  return (const MwObjClass *)mw_as_obj(vm, cv);
}

/* Returns true if an object type is a pure GC leaf (never holds outgoing RAM refs). */
static bool gc_is_leaf(const MwObj *obj) {
  MwObjHeader h = obj->hdr;
  MwObjType t = mw_hdr_type(h);
  uint32_t fl = mw_hdr_flags(h);

  switch (t) {
    case MW_OBJ_NUM:
    case MW_OBJ_STRING:
      return true;
    case MW_OBJ_INSTANCE:
      return fl == MW_INST_FLAG_NO_REFS;
    case MW_OBJ_UPVALUE:
      return fl == (MW_UV_FLAG_CLOSED | MW_UV_FLAG_RAW);
    case MW_OBJ_RAW_BYTES:
      return fl != MW_RAW_FLAG_STRUCT_ARRAY;
    case MW_OBJ_ARRAY:
      /* CALL_FRAME arrays are traced directly by their owning MwExecState */
      return fl == MW_ARR_KIND_CALL_FRAME;
    default:
      return false;
  }
}

/* ---------------------------------------------------------------------------
 * Pass 1: Mark & Gray Stack
 * --------------------------------------------------------------------------- */
static void gc_mark_off(MwVM *vm, uint32_t off) {
  MwHeap *h = &vm->heap;
  MW_ASSERT(off >= h->start && off < h->top);
  MwObj *obj = (MwObj *)(h->base + off);
  if (mw_hdr_is_marked(obj->hdr)) {
    return;
  }
  if (gc_is_leaf(obj)) {
    obj->hdr.word |= MW_HDR_MARK_BIT;
    return;
  }
  obj->hdr.word |= (MW_HDR_MARK_BIT | MW_HDR_GRAY_BIT);
  if (h->gray_top < MW_GC_GRAY_STACK_SIZE) {
    h->gray_stack[h->gray_top++] = off;
  } else {
    h->mark_overflow = true;
  }
}

static void gc_mark_val(MwVM *vm, MwValue v) {
  if (mw_is_ram_obj(v)) {
    gc_mark_off(vm, mw_as_ram_off(v));
  }
}

/* Mark header ONLY (do NOT enqueue for generic blackening) for private fiber backing buffers */
static void gc_mark_opaque_val(MwVM *vm, MwValue v) {
  if (!mw_is_ram_obj(v)) {
    return;
  }
  uint32_t off = mw_as_ram_off(v);
  MwObj *obj = (MwObj *)(vm->heap.base + off);
  obj->hdr.word |= MW_HDR_MARK_BIT;
}

static void gc_mark_class_id(MwVM *vm, uint16_t class_id) {
  if (!mw_is_obj(vm->class_table)) {
    return;
  }
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  if (class_id < mw_arr_cap(ct)) {
    const MwValue *vals = (const MwValue *)(ct + 1);
    gc_mark_val(vm, vals[class_id]);
  }
}

/* Resolve the MwObjFn for a frame's callee (supports both 0-closure MwObjFn and MwObjClosure) */
static const MwObjFn *gc_frame_fn(const MwVM *vm, MwValue callee) {
  if (!mw_is_obj(callee)) {
    return NULL;
  }
  const MwObj *o = mw_as_obj(vm, callee);
  if (mw_hdr_type(o->hdr) == MW_OBJ_FN) {
    return (const MwObjFn *)o;
  }
  if (mw_hdr_type(o->hdr) == MW_OBJ_CLOSURE) {
    const MwObjClosure *cl = (const MwObjClosure *)o;
    if (mw_is_obj(cl->fn)) {
      return (const MwObjFn *)mw_as_obj(vm, cl->fn);
    }
  }
  return NULL;
}

/* Mark ref slots in a struct/instance field array according to class ref_bitmap */
static void gc_mark_bitmap_slots(MwVM *vm, const MwObjClass *klass, const MwReg *slots,
                                 uint32_t nfields) {
  uint32_t m = klass->ref_bitmap;
  while (m != 0u) {
    uint32_t bit = mw_ctz32(m);
    m &= m - 1u;
    if (bit < nfields) {
      gc_mark_val(vm, slots[bit].val);
    }
  }
  if (nfields > 32u && mw_is_obj(klass->ref_bitmap_ext)) {
    const MwObjRawBytes *ext = (const MwObjRawBytes *)mw_as_obj(vm, klass->ref_bitmap_ext);
    uint32_t ext_words = mw_hdr_aux24(ext->hdr) >> 2u;
    const uint8_t *raw = mw_raw_data_const(ext);
    for (uint32_t wi = 0u; wi < ext_words; wi++) {
      uint32_t w = mw_read_u32_le(raw + wi * 4u);
      while (w != 0u) {
        uint32_t bit = mw_ctz32(w);
        w &= w - 1u;
        uint32_t idx = 32u + wi * 32u + bit;
        if (idx < nfields) {
          gc_mark_val(vm, slots[idx].val);
        }
      }
    }
  }
}

static void gc_fixup_bitmap_slots(const MwVM *vm, const MwObjClass *klass, MwReg *slots,
                                  uint32_t nfields) {
  const MwHeap *h = &vm->heap;
  uint32_t m = klass->ref_bitmap;
  while (m != 0u) {
    uint32_t bit = mw_ctz32(m);
    m &= m - 1u;
    if (bit < nfields) {
      mw_gc_fix_val(h, &slots[bit].val);
    }
  }
  if (nfields > 32u && mw_is_obj(klass->ref_bitmap_ext)) {
    const MwObjRawBytes *ext = (const MwObjRawBytes *)mw_as_obj(vm, klass->ref_bitmap_ext);
    uint32_t ext_words = mw_hdr_aux24(ext->hdr) >> 2u;
    const uint8_t *raw = mw_raw_data_const(ext);
    for (uint32_t wi = 0u; wi < ext_words; wi++) {
      uint32_t w = mw_read_u32_le(raw + wi * 4u);
      while (w != 0u) {
        uint32_t bit = mw_ctz32(w);
        w &= w - 1u;
        uint32_t idx = 32u + wi * 32u + bit;
        if (idx < nfields) {
          mw_gc_fix_val(h, &slots[idx].val);
        }
      }
    }
  }
}

/* Inverted-Partition [Raw | Ref] ExecState marker */
static void gc_mark_exec_state(MwVM *vm, const MwExecState *exec) {
  gc_mark_val(vm, exec->open_upvalues);
  gc_mark_val(vm, exec->error);

  /* Mark backing frame & reg buffers themselves (opaque — traced precisely below) */
  gc_mark_opaque_val(vm, exec->frames);
  gc_mark_opaque_val(vm, exec->regs);

  if (!mw_is_obj(exec->regs)) {
    return;
  }

  /* regs is stored inside MW_OBJ_RAW_BYTES (4B-aligned in 32b, 8B-aligned in 64b) */
  const MwObj *regs_obj = mw_as_obj(vm, exec->regs);
  const MwReg *regs = (mw_hdr_type(regs_obj->hdr) == MW_OBJ_ARRAY)
                          ? (const MwReg *)((const MwObjArray *)regs_obj + 1)
                          : (const MwReg *)((const MwObjRawBytes *)regs_obj + 1);

  if (exec->frame_count == 0u || !mw_is_obj(exec->frames)) {
    /* Idle C API slot region [api_slot_base .. reg_top) */
    for (uint32_t r = exec->api_slot_base; r < exec->reg_top; r++) {
      gc_mark_val(vm, regs[r].val);
    }
    return;
  }

  const MwObjArray *farr = (const MwObjArray *)mw_as_obj(vm, exec->frames);
  const MwCallFrame *frames = (const MwCallFrame *)(farr + 1);
  uint32_t fc = exec->frame_count;

  for (uint32_t i = 0u; i < fc; i++) {
    gc_mark_val(vm, frames[i].callee);
  }

  for (uint32_t i = 0u; i < fc; i++) {
    const MwObjFn *fn = gc_frame_fn(vm, frames[i].callee);
    uint32_t f_base = frames[i].reg_base;
    uint32_t num_raw = (fn != NULL) ? (uint32_t)fn->num_raw_regs : 0u;
    uint32_t max_r = (fn != NULL) ? (uint32_t)fn->max_regs : 0u;
    uint32_t start = f_base + num_raw;
    uint32_t end = (i + 1u < fc) ? (uint32_t)frames[i + 1u].reg_base : (f_base + max_r);
    if (i + 1u == fc && exec->reg_top > end) {
      end = exec->reg_top;
    }
    for (uint32_t r = start; r < end; r++) {
      gc_mark_val(vm, regs[r].val);
    }
  }
}

/* Pass 3a: Fix ONLY the Inverted-Partition Ref registers inside exec->regs while EVERY
 * MwObjClosure, MwObjFn, and CallFrame in the heap still sits at its untouched OLD address! */
static void gc_fixup_exec_regs_only(const MwVM *vm, MwExecState *exec) {
  const MwHeap *h = &vm->heap;
  if (!mw_is_obj(exec->regs)) {
    return;
  }
  MwObj *regs_obj = mw_as_ram_ptr(vm, exec->regs);
  MwReg *regs = (mw_hdr_type(regs_obj->hdr) == MW_OBJ_ARRAY)
                    ? mw_arr_regs((MwObjArray *)regs_obj)
                    : (MwReg *)((MwObjRawBytes *)regs_obj + 1);

  if (exec->frame_count == 0u || !mw_is_obj(exec->frames)) {
    for (uint32_t r = exec->api_slot_base; r < exec->reg_top; r++) {
      mw_gc_fix_val(h, &regs[r].val);
    }
    return;
  }

  const MwObjArray *farr = (const MwObjArray *)mw_as_ram_ptr(vm, exec->frames);
  const MwCallFrame *frames = (const MwCallFrame *)(farr + 1);
  uint32_t fc = exec->frame_count;

  for (uint32_t i = 0u; i < fc; i++) {
    const MwObjFn *fn = gc_frame_fn(vm, frames[i].callee);
    uint32_t f_base = frames[i].reg_base;
    uint32_t num_raw = (fn != NULL) ? (uint32_t)fn->num_raw_regs : 0u;
    uint32_t max_r = (fn != NULL) ? (uint32_t)fn->max_regs : 0u;
    uint32_t start = f_base + num_raw;
    uint32_t end = (i + 1u < fc) ? (uint32_t)frames[i + 1u].reg_base : (f_base + max_r);
    if (i + 1u == fc && exec->reg_top > end) {
      end = exec->reg_top;
    }
    for (uint32_t r = start; r < end; r++) {
      mw_gc_fix_val(h, &regs[r].val);
    }
  }
}

/* Pass 3b: Fix frame callees & ExecState header fields (never dereferences cl->fn!) */
static void gc_fixup_exec_state(const MwVM *vm, MwExecState *exec) {
  const MwHeap *h = &vm->heap;

  if (exec->frame_count > 0u && mw_is_obj(exec->frames)) {
    MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, exec->frames);
    MwCallFrame *frames = mw_arr_frames(farr);
    uint32_t fc = exec->frame_count;
    for (uint32_t i = 0u; i < fc; i++) {
      mw_gc_fix_val(h, &frames[i].callee);
    }
  }

  mw_gc_fix_val(h, &exec->regs);
  mw_gc_fix_val(h, &exec->frames);
  mw_gc_fix_val(h, &exec->open_upvalues);
  mw_gc_fix_val(h, &exec->error);
}

static void gc_blacken_obj(MwVM *vm, MwObj *obj) {
  MwObjHeader hdr = obj->hdr;
  MwObjType type = mw_hdr_type(hdr);
  uint32_t fl = mw_hdr_flags(hdr);

  switch (type) {
    case MW_OBJ_NUM:
    case MW_OBJ_STRING:
      break;

    case MW_OBJ_RANGE: {
      MwObjRange *r = (MwObjRange *)obj;
      gc_mark_val(vm, r->from);
      gc_mark_val(vm, r->to);
      break;
    }

    case MW_OBJ_CLASS: {
      MwObjClass *c = (MwObjClass *)obj;
      gc_mark_val(vm, c->metaclass);
      gc_mark_val(vm, c->superclass);
      gc_mark_val(vm, c->name);
      gc_mark_val(vm, c->methods);
      gc_mark_val(vm, c->attributes);
      gc_mark_val(vm, c->ref_bitmap_ext);
      break;
    }

    case MW_OBJ_INSTANCE: {
      MwObjInstance *inst = (MwObjInstance *)obj;
      uint16_t cid = mw_inst_class_id(inst);
      uint32_t nf = mw_inst_num_fields(inst);
      MwReg *fields = mw_inst_fields(inst);
      gc_mark_class_id(vm, cid);

      if (fl == MW_INST_FLAG_ALL_REFS) {
        for (uint32_t i = 0u; i < nf; i++) {
          gc_mark_val(vm, fields[i].val);
        }
      } else if (fl == MW_INST_FLAG_MIXED_REFS || fl == MW_INST_FLAG_STRUCT_REF) {
        const MwObjClass *klass = gc_lookup_class(vm, cid);
        if (klass != NULL) {
          gc_mark_bitmap_slots(vm, klass, fields, nf);
        }
      }
      break;
    }

    case MW_OBJ_LIST: {
      MwObjList *list = (MwObjList *)obj;
      gc_mark_val(vm, list->data);
      if (fl == MW_LIST_FLAG_TYPED_STRUCT_POD || fl == MW_LIST_FLAG_TYPED_STRUCT_REF) {
        uint16_t cid = (uint16_t)((mw_hdr_aux24(hdr) >> 8u) & 0xFFFFu);
        gc_mark_class_id(vm, cid);
      }
      break;
    }

    case MW_OBJ_MAP: {
      MwObjMap *map = (MwObjMap *)obj;
      gc_mark_val(vm, map->entries);
      break;
    }

    case MW_OBJ_FN: {
      MwObjFn *fn = (MwObjFn *)obj;
      gc_mark_val(vm, fn->module);
      gc_mark_val(vm, fn->code);
      gc_mark_val(vm, fn->constants);
      gc_mark_val(vm, fn->debug_name);
      gc_mark_val(vm, fn->debug_lines);
      break;
    }

    case MW_OBJ_CLOSURE: {
      MwObjClosure *cl = (MwObjClosure *)obj;
      gc_mark_val(vm, cl->fn);
      uint8_t nup = mw_closure_num_upvalues(cl);
      MwValue *ups = mw_closure_upvalues(cl);
      for (uint32_t i = 0u; i < nup; i++) {
        gc_mark_val(vm, ups[i]);
      }
      break;
    }

    case MW_OBJ_UPVALUE: {
      MwObjUpvalue *uv = (MwObjUpvalue *)obj;
      bool is_closed = (fl & MW_UV_FLAG_CLOSED) != 0u;
      bool is_raw = (fl & MW_UV_FLAG_RAW) != 0u;
      if (is_raw) {
        if (!is_closed) {
          gc_mark_val(vm, uv->val_or_fiber);
          gc_mark_val(vm, uv->next);
        }
      } else {
        gc_mark_val(vm, uv->val_or_fiber);
        if (!is_closed) {
          gc_mark_val(vm, uv->next);
        }
      }
      break;
    }

    case MW_OBJ_FIBER: {
      MwObjFiber *fib = (MwObjFiber *)obj;
      gc_mark_val(vm, fib->caller);
      gc_mark_exec_state(vm, &fib->exec);
      break;
    }

    case MW_OBJ_MODULE: {
      MwObjModule *mod = (MwObjModule *)obj;
      gc_mark_val(vm, mod->name);
      gc_mark_val(vm, mod->variables);
      gc_mark_val(vm, mod->var_names);
      break;
    }

    case MW_OBJ_FOREIGN: {
      /* Fixes upstream Wren's bug: always keep the foreign object's class alive! */
      MwObjForeign *f = (MwObjForeign *)obj;
      gc_mark_class_id(vm, mw_foreign_class_id(f));
      break;
    }

    case MW_OBJ_BYTEBUF: {
      MwObjByteBuf *bb = (MwObjByteBuf *)obj;
      if (fl == MW_BB_MODE_OWNED) {
        gc_mark_val(vm, bb->backing);
      }
      break;
    }

    case MW_OBJ_ARRAY: {
      MwObjArray *arr = (MwObjArray *)obj;
      uint32_t cap = mw_arr_cap(arr);
      if (fl == MW_ARR_KIND_VAL) {
        MwValue *vals = mw_arr_vals(arr);
        for (uint32_t i = 0u; i < cap; i++) {
          gc_mark_val(vm, vals[i]);
        }
      } else if (fl == MW_ARR_KIND_MAP_ENTRY) {
        MwMapEntry *entries = mw_arr_map_entries(arr);
        for (uint32_t i = 0u; i < cap; i++) {
          if (!mw_is_undefined(entries[i].key)) {
            gc_mark_val(vm, entries[i].key);
            gc_mark_val(vm, entries[i].value);
          }
        }
      } else if (fl == MW_ARR_KIND_METHOD_ENTRY) {
        MwMethodEntry *ms = mw_arr_methods(arr);
        for (uint32_t i = 0u; i < cap; i++) {
          if ((ms[i].type == MW_METHOD_BLOCK_RAM || ms[i].type == MW_METHOD_CTOR_RAM) &&
              ms[i].payload >= MW_HEAP_MIN_OFF) {
            gc_mark_off(vm, ms[i].payload);
          }
        }
      }
      break;
    }

    case MW_OBJ_RAW_BYTES: {
      if (fl == MW_RAW_FLAG_STRUCT_ARRAY) {
        MwObjStructArray *sa = (MwObjStructArray *)obj;
        gc_mark_class_id(vm, sa->class_id);
        const MwObjClass *klass = gc_lookup_class(vm, sa->class_id);
        if (klass != NULL && sa->len > 0u) {
          MwReg *slots = mw_struct_arr_slots(sa);
          uint32_t stride = sa->elem_slots;
          for (uint32_t e = 0u; e < sa->len; e++) {
            gc_mark_bitmap_slots(vm, klass, slots + e * stride, stride);
          }
        }
      }
      break;
    }

    default:
      MW_UNREACHABLE();
  }
}

static void gc_drain_gray_stack(MwVM *vm) {
  MwHeap *h = &vm->heap;
  for (;;) {
    while (h->gray_top > 0u) {
      uint32_t off = h->gray_stack[--h->gray_top];
      MwObj *obj = (MwObj *)(h->base + off);
      obj->hdr.word &= ~MW_HDR_GRAY_BIT;
      gc_blacken_obj(vm, obj);
    }
    if (!h->mark_overflow) {
      break;
    }
    h->mark_overflow = false;
    h->gc_overflow_scans++;
    uint32_t off = h->start;
    while (off < h->top) {
      MwObj *obj = (MwObj *)(h->base + off);
      uint32_t sz = mw_obj_size(obj);
      if (mw_hdr_is_gray(obj->hdr)) {
        obj->hdr.word &= ~MW_HDR_GRAY_BIT;
        gc_blacken_obj(vm, obj);
        while (h->gray_top > 0u) {
          uint32_t goff = h->gray_stack[--h->gray_top];
          MwObj *gobj = (MwObj *)(h->base + goff);
          gobj->hdr.word &= ~MW_HDR_GRAY_BIT;
          gc_blacken_obj(vm, gobj);
        }
      }
      off += sz;
    }
  }
}

static void gc_pass1_mark(MwVM *vm) {
  MwHeap *h = &vm->heap;
  h->gray_top = 0u;
  h->mark_overflow = false;

  /* Mark VM roots */
#if MW_OPT_FIBERS
  gc_mark_val(vm, vm->fiber);
#else
  gc_mark_exec_state(vm, &vm->exec);
#endif
  gc_mark_val(vm, vm->modules);
  gc_mark_val(vm, vm->active_module);
  gc_mark_val(vm, vm->core_module);
  gc_mark_val(vm, vm->method_names);
  gc_mark_val(vm, vm->foreign_methods);
  gc_mark_val(vm, vm->foreign_allocs);
  gc_mark_val(vm, vm->foreign_finalizers);
  gc_mark_val(vm, vm->rom_modules);
  gc_mark_val(vm, vm->rom_sym_remap);

  /* Mark class_table backing array itself (opaque — live classes are marked by instances/modules,
   * or marked here to keep registered classes alive). Keep all registered classes rooted: */
  gc_mark_val(vm, vm->class_table);

  /* Temporary roots */
  for (uint32_t i = 0u; i < vm->temp_root_top; i++) {
    gc_mark_val(vm, vm->temp_roots[i]);
  }

  /* Non-moving foreign handles */
  for (uint32_t i = 0u; i < vm->max_handles; i++) {
    if (!mw_is_undefined(vm->handles[i].value)) {
      gc_mark_val(vm, vm->handles[i].value);
    }
  }

  gc_drain_gray_stack(vm);
}

/* ---------------------------------------------------------------------------
 * Pass 2: Dense-Prefix Skip + UAF-Free Finalization + Bitmap/Block Indexing
 * --------------------------------------------------------------------------- */
static inline void gc_set_block_off(MwHeap *h, uint32_t blk, uint32_t live_words) {
  if (h->wide_blocks) {
    h->block_off32[blk] = live_words;
  } else {
    MW_ASSERT(live_words <= UINT16_MAX);
    h->block_off16[blk] = (uint16_t)live_words;
  }
}

/* Set `num_words` consecutive bits in live_bitmap starting at `word_idx`, updating block_off
 * whenever a new 128-byte block boundary is crossed. */
static void gc_mark_bitmap_range(MwHeap *h, uint32_t start_word, uint32_t num_words,
                                 uint32_t *live_words_io, uint32_t *cur_blk_io) {
  uint32_t w = start_word;
  uint32_t end_w = start_word + num_words;

  while (w < end_w) {
    uint32_t blk = w >> 5u;
    while (*cur_blk_io < blk) {
      (*cur_blk_io)++;
      h->live_bitmap[*cur_blk_io] = 0u;
      gc_set_block_off(h, *cur_blk_io, *live_words_io);
    }
    uint32_t bit = w & 31u;
    uint32_t avail = 32u - bit;
    uint32_t take = (end_w - w < avail) ? (end_w - w) : avail;
    uint32_t bits = (take == 32u) ? 0xFFFFFFFFu : (((1u << take) - 1u) << bit);
    h->live_bitmap[blk] |= bits;
    *live_words_io += take;
    w += take;
  }
}

/* Returns true if garbage exists (or forced relocation active) and Pass 3/4 must run. */
static bool gc_pass2_index(MwVM *vm, uint32_t new_base, uint32_t *out_new_top) {
  MwHeap *h = &vm->heap;
  uint32_t off = h->start;

#if !MW_STRESS_GC
  MW_UNUSED(new_base);
  /* Dense-Prefix Skipping ("Free Generational Compaction"):
   * Walk contiguous live prefix at bottom of heap, clearing marks in place! */
  while (off < h->top) {
    MwObj *obj = (MwObj *)(h->base + off);
    if (!mw_hdr_is_marked(obj->hdr)) {
      break;
    }
    obj->hdr.word &= ~(MW_HDR_MARK_BIT | MW_HDR_GRAY_BIT);
    off += mw_obj_size(obj);
  }
  h->first_dead_off = off;

  if (off == h->top) {
    /* Zero garbage! Skip Pass 3 and Pass 4 completely! */
    h->gc_prefix_skips++;
    *out_new_top = h->top;
    return false;
  }

  /* Initialize boundary block b0 containing first_dead_off */
  uint32_t b0 = off >> 7u;
  uint32_t block_start = b0 << 7u;
  uint32_t prefix_words = (off - block_start) >> 2u;
  gc_set_block_off(h, b0, block_start >> 2u);
  h->live_bitmap[b0] = (prefix_words == 0u) ? 0u : ((1u << prefix_words) - 1u);
  uint32_t live_words = off >> 2u;
  uint32_t cur_blk = b0;
#else
  /* MW_STRESS_GC: disable dense-prefix skip so 100% of live objects relocate to new_base */
  h->first_dead_off = h->start;
  uint32_t b0 = off >> 7u;
  gc_set_block_off(h, b0, new_base >> 2u);
  h->live_bitmap[b0] = 0u;
  uint32_t live_words = new_base >> 2u;
  uint32_t cur_blk = b0;
#endif

  /* Walk [first_dead_off .. top): finalize unmarked foreigns & index marked objects */
  while (off < h->top) {
    MwObj *obj = (MwObj *)(h->base + off);
    uint32_t sz = mw_obj_size(obj);
    if (mw_hdr_is_marked(obj->hdr)) {
      gc_mark_bitmap_range(h, off >> 2u, sz >> 2u, &live_words, &cur_blk);
    } else if (mw_hdr_type(obj->hdr) == MW_OBJ_FOREIGN) {
      /* 100% UAF-free: no dead memory has been overwritten yet! */
      MwObjForeign *f = (MwObjForeign *)obj;
      MwForeignFinalizerFn fin = NULL;
      if (mw_is_ram_obj(vm->foreign_finalizers)) {
        const MwObjRawBytes *frb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_finalizers);
        uint32_t fcap = mw_hdr_aux24(frb->hdr) / (uint32_t)sizeof(MwForeignFinalizerFn);
        uint16_t fcid = mw_foreign_class_id(f);
        if (fcid < fcap) {
          memcpy(&fin, mw_raw_data_const(frb) + (size_t)fcid * sizeof(MwForeignFinalizerFn),
                 sizeof(MwForeignFinalizerFn));
        }
      }
      if (fin != NULL) {
        h->gc_inhibit = true;
        fin(mw_foreign_data(f), (size_t)f->size, vm->config.user_data);
        h->gc_inhibit = false;
      } else if (vm->test_finalize_fn != NULL) {
        h->gc_inhibit = true;
        vm->test_finalize_fn(mw_foreign_data(f), (size_t)f->size, vm->config.user_data);
        h->gc_inhibit = false;
      }
    }
    off += sz;
  }

  *out_new_top = live_words << 2u;
  return true;
}

/* ---------------------------------------------------------------------------
 * Pass 3: Pointer Fixup + Pass 3 Epilogue Invariant
 * --------------------------------------------------------------------------- */
static void gc_fixup_obj(const MwVM *vm, MwObj *obj) {
  const MwHeap *h = &vm->heap;
  MwObjHeader hdr = obj->hdr;
  MwObjType type = mw_hdr_type(hdr);
  uint32_t fl = mw_hdr_flags(hdr);

  switch (type) {
    case MW_OBJ_NUM:
    case MW_OBJ_STRING:
    case MW_OBJ_FOREIGN:
      break;

    case MW_OBJ_RANGE: {
      MwObjRange *r = (MwObjRange *)obj;
      mw_gc_fix_val(h, &r->from);
      mw_gc_fix_val(h, &r->to);
      break;
    }

    case MW_OBJ_CLASS: {
      /* Pass 3 Epilogue Invariant: do NOT fix ref_bitmap_ext yet so later instances
       * with >32 fields can still read it at its valid old address! */
      MwObjClass *c = (MwObjClass *)obj;
      mw_gc_fix_val(h, &c->metaclass);
      mw_gc_fix_val(h, &c->superclass);
      mw_gc_fix_val(h, &c->name);
      mw_gc_fix_val(h, &c->methods);
      mw_gc_fix_val(h, &c->attributes);
      break;
    }

    case MW_OBJ_INSTANCE: {
      MwObjInstance *inst = (MwObjInstance *)obj;
      uint32_t nf = mw_inst_num_fields(inst);
      MwReg *fields = mw_inst_fields(inst);
      if (fl == MW_INST_FLAG_ALL_REFS) {
        for (uint32_t i = 0u; i < nf; i++) {
          mw_gc_fix_val(h, &fields[i].val);
        }
      } else if (fl == MW_INST_FLAG_MIXED_REFS || fl == MW_INST_FLAG_STRUCT_REF) {
        const MwObjClass *klass = gc_lookup_class(vm, mw_inst_class_id(inst));
        if (klass != NULL) {
          gc_fixup_bitmap_slots(vm, klass, fields, nf);
        }
      }
      break;
    }

    case MW_OBJ_LIST: {
      MwObjList *list = (MwObjList *)obj;
      mw_gc_fix_val(h, &list->data);
      break;
    }

    case MW_OBJ_MAP: {
      MwObjMap *map = (MwObjMap *)obj;
      mw_gc_fix_val(h, &map->entries);
      break;
    }

    case MW_OBJ_FN: {
      MwObjFn *fn = (MwObjFn *)obj;
      mw_gc_fix_val(h, &fn->module);
      mw_gc_fix_val(h, &fn->code);
      mw_gc_fix_val(h, &fn->constants);
      mw_gc_fix_val(h, &fn->debug_name);
      mw_gc_fix_val(h, &fn->debug_lines);
      break;
    }

    case MW_OBJ_CLOSURE: {
      MwObjClosure *cl = (MwObjClosure *)obj;
      mw_gc_fix_val(h, &cl->fn);
      uint8_t nup = mw_closure_num_upvalues(cl);
      MwValue *ups = mw_closure_upvalues(cl);
      for (uint32_t i = 0u; i < nup; i++) {
        mw_gc_fix_val(h, &ups[i]);
      }
      break;
    }

    case MW_OBJ_UPVALUE: {
      MwObjUpvalue *uv = (MwObjUpvalue *)obj;
      bool is_closed = (fl & MW_UV_FLAG_CLOSED) != 0u;
      bool is_raw = (fl & MW_UV_FLAG_RAW) != 0u;
      if (is_raw) {
        if (!is_closed) {
          mw_gc_fix_val(h, &uv->val_or_fiber);
          mw_gc_fix_val(h, &uv->next);
        }
      } else {
        mw_gc_fix_val(h, &uv->val_or_fiber);
        if (!is_closed) {
          mw_gc_fix_val(h, &uv->next);
        }
      }
      break;
    }

    case MW_OBJ_FIBER: {
      MwObjFiber *fib = (MwObjFiber *)obj;
      mw_gc_fix_val(h, &fib->caller);
      gc_fixup_exec_state(vm, &fib->exec);
      break;
    }

    case MW_OBJ_MODULE: {
      MwObjModule *mod = (MwObjModule *)obj;
      mw_gc_fix_val(h, &mod->name);
      mw_gc_fix_val(h, &mod->variables);
      mw_gc_fix_val(h, &mod->var_names);
      break;
    }

    case MW_OBJ_BYTEBUF: {
      MwObjByteBuf *bb = (MwObjByteBuf *)obj;
      if (fl == MW_BB_MODE_OWNED) {
        mw_gc_fix_val(h, &bb->backing);
      }
      break;
    }

    case MW_OBJ_ARRAY: {
      MwObjArray *arr = (MwObjArray *)obj;
      uint32_t cap = mw_arr_cap(arr);
      if (fl == MW_ARR_KIND_VAL) {
        /* Skip vm->class_table here — deferred to Pass 3 Epilogue! */
        if (mw_is_ram_obj(vm->class_table) &&
            (const MwObj *)arr == mw_as_ram_ptr(vm, vm->class_table)) {
          break;
        }
        MwValue *vals = mw_arr_vals(arr);
        for (uint32_t i = 0u; i < cap; i++) {
          mw_gc_fix_val(h, &vals[i]);
        }
      } else if (fl == MW_ARR_KIND_MAP_ENTRY) {
        MwMapEntry *entries = mw_arr_map_entries(arr);
        for (uint32_t i = 0u; i < cap; i++) {
          if (!mw_is_undefined(entries[i].key)) {
            mw_gc_fix_val(h, &entries[i].key);
            mw_gc_fix_val(h, &entries[i].value);
          }
        }
      } else if (fl == MW_ARR_KIND_METHOD_ENTRY) {
        MwMethodEntry *ms = mw_arr_methods(arr);
        for (uint32_t i = 0u; i < cap; i++) {
          if ((ms[i].type == MW_METHOD_BLOCK_RAM || ms[i].type == MW_METHOD_CTOR_RAM) &&
              ms[i].payload >= h->first_dead_off) {
            ms[i].payload = mw_gc_forward(h, ms[i].payload);
          }
        }
      }
      break;
    }

    case MW_OBJ_RAW_BYTES: {
      if (fl == MW_RAW_FLAG_STRUCT_ARRAY) {
        MwObjStructArray *sa = (MwObjStructArray *)obj;
        const MwObjClass *klass = gc_lookup_class(vm, sa->class_id);
        if (klass != NULL && sa->len > 0u) {
          MwReg *slots = mw_struct_arr_slots(sa);
          uint32_t stride = sa->elem_slots;
          for (uint32_t e = 0u; e < sa->len; e++) {
            gc_fixup_bitmap_slots(vm, klass, slots + e * stride, stride);
          }
        }
      }
      break;
    }

    default:
      MW_UNREACHABLE();
  }
}

static void gc_pass3_fixup(MwVM *vm) {
  const MwHeap *h = &vm->heap;

  /* 0. Pass 3a (Pre-fixup ExecState regs while all Closures/Fns are still at old addresses) */
#if !MW_OPT_FIBERS
  gc_fixup_exec_regs_only(vm, &vm->exec);
#else
  {
    uint32_t poff = h->start;
    while (poff < h->top) {
      MwObj *obj = (MwObj *)(h->base + poff);
      uint32_t sz = mw_obj_size(obj);
      if (mw_hdr_type(obj->hdr) == MW_OBJ_FIBER &&
          (poff < h->first_dead_off || mw_hdr_is_marked(obj->hdr))) {
        gc_fixup_exec_regs_only(vm, &((MwObjFiber *)obj)->exec);
      }
      poff += sz;
    }
  }
#endif

  /* 1. Scan dense prefix [start .. first_dead_off): all objects live (marks already cleared) */
  uint32_t off = h->start;
  while (off < h->first_dead_off) {
    MwObj *obj = (MwObj *)(h->base + off);
    uint32_t sz = mw_obj_size(obj);
    gc_fixup_obj(vm, obj);
    off += sz;
  }

  /* 2. Scan [first_dead_off .. top): marked objects only */
  while (off < h->top) {
    MwObj *obj = (MwObj *)(h->base + off);
    uint32_t sz = mw_obj_size(obj);
    if (mw_hdr_is_marked(obj->hdr)) {
      gc_fixup_obj(vm, obj);
    }
    off += sz;
  }

  /* 3. Fix VM roots (except vm->class_table, fixed in Epilogue below) */
#if MW_OPT_FIBERS
  mw_gc_fix_val(h, &vm->fiber);
#else
  gc_fixup_exec_state(vm, &vm->exec);
#endif
  mw_gc_fix_val(h, &vm->modules);
  mw_gc_fix_val(h, &vm->active_module);
  mw_gc_fix_val(h, &vm->core_module);
  mw_gc_fix_val(h, &vm->method_names);
  mw_gc_fix_val(h, &vm->foreign_methods);
  mw_gc_fix_val(h, &vm->foreign_allocs);
  mw_gc_fix_val(h, &vm->foreign_finalizers);
  mw_gc_fix_val(h, &vm->rom_modules);
  mw_gc_fix_val(h, &vm->rom_sym_remap);

  for (uint32_t i = 0u; i < vm->temp_root_top; i++) {
    mw_gc_fix_val(h, &vm->temp_roots[i]);
  }
  for (uint32_t i = 0u; i < vm->max_handles; i++) {
    if (!mw_is_undefined(vm->handles[i].value)) {
      mw_gc_fix_val(h, &vm->handles[i].value);
    }
  }

  /* 4. Pass 3 Epilogue: fix every live MwObjClass->ref_bitmap_ext and vm->class_table[] */
  if (mw_is_ram_obj(vm->class_table)) {
    MwObjArray *ct = (MwObjArray *)mw_as_ram_ptr(vm, vm->class_table);
    uint32_t cap = mw_arr_cap(ct);
    MwValue *vals = mw_arr_vals(ct);
    for (uint32_t i = 0u; i < cap; i++) {
      if (mw_is_ram_obj(vals[i])) {
        uint32_t coff = mw_as_ram_off(vals[i]);
        MwObjClass *klass = (MwObjClass *)(h->base + coff);
        bool is_live = (coff < h->first_dead_off) || mw_hdr_is_marked(klass->hdr);
        if (is_live) {
          mw_gc_fix_val(h, &klass->ref_bitmap_ext);
          mw_gc_fix_val(h, &vals[i]);
        } else {
          vals[i] = MW_VAL_NULL;
        }
      }
    }
    mw_gc_fix_val(h, &vm->class_table);
  }
}

/* ---------------------------------------------------------------------------
 * Pass 4: Linear Slide & MLC Flush
 * --------------------------------------------------------------------------- */
static void gc_pass4_slide(MwVM *vm, uint32_t new_base, uint32_t expected_new_top) {
  MwHeap *h = &vm->heap;
  uint32_t old_used = h->top - h->start;
  uint32_t src_shift = 0u;
  uint32_t dest = h->first_dead_off;

#if MW_STRESS_GC
  dest = new_base;
  if (new_base > h->start) {
    /* Overlap-safe upward shift: move [8..top) -> [16..top+8) first so new_off <= src_shifted */
    uint32_t delta = new_base - h->start;
    MW_ASSERT(h->top + delta <= h->limit);
    memmove(h->base + new_base, h->base + h->start, h->top - h->start);
    src_shift = delta;
  }
#else
  MW_UNUSED(new_base);
#endif

  uint32_t off = h->first_dead_off;
  while (off < h->top) {
    MwObj *src_obj = (MwObj *)(h->base + off + src_shift);
    uint32_t sz = mw_obj_size(src_obj);
    if (mw_hdr_is_marked(src_obj->hdr)) {
      src_obj->hdr.word &= ~(MW_HDR_MARK_BIT | MW_HDR_GRAY_BIT);
      if (dest != off + src_shift) {
        memmove(h->base + dest, h->base + off + src_shift, sz);
      }
      dest += sz;
    }
    off += sz;
  }

  MW_ASSERT(dest == expected_new_top);
  MW_UNUSED(expected_new_top);

#if MW_STRESS_GC
  h->start = new_base;
  /* Poison dead padding [MW_HEAP_MIN_OFF..new_base) and freed tail [dest..limit) with 0xDE */
  if (new_base > MW_HEAP_MIN_OFF) {
    memset(h->base + MW_HEAP_MIN_OFF, 0xDE, new_base - MW_HEAP_MIN_OFF);
  }
  if (dest < h->limit) {
    memset(h->base + dest, 0xDE, h->limit - dest);
  }
#endif

  h->top = dest;
  uint32_t new_used = h->top - h->start;
  if (old_used > new_used) {
    h->gc_bytes_reclaimed += (old_used - new_used);
  }

  /* Flush global direct-mapped Method Lookup Cache (zero stale RAM offsets) */
  if (vm->mlc != NULL) {
    memset(vm->mlc, 0, (size_t)MW_MLC_SIZE * sizeof(MwMlcEntry));
  }
}

void mw_gc_collect(MwVM *vm) {
  MwHeap *h = &vm->heap;
  if (h->gc_inhibit) {
    return;
  }
  h->gc_inhibit = true;

  uint32_t new_base = h->start;
#if MW_STRESS_GC
  new_base = (h->start == MW_HEAP_MIN_OFF) ? (MW_HEAP_MIN_OFF + 8u) : MW_HEAP_MIN_OFF;
#endif

  gc_pass1_mark(vm);

  uint32_t new_top = h->top;
  if (gc_pass2_index(vm, new_base, &new_top)) {
    gc_pass3_fixup(vm);
    gc_pass4_slide(vm, new_base, new_top);
  }

  h->gc_count++;
  h->gc_epoch++;
  h->gc_inhibit = false;
}

/* ---------------------------------------------------------------------------
 * Debug / Test Heap Integrity Verifier
 * --------------------------------------------------------------------------- */
static bool verify_val_in_bounds(const MwVM *vm, MwValue v) {
  if (!mw_is_ram_obj(v)) {
    return true;
  }
  uint32_t off = mw_as_ram_off(v);
  if (off < vm->heap.start || off >= vm->heap.top) {
    return false;
  }
  if ((off & (MW_HEAP_ALIGN - 1u)) != 0u) {
    return false;
  }
  return true;
}

bool mw_heap_verify(const MwVM *vm) {
  const MwHeap *h = &vm->heap;
  if (h->top < h->start || h->top > h->limit) {
    return false;
  }

  /* 1. Walk every object linearly: verify self-sizing lands exactly on h->top and marks are 0 */
  uint32_t off = h->start;
  while (off < h->top) {
    const MwObj *obj = (const MwObj *)(h->base + off);
    if (mw_hdr_is_marked(obj->hdr) || mw_hdr_is_gray(obj->hdr)) {
      return false;
    }
    uint32_t sz = mw_obj_size(obj);
    if (sz < MW_HEAP_ALIGN || sz > h->top - off) {
      return false;
    }
    off += sz;
  }
  if (off != h->top) {
    return false;
  }

  /* 2. Check all roots point within valid heap bounds */
  if (!verify_val_in_bounds(vm, vm->fiber) || !verify_val_in_bounds(vm, vm->modules) ||
      !verify_val_in_bounds(vm, vm->active_module) || !verify_val_in_bounds(vm, vm->core_module) ||
      !verify_val_in_bounds(vm, vm->method_names) || !verify_val_in_bounds(vm, vm->class_table) ||
      !verify_val_in_bounds(vm, vm->foreign_methods) ||
      !verify_val_in_bounds(vm, vm->foreign_allocs) ||
      !verify_val_in_bounds(vm, vm->foreign_finalizers)) {
    return false;
  }
  if (!verify_val_in_bounds(vm, vm->rom_modules) || !verify_val_in_bounds(vm, vm->rom_sym_remap)) {
    return false;
  }
  for (uint32_t i = 0u; i < vm->temp_root_top; i++) {
    if (!verify_val_in_bounds(vm, vm->temp_roots[i])) {
      return false;
    }
  }
  for (uint32_t i = 0u; i < vm->max_handles; i++) {
    if (!mw_is_undefined(vm->handles[i].value) && !verify_val_in_bounds(vm, vm->handles[i].value)) {
      return false;
    }
  }
  return true;
}
