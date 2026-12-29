#include "core/mw_core.h"

/* ===========================================================================
 * Public C99 Embedding API Implementation (include/mwren.h)
 * =========================================================================== */

size_t mw_vm_min_arena_size(uint16_t max_handles, size_t min_heap_bytes) {
  uint32_t mh = (max_handles == 0u) ? 32u : (uint32_t)max_handles;
  return mw_arena_min_size(mh, (uint32_t)min_heap_bytes);
}

MwVM *mw_vm_init_static(void *arena, size_t arena_size, const MwConfig *config) {
  uint32_t max_handles = (config != NULL && config->max_handles > 0u) ? config->max_handles : 32u;
  MwVM *vm = mw_arena_init_vm(arena, arena_size, config, max_handles);
  if (vm == NULL) {
    return NULL;
  }
  if (!mw_core_init(vm)) {
    mw_arena_destroy_vm(vm);
    return NULL;
  }
  return vm;
}

MwVM *mw_vm_new(const MwConfig *config) {
  if (config == NULL || config->realloc_fn == NULL) {
    return NULL;
  }
  size_t sz = (config->initial_heap_size >= 4096u) ? config->initial_heap_size : (16u * 1024u);
  void *mem = config->realloc_fn(NULL, sz, config->user_data);
  if (mem == NULL) {
    return NULL;
  }
  MwVM *vm = mw_vm_init_static(mem, sz, config);
  if (vm == NULL) {
    config->realloc_fn(mem, 0u, config->user_data);
    return NULL;
  }
  vm->owned_arena = mem;
  vm->owned_arena_sz = sz;
  return vm;
}

void mw_vm_free(MwVM *vm) {
  mw_arena_destroy_vm(vm);
}

void mw_collect_garbage(MwVM *vm) {
  if (vm != NULL) {
    mw_gc_collect(vm);
  }
}

void mw_vm_get_stats(const MwVM *vm, MwVmStats *out_stats) {
  if (vm == NULL || out_stats == NULL) {
    return;
  }
  MwHeapStats hs;
  mw_heap_get_stats(vm, &hs);
  out_stats->arena_bytes = hs.arena_bytes;
  out_stats->heap_capacity = hs.heap_capacity;
  out_stats->heap_used = hs.heap_used;
  out_stats->heap_peak = hs.heap_peak;
  out_stats->gc_count = hs.gc_count;
  out_stats->gc_bytes_reclaimed = hs.gc_bytes_reclaimed;
}

void *mw_get_user_data(const MwVM *vm) {
  return (vm != NULL) ? vm->config.user_data : NULL;
}

void mw_set_user_data(MwVM *vm, void *user_data) {
  if (vm != NULL) {
    vm->config.user_data = user_data;
  }
}

void mw_set_instruction_limit(MwVM *vm, uint32_t max_instructions) {
  if (vm != NULL) {
    mw_vm_set_budget(vm, max_instructions);
  }
}

uint32_t mw_get_instructions_remaining(const MwVM *vm) {
  return (vm != NULL) ? mw_vm_get_budget_remaining(vm) : 0u;
}

/* --- Internal API Slot Backing (reuses active Fiber/ExecState reg array cleanly) --- */
static MwReg *api_slot_ptr(const MwVM *vm, int slot) {
  MW_ASSERT(slot >= 0);
#if MW_OPT_FIBERS
  MW_ASSERT(mw_is_ram_obj(vm->fiber));
  const MwExecState *ex = &((const MwObjFiber *)mw_as_obj(vm, vm->fiber))->exec;
#else
  const MwExecState *ex = &vm->exec;
#endif
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, ex->regs);
  return ((MwReg *)mw_raw_data(rb)) + ex->api_slot_base + (uint32_t)slot;
}

bool mw_ensure_slots(MwVM *vm, int num_slots) {
  if (vm == NULL || num_slots < 0) {
    return false;
  }
  uint32_t need = (uint32_t)num_slots;
#if MW_OPT_FIBERS
  if (!mw_is_ram_obj(vm->fiber)) {
    MwValue fib = MW_VAL_NULL;
    if (!mw_new_fiber(vm, MW_VAL_NULL, (need > 32u) ? need : 32u, 8u, &fib)) {
      return false;
    }
    vm->fiber = fib;
  }
  MwExecState *ex = &((MwObjFiber *)mw_as_ram_ptr(vm, vm->fiber))->exec;
#else
  MwExecState *ex = &vm->exec;
  if (!mw_is_ram_obj(ex->regs)) {
    uint32_t cap = (need > 32u) ? need : 32u;
    uint32_t reg_bytes = cap * (uint32_t)sizeof(MwReg);
    uint32_t roff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + reg_bytes);
    if (roff == 0u) {
      return false;
    }
    MwObjRawBytes *rrb = (MwObjRawBytes *)(vm->heap_base + roff);
    rrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, reg_bytes);
    MwReg *regs = (MwReg *)mw_raw_data(rrb);
    for (uint32_t i = 0u; i < cap; i++) {
      regs[i].val = MW_VAL_NULL;
    }
    ex->regs = mw_ram_val(roff);
  }
#endif
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, ex->regs);
  uint32_t cap = mw_hdr_aux24(rb->hdr) / (uint32_t)sizeof(MwReg);
  uint32_t total_need = (uint32_t)ex->api_slot_base + need;
  if (total_need > cap) {
    uint32_t new_cap = cap * 2u;
    if (new_cap < total_need) { new_cap = total_need; }
    uint32_t new_bytes = new_cap * (uint32_t)sizeof(MwReg);
    uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + new_bytes);
    if (off == 0u) {
      return false;
    }
    MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
    nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, new_bytes);
    MwReg *dst = (MwReg *)mw_raw_data(nrb);
    ex = mw_vm_exec(vm);
    MwReg *src = (MwReg *)mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, ex->regs));
    memcpy(dst, src, cap * sizeof(MwReg));
    for (uint32_t i = cap; i < new_cap; i++) {
      dst[i].val = MW_VAL_NULL;
    }
    ex->regs = mw_ram_val(off);
  }
  if (total_need > ex->reg_top) {
    ex->reg_top = total_need;
  }
  return true;
}

int mw_get_slot_count(const MwVM *vm) {
  if (vm == NULL) {
    return 0;
  }
#if MW_OPT_FIBERS
  if (!mw_is_ram_obj(vm->fiber)) { return 0; }
  const MwExecState *ex = &((const MwObjFiber *)mw_as_obj(vm, vm->fiber))->exec;
#else
  const MwExecState *ex = &vm->exec;
#endif
  return (int)(ex->reg_top - ex->api_slot_base);
}

MwType mw_get_slot_type(const MwVM *vm, int slot) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (mw_is_null(v))   { return MW_TYPE_NULL; }
  if (mw_is_bool(v))   { return MW_TYPE_BOOL; }
  if (mw_is_num(vm, v)){ return MW_TYPE_NUM; }
  if (mw_is_string(vm, v)) { return MW_TYPE_STRING; }
  if (!mw_is_obj(v))   { return MW_TYPE_UNKNOWN; }
  switch (mw_hdr_type(mw_as_obj(vm, v)->hdr)) {
    case MW_OBJ_LIST:    return MW_TYPE_LIST;
    case MW_OBJ_MAP:     return MW_TYPE_MAP;
    case MW_OBJ_FOREIGN: return MW_TYPE_FOREIGN;
    case MW_OBJ_BYTEBUF: return MW_TYPE_BYTEBUFFER;
    default:             return MW_TYPE_UNKNOWN;
  }
}

bool mw_get_slot_bool(const MwVM *vm, int slot) {
  return mw_as_bool(api_slot_ptr(vm, slot)->val);
}

int32_t mw_get_slot_int(const MwVM *vm, int slot) {
  return mw_num_to_i32(vm, api_slot_ptr(vm, slot)->val);
}

uint32_t mw_get_slot_u32(const MwVM *vm, int slot) {
  return mw_num_to_u32(vm, api_slot_ptr(vm, slot)->val);
}

float mw_get_slot_float(const MwVM *vm, int slot) {
  return (float)mw_as_num(vm, api_slot_ptr(vm, slot)->val);
}

double mw_get_slot_double(const MwVM *vm, int slot) {
  return (double)mw_as_num(vm, api_slot_ptr(vm, slot)->val);
}

const char *mw_get_slot_bytes(const MwVM *vm, int slot, size_t *out_len) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (mw_is_obj(v) && mw_hdr_type(mw_as_obj(vm, v)->hdr) == MW_OBJ_STRING) {
    const MwObjString *s = (const MwObjString *)mw_as_obj(vm, v);
    if (out_len != NULL) { *out_len = (size_t)mw_str_len(s); }
    return (const char *)mw_str_bytes(s);
  }
  if (out_len != NULL) { *out_len = 0u; }
  return "";
}

void mw_set_slot_null(MwVM *vm, int slot) {
  api_slot_ptr(vm, slot)->val = MW_VAL_NULL;
}

void mw_set_slot_bool(MwVM *vm, int slot, bool value) {
  api_slot_ptr(vm, slot)->val = mw_bool_val(value);
}

bool mw_set_slot_int(MwVM *vm, int slot, int32_t value) {
  MwValue v = MW_VAL_NULL;
  if (!mw_make_i32(vm, value, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

bool mw_set_slot_u32(MwVM *vm, int slot, uint32_t value) {
  MwValue v = MW_VAL_NULL;
  if (!mw_make_u32(vm, value, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

bool mw_set_slot_float(MwVM *vm, int slot, float value) {
  MwValue v = MW_VAL_NULL;
  if (!mw_make_num(vm, (MwFloat)value, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

bool mw_set_slot_double(MwVM *vm, int slot, double value) {
  MwValue v = MW_VAL_NULL;
  if (!mw_make_num(vm, (MwFloat)value, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

bool mw_set_slot_string(MwVM *vm, int slot, const char *text) {
  return mw_set_slot_bytes(vm, slot, (const uint8_t *)text, strlen(text));
}

bool mw_set_slot_bytes(MwVM *vm, int slot, const uint8_t *bytes, size_t len) {
  MwValue v = MW_VAL_NULL;
  if (!mw_make_string(vm, bytes, len, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

bool mw_set_slot_new_list(MwVM *vm, int slot) {
  MwValue v = MW_VAL_NULL;
  if (!mw_new_list(vm, 0u, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

bool mw_set_slot_new_map(MwVM *vm, int slot) {
  MwValue v = MW_VAL_NULL;
  if (!mw_new_map(vm, 0u, &v)) { return false; }
  api_slot_ptr(vm, slot)->val = v;
  return true;
}

#if MW_OPT_BYTEBUFFER
uint8_t *mw_set_slot_new_bytebuffer(MwVM *vm, int slot, size_t size) {
  MwValue v = MW_VAL_NULL;
  if (size > 0x00FFFFFFu || !mw_new_bytebuf(vm, (uint32_t)size, &v)) {
    return NULL;
  }
  api_slot_ptr(vm, slot)->val = v;
  MwObjByteBuf *bb = (MwObjByteBuf *)mw_as_ram_ptr(vm, v);
  if (size == 0u) {
    return (uint8_t *)bb;
  }
  return mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, bb->backing));
}

bool mw_set_slot_bytebuffer_view(MwVM *vm, int slot, void *data, size_t size, uint32_t flags) {
  if (data == NULL && size > 0u) {
    return false;
  }
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjByteBuf));
  if (off == 0u) {
    return false;
  }
  uint32_t mode = ((flags & MW_VIEW_RO) != 0u) ? MW_BB_MODE_VIEW_RO : MW_BB_MODE_VIEW_RW;
  MwObjByteBuf *bb = (MwObjByteBuf *)(vm->heap_base + off);
  bb->hdr.word = mw_hdr_make(MW_OBJ_BYTEBUF, mode, 0u);
  bb->backing = MW_VAL_NULL;
  bb->ext_ptr = (uint8_t *)data;
  bb->offset = 0u;
  bb->length = (uint32_t)size;
  api_slot_ptr(vm, slot)->val = mw_ram_val(off);
  return true;
}

uint8_t *mw_get_slot_bytebuffer(const MwVM *vm, int slot, size_t *out_size) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (!mw_is_ram_obj(v)) { return NULL; }
  MwObjByteBuf *bb = (MwObjByteBuf *)mw_as_ram_ptr(vm, v);
  if (mw_hdr_type(bb->hdr) != MW_OBJ_BYTEBUF) { return NULL; }
  uint32_t mode = mw_hdr_flags(bb->hdr);
  if (mode == MW_BB_MODE_DETACHED || mode == MW_BB_MODE_VIEW_RO) { return NULL; }
  if (out_size != NULL) { *out_size = bb->length; }
  if (mode == MW_BB_MODE_OWNED) {
    return mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, bb->backing)) + bb->offset;
  }
  return bb->ext_ptr;
}

const uint8_t *mw_get_slot_bytebuffer_const(const MwVM *vm, int slot, size_t *out_size) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (!mw_is_obj(v)) { return NULL; }
  const MwObjByteBuf *bb = (const MwObjByteBuf *)mw_as_obj(vm, v);
  if (mw_hdr_type(bb->hdr) != MW_OBJ_BYTEBUF || mw_hdr_flags(bb->hdr) == MW_BB_MODE_DETACHED) {
    return NULL;
  }
  if (out_size != NULL) { *out_size = bb->length; }
  if (mw_hdr_flags(bb->hdr) == MW_BB_MODE_OWNED) {
    return mw_raw_data_const((const MwObjRawBytes *)mw_as_obj(vm, bb->backing)) + bb->offset;
  }
  return bb->ext_ptr;
}

bool mw_update_bytebuffer_view(MwVM *vm, MwHandle *handle, void *new_ptr, size_t new_size) {
  if (vm == NULL || handle == NULL || !mw_is_ram_obj(handle->value)) {
    return false;
  }
  MwObjByteBuf *bb = (MwObjByteBuf *)mw_as_ram_ptr(vm, handle->value);
  if (mw_hdr_type(bb->hdr) != MW_OBJ_BYTEBUF || mw_hdr_flags(bb->hdr) == MW_BB_MODE_OWNED) {
    return false;
  }
  bb->ext_ptr = (uint8_t *)new_ptr;
  bb->length = (uint32_t)new_size;
  return true;
}

void mw_detach_bytebuffer_view(MwVM *vm, MwHandle *handle) {
  if (vm == NULL || handle == NULL || !mw_is_ram_obj(handle->value)) {
    return;
  }
  MwObjByteBuf *bb = (MwObjByteBuf *)mw_as_ram_ptr(vm, handle->value);
  if (mw_hdr_type(bb->hdr) == MW_OBJ_BYTEBUF) {
    bb->hdr.word = mw_hdr_make(MW_OBJ_BYTEBUF, MW_BB_MODE_DETACHED, 0u);
    bb->ext_ptr = NULL;
    bb->length = 0u;
  }
}
#endif

MwHandle *mw_get_slot_handle(MwVM *vm, int slot) {
  return mw_handle_alloc(vm, api_slot_ptr(vm, slot)->val);
}

void mw_set_slot_handle(MwVM *vm, int slot, const MwHandle *handle) {
  api_slot_ptr(vm, slot)->val = (handle != NULL) ? handle->value : MW_VAL_NULL;
}

void mw_release_handle(MwVM *vm, MwHandle *handle) {
  mw_handle_free(vm, handle);
}
