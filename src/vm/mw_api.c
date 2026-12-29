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
#if MW_VALUE_BITS == 32 && MW_OPT_INLINE_STR
  if (mw_is_inline_str(v)) {
    MwVM *mvm = (MwVM *)(uintptr_t)vm;
    uint8_t *buf = (uint8_t *)mvm->api_str_buf[(uint32_t)slot & 7u];
    uint32_t len = mw_inline_str_unpack(v, buf);
    if (out_len != NULL) { *out_len = (size_t)len; }
    return (const char *)buf;
  }
#endif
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

void *mw_set_slot_new_foreign(MwVM *vm, int slot, int class_slot, size_t size) {
  if (vm == NULL || size > 0x00FFFFFFu) { return NULL; }
  MwValue cls_val = api_slot_ptr(vm, class_slot)->val;
  if (!mw_is_obj(cls_val) || mw_hdr_type(mw_as_obj(vm, cls_val)->hdr) != MW_OBJ_CLASS) {
    return NULL;
  }
  uint16_t cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, cls_val));
  MwValue fval = MW_VAL_NULL;
  if (!mw_new_foreign(vm, cid, (uint32_t)size, &fval)) {
    return NULL;
  }
  api_slot_ptr(vm, slot)->val = fval;
  return mw_foreign_data((MwObjForeign *)mw_as_ram_ptr(vm, fval));
}

void *mw_get_slot_foreign(const MwVM *vm, int slot, size_t *out_size) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (!mw_is_ram_obj(v)) { return NULL; }
  MwObj *o = mw_as_ram_ptr(vm, v);
  if (mw_hdr_type(o->hdr) != MW_OBJ_FOREIGN) { return NULL; }
  MwObjForeign *f = (MwObjForeign *)o;
  if (out_size != NULL) { *out_size = (size_t)f->size; }
  return mw_foreign_data(f);
}

int mw_get_list_count(const MwVM *vm, int slot) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (!mw_is_obj(v) || mw_hdr_type(mw_as_obj(vm, v)->hdr) != MW_OBJ_LIST) { return 0; }
  return (int)((const MwObjList *)mw_as_obj(vm, v))->count;
}

bool mw_get_list_element(MwVM *vm, int list_slot, int index, int element_slot) {
  MwValue lv = api_slot_ptr(vm, list_slot)->val;
  if (!mw_is_obj(lv) || mw_hdr_type(mw_as_obj(vm, lv)->hdr) != MW_OBJ_LIST) { return false; }
  MwValue out = MW_VAL_NULL;
  if (!mw_list_get(vm, lv, (int32_t)index, &out)) { return false; }
  api_slot_ptr(vm, element_slot)->val = out;
  return true;
}

bool mw_set_list_element(MwVM *vm, int list_slot, int index, int element_slot) {
  MwValue lv = api_slot_ptr(vm, list_slot)->val;
  MwValue ev = api_slot_ptr(vm, element_slot)->val;
  if (!mw_is_ram_obj(lv) || mw_hdr_type(mw_as_obj(vm, lv)->hdr) != MW_OBJ_LIST) { return false; }
  return mw_list_set(vm, lv, (int32_t)index, ev);
}

bool mw_insert_in_list(MwVM *vm, int list_slot, int index, int element_slot) {
  MwValue lv = api_slot_ptr(vm, list_slot)->val;
  MwValue ev = api_slot_ptr(vm, element_slot)->val;
  if (!mw_is_ram_obj(lv) || mw_hdr_type(mw_as_obj(vm, lv)->hdr) != MW_OBJ_LIST) { return false; }
  if (index == -1) {
    return mw_list_add(vm, lv, ev);
  }
  return mw_list_insert(vm, lv, (int32_t)index, ev);
}

int mw_get_map_count(const MwVM *vm, int slot) {
  MwValue v = api_slot_ptr(vm, slot)->val;
  if (!mw_is_obj(v) || mw_hdr_type(mw_as_obj(vm, v)->hdr) != MW_OBJ_MAP) { return 0; }
  return (int)((const MwObjMap *)mw_as_obj(vm, v))->count;
}

bool mw_get_map_contains_key(const MwVM *vm, int map_slot, int key_slot) {
  MwValue mv = api_slot_ptr(vm, map_slot)->val;
  MwValue kv = api_slot_ptr(vm, key_slot)->val;
  if (!mw_is_obj(mv) || mw_hdr_type(mw_as_obj(vm, mv)->hdr) != MW_OBJ_MAP) { return false; }
  bool found = false;
  (void)mw_map_get(vm, mv, kv, NULL, &found);
  return found;
}

bool mw_get_map_value(MwVM *vm, int map_slot, int key_slot, int value_slot) {
  MwValue mv = api_slot_ptr(vm, map_slot)->val;
  MwValue kv = api_slot_ptr(vm, key_slot)->val;
  if (!mw_is_obj(mv) || mw_hdr_type(mw_as_obj(vm, mv)->hdr) != MW_OBJ_MAP) { return false; }
  MwValue out = MW_VAL_NULL;
  bool found = false;
  (void)mw_map_get(vm, mv, kv, &out, &found);
  api_slot_ptr(vm, value_slot)->val = found ? out : MW_VAL_NULL;
  return found;
}

bool mw_set_map_value(MwVM *vm, int map_slot, int key_slot, int value_slot) {
  MwValue mv = api_slot_ptr(vm, map_slot)->val;
  MwValue kv = api_slot_ptr(vm, key_slot)->val;
  MwValue vv = api_slot_ptr(vm, value_slot)->val;
  if (!mw_is_ram_obj(mv) || mw_hdr_type(mw_as_obj(vm, mv)->hdr) != MW_OBJ_MAP) { return false; }
  if (!mw_map_is_valid_key(vm, kv)) { return false; }
  return mw_map_set(vm, mv, kv, vv);
}

bool mw_remove_map_value(MwVM *vm, int map_slot, int key_slot, int removed_slot) {
  MwValue mv = api_slot_ptr(vm, map_slot)->val;
  MwValue kv = api_slot_ptr(vm, key_slot)->val;
  if (!mw_is_ram_obj(mv) || mw_hdr_type(mw_as_obj(vm, mv)->hdr) != MW_OBJ_MAP) { return false; }
  MwValue out = MW_VAL_NULL;
  bool found = false;
  (void)mw_map_remove(vm, mv, kv, &out, &found);
  api_slot_ptr(vm, removed_slot)->val = found ? out : MW_VAL_NULL;
  return found;
}

static MwValue api_find_module(const MwVM *vm, const char *module) {
  if (vm == NULL || module == NULL) {
    return MW_VAL_NULL;
  }
  if (strcmp(module, "core") == 0 && mw_is_obj(vm->core_module)) {
    return vm->core_module;
  }
  if (!mw_is_obj(vm->modules)) {
    return MW_VAL_NULL;
  }
  size_t mlen = strlen(module);
  const MwObjMap *map = (const MwObjMap *)mw_as_obj(vm, vm->modules);
  if (!mw_is_obj(map->entries)) { return MW_VAL_NULL; }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, map->entries);
  uint32_t cap = mw_arr_cap(arr);
  const MwMapEntry *es = (const MwMapEntry *)(arr + 1);
  uint8_t sc[4];
  for (uint32_t i = 0u; i < cap; i++) {
    if (!mw_is_undefined(es[i].key) && mw_is_string(vm, es[i].key)) {
      MwStrSlice sl = mw_str_view(vm, es[i].key, sc);
      if (sl.len == mlen && memcmp(sl.ptr, module, mlen) == 0) {
        return es[i].value;
      }
    }
  }
  return MW_VAL_NULL;
}

bool mw_has_module(const MwVM *vm, const char *module) {
  return !mw_is_null(api_find_module(vm, module));
}

bool mw_has_variable(const MwVM *vm, const char *module, const char *name) {
  MwValue mod_v = api_find_module(vm, module);
  if (!mw_is_obj(mod_v) || name == NULL) { return false; }
  const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mod_v);
  if (!mw_is_obj(mo->var_names)) { return false; }
  size_t nlen = strlen(name);
  const MwObjArray *narr = (const MwObjArray *)mw_as_obj(vm, mo->var_names);
  const MwValue *names = (const MwValue *)(narr + 1);
  uint32_t lim = (mo->var_count < mw_arr_cap(narr)) ? mo->var_count : mw_arr_cap(narr);
  uint8_t sc[4];
  for (uint32_t i = 0u; i < lim; i++) {
    if (mw_is_string(vm, names[i])) {
      MwStrSlice sl = mw_str_view(vm, names[i], sc);
      if (sl.len == nlen && memcmp(sl.ptr, name, nlen) == 0) {
        return true;
      }
    }
  }
  return false;
}

bool mw_get_variable(MwVM *vm, const char *module, const char *name, int slot) {
  MwValue mod_v = api_find_module(vm, module);
  if (!mw_is_obj(mod_v) || name == NULL) { return false; }
  const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mod_v);
  if (!mw_is_obj(mo->var_names) || !mw_is_obj(mo->variables)) { return false; }
  size_t nlen = strlen(name);
  const MwObjArray *narr = (const MwObjArray *)mw_as_obj(vm, mo->var_names);
  const MwObjArray *varr = (const MwObjArray *)mw_as_obj(vm, mo->variables);
  const MwValue *names = (const MwValue *)(narr + 1);
  const MwValue *vals = (const MwValue *)(varr + 1);
  uint32_t lim = (mo->var_count < mw_arr_cap(narr)) ? mo->var_count : mw_arr_cap(narr);
  uint8_t sc[4];
  for (uint32_t i = 0u; i < lim; i++) {
    if (mw_is_string(vm, names[i])) {
      MwStrSlice sl = mw_str_view(vm, names[i], sc);
      if (sl.len == nlen && memcmp(sl.ptr, name, nlen) == 0) {
        api_slot_ptr(vm, slot)->val = vals[i];
        return true;
      }
    }
  }
  return false;
}

MwHandle *mw_make_call_handle(MwVM *vm, const char *signature) {
  if (vm == NULL || signature == NULL) { return NULL; }
  uint16_t sym = 0u;
  if (!mw_intern_symbol(vm, (const uint8_t *)signature, strlen(signature), &sym)) {
    return NULL;
  }
  uint8_t arity = 0u;
  for (const char *p = signature; *p != '\0'; p++) {
    if (*p == '_') { arity++; }
  }
  uint32_t packed = ((uint32_t)arity << 16u) | (uint32_t)sym;
#if MW_VALUE_BITS == 32
  MwValue hv = mw_int31_val((int32_t)packed);
#else
  MwValue hv = mw_double_val((double)packed);
#endif
  return mw_handle_alloc(vm, hv);
}

MwResult mw_call(MwVM *vm, MwHandle *method) {
  if (vm == NULL || method == NULL) { return MW_RESULT_RUNTIME_ERROR; }
#if MW_VALUE_BITS == 32
  if (!mw_is_int31(method->value)) { return MW_RESULT_RUNTIME_ERROR; }
  uint32_t packed = (uint32_t)mw_as_int31(method->value);
#else
  if (!mw_is_double(method->value)) { return MW_RESULT_RUNTIME_ERROR; }
  uint32_t packed = (uint32_t)mw_as_double(method->value);
#endif
  uint16_t sym = (uint16_t)(packed & 0xFFFFu);
  uint8_t arity = (uint8_t)((packed >> 16u) & 0xFFu);
  return mw_vm_call_symbol(vm, sym, arity);
}

void mw_abort_fiber(MwVM *vm, int slot) {
  if (vm == NULL) { return; }
  MwValue err = api_slot_ptr(vm, slot)->val;
  mw_vm_exec(vm)->error = err;
}

bool mw_verify_c_struct_desc(const MwCStructDesc *desc) {
  if (desc == NULL || desc->name == NULL || desc->byte_size == 0u ||
      desc->align == 0u || (desc->align & (desc->align - 1u)) != 0u ||
      (desc->byte_size % desc->align) != 0u) {
    return false;
  }
  if (desc->field_count > 0u && desc->fields == NULL) {
    return false;
  }
  for (uint8_t i = 0u; i < desc->field_count; i++) {
    const MwCStructField *f = &desc->fields[i];
    uint16_t fsz = 1u;
    switch ((MwElemType)f->elem_type) {
      case MW_ELEM_U8:
      case MW_ELEM_I8:
      case MW_ELEM_BOOL: fsz = 1u; break;
      case MW_ELEM_U16:
      case MW_ELEM_I16:  fsz = 2u; break;
      case MW_ELEM_U32:
      case MW_ELEM_I32:
      case MW_ELEM_F32:  fsz = 4u; break;
      case MW_ELEM_F64:  fsz = 8u; break;
      default:           fsz = 1u; break;
    }
    if ((uint32_t)f->byte_offset + (uint32_t)fsz > (uint32_t)desc->byte_size) {
      return false;
    }
  }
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

bool mw_set_slot_c_struct_view(MwVM *vm, int slot, void *data, size_t count,
                               const MwCStructDesc *desc, uint32_t flags) {
  if (!mw_verify_c_struct_desc(desc)) {
    return false;
  }
  if (count > 0u && (data == NULL || ((uintptr_t)data % (uintptr_t)desc->align) != 0u)) {
    return false;
  }
  size_t total_bytes = count * (size_t)desc->byte_size;
  if (count > 0u && total_bytes / count != (size_t)desc->byte_size) {
    return false; /* Overflow guard */
  }
  return mw_set_slot_bytebuffer_view(vm, slot, data, total_bytes, flags);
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
