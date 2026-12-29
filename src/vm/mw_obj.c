#include "vm/mw_obj_api.h"
#include "vm/mw_opcodes.h"

#include <math.h>

/* ===========================================================================
 * Canonical Number Helpers (32-bit int31 + lossless int32/uint32 + float32/64)
 * =========================================================================== */

bool mw_is_num(const MwVM *vm, MwValue v) {
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return true;
  }
  if (!mw_is_obj(v)) {
    return false;
  }
  return mw_hdr_type(mw_as_obj(vm, v)->hdr) == MW_OBJ_NUM;
#else
  MW_UNUSED(vm);
  return mw_is_double(v);
#endif
}

MwFloat mw_as_num(const MwVM *vm, MwValue v) {
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return (MwFloat)mw_as_int31(v);
  }
  MW_ASSERT(mw_is_obj(v));
  const MwObjNum *n = (const MwObjNum *)mw_as_obj(vm, v);
  MW_ASSERT(mw_hdr_type(n->hdr) == MW_OBJ_NUM);
  return mw_obj_num_get_float(n);
#else
  MW_UNUSED(vm);
  return mw_as_double(v);
#endif
}

uint32_t mw_num_to_u32(const MwVM *vm, MwValue v) {
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return (uint32_t)mw_as_int31(v);
  }
  const MwObjNum *n = (const MwObjNum *)mw_as_obj(vm, v);
  MW_ASSERT(mw_hdr_type(n->hdr) == MW_OBJ_NUM);
#if !MW_OPT_FLOAT64
  uint32_t fl = mw_hdr_flags(n->hdr);
  if (fl == MW_NUM_FLAG_UINT32) {
    return mw_obj_num_get_u32(n);
  }
  if (fl == MW_NUM_FLAG_INT32) {
    return (uint32_t)mw_obj_num_get_i32(n);
  }
#endif
  MwFloat d = mw_obj_num_get_float(n);
#else
  MW_UNUSED(vm);
  double d = mw_as_double(v);
#endif
  if (!isfinite(d)) {
    return 0u;
  }
#if MW_OPT_FLOAT64
  double t = fmod(trunc(d), 4294967296.0);
  if (t < 0.0) {
    t += 4294967296.0;
  }
  return (uint32_t)t;
#else
  float t = fmodf(truncf(d), 4294967296.0f);
  if (t < 0.0f) {
    t += 4294967296.0f;
  }
  return (uint32_t)t;
#endif
}

int32_t mw_num_to_i32(const MwVM *vm, MwValue v) {
  uint32_t u = mw_num_to_u32(vm, v);
  int32_t out;
  memcpy(&out, &u, sizeof(out));
  return out;
}

bool mw_make_num(MwVM *vm, MwFloat d, MwValue *out) {
#if MW_VALUE_BITS == 64
  MW_UNUSED(vm);
  *out = mw_double_val(d);
  return true;
#else
  if (isnan(d)) {
    *out = MW_ROM_NAN;
    return true;
  }
  if (isinf(d)) {
    *out = (d < MW_F(0.0)) ? MW_ROM_NEG_INF : MW_ROM_POS_INF;
    return true;
  }
  if (d == MW_F(0.0)) {
    *out = (signbit(d) != 0) ? MW_ROM_NEG_ZERO : mw_int31_val(0);
    return true;
  }
  /* Canonical int31 demotion for exact whole numbers in [-2^30, 2^30 - 1] */
  if (d >= (MwFloat)MW_INT31_MIN && d <= (MwFloat)MW_INT31_MAX) {
    int32_t i = (int32_t)d;
    if ((MwFloat)i == d && mw_fits_int31(i)) {
      *out = mw_int31_val(i);
      return true;
    }
  }
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjNum));
  if (off == 0u) {
    return false;
  }
  MwObjNum *n = (MwObjNum *)(vm->heap_base + off);
  n->hdr.word = mw_hdr_make(MW_OBJ_NUM, MW_NUM_FLAG_FLOAT, 0u);
  mw_obj_num_set_float(n, d);
  *out = mw_ram_val(off);
  return true;
#endif
}

bool mw_make_i32(MwVM *vm, int32_t i, MwValue *out) {
#if MW_VALUE_BITS == 64
  MW_UNUSED(vm);
  *out = mw_double_val((double)i);
  return true;
#else
  if (mw_fits_int31(i)) {
    *out = mw_int31_val(i);
    return true;
  }
#if !MW_OPT_FLOAT64
  /* Lossless exact int32_t boxing in float32 mode (0 extra bytes!) */
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjNum));
  if (off == 0u) {
    return false;
  }
  MwObjNum *n = (MwObjNum *)(vm->heap_base + off);
  n->hdr.word = mw_hdr_make(MW_OBJ_NUM, MW_NUM_FLAG_INT32, 0u);
  memcpy(n->payload, &i, sizeof(i));
  *out = mw_ram_val(off);
  return true;
#else
  return mw_make_num(vm, (double)i, out);
#endif
#endif
}

bool mw_make_u32(MwVM *vm, uint32_t u, MwValue *out) {
#if MW_VALUE_BITS == 64
  MW_UNUSED(vm);
  *out = mw_double_val((double)u);
  return true;
#else
  if (u <= (uint32_t)MW_INT31_MAX) {
    *out = mw_int31_val((int32_t)u);
    return true;
  }
#if !MW_OPT_FLOAT64
  /* Lossless exact uint32_t boxing in float32 mode (MCU peripheral registers & Wren bitwise!) */
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjNum));
  if (off == 0u) {
    return false;
  }
  MwObjNum *n = (MwObjNum *)(vm->heap_base + off);
  n->hdr.word = mw_hdr_make(MW_OBJ_NUM, MW_NUM_FLAG_UINT32, 0u);
  memcpy(n->payload, &u, sizeof(u));
  *out = mw_ram_val(off);
  return true;
#else
  return mw_make_num(vm, (double)u, out);
#endif
#endif
}

/* ===========================================================================
 * Canonical Strings (inline 0..3B + SWAR Murmur3-32 + MW_STR_ASCII_BIT)
 * =========================================================================== */

bool mw_is_string(const MwVM *vm, MwValue v) {
#if MW_OPT_INLINE_STR
  if (mw_is_inline_str(v)) {
    return true;
  }
#endif
  if (!mw_is_obj(v)) {
    return false;
  }
  return mw_hdr_type(mw_as_obj(vm, v)->hdr) == MW_OBJ_STRING;
}

MwStrSlice mw_str_view(const MwVM *vm, MwValue v, uint8_t scratch[4]) {
  MwStrSlice sl;
#if MW_OPT_INLINE_STR
  if (mw_is_inline_str(v)) {
    sl.len = mw_inline_str_unpack(v, scratch);
    sl.ptr = scratch;
    return sl;
  }
#else
  MW_UNUSED(scratch);
#endif
  const MwObjString *s = (const MwObjString *)mw_as_obj(vm, v);
  MW_ASSERT(mw_hdr_type(s->hdr) == MW_OBJ_STRING);
  sl.ptr = mw_str_bytes(s);
  sl.len = mw_str_len(s);
  return sl;
}

bool mw_make_string(MwVM *vm, const uint8_t *bytes, size_t len, MwValue *out) {
#if MW_OPT_INLINE_STR
  if (len <= 3u) {
    *out = mw_make_inline_str(bytes, len);
    return true;
  }
#endif
  if (len > 0x00FFFFFFu) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t ulen = (uint32_t)len;
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + ulen + 1u);
  if (off == 0u) {
    return false;
  }
  MwObjString *s = (MwObjString *)(vm->heap_base + off);
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(bytes, len, &is_ascii);
  s->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, ulen);
  s->hash = hash;
  uint8_t *dst = mw_str_bytes_mut(s);
  if (ulen > 0u) {
    memcpy(dst, bytes, ulen);
  }
  dst[ulen] = 0u;
  *out = mw_ram_val(off);
  return true;
}

bool mw_make_cstring(MwVM *vm, const char *cstr, MwValue *out) {
  return mw_make_string(vm, (const uint8_t *)cstr, strlen(cstr), out);
}

/* ===========================================================================
 * Canonical Value Equality, Hashing & Class ID
 * =========================================================================== */

uint16_t mw_val_class_id(const MwVM *vm, MwValue v) {
  if (mw_is_null(v)) {
    return MW_CLS_NULL;
  }
  if (mw_is_bool(v)) {
    return MW_CLS_BOOL;
  }
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return MW_CLS_NUM;
  }
#if MW_OPT_INLINE_STR
  if (mw_is_inline_str(v)) {
    return MW_CLS_STRING;
  }
#endif
#else
  if (mw_is_double(v)) {
    return MW_CLS_NUM;
  }
#endif
  if (!mw_is_obj(v)) {
    return MW_CLS_OBJECT;
  }
  const MwObj *o = mw_as_obj(vm, v);
  MwObjHeader h = o->hdr;
  switch (mw_hdr_type(h)) {
    case MW_OBJ_NUM:      return MW_CLS_NUM;
    case MW_OBJ_STRING:   return MW_CLS_STRING;
    case MW_OBJ_RANGE:    return MW_CLS_RANGE;
    case MW_OBJ_CLASS:    return mw_class_id((const MwObjClass *)o);
    case MW_OBJ_INSTANCE: return mw_inst_class_id((const MwObjInstance *)o);
    case MW_OBJ_LIST:     return MW_CLS_LIST;
    case MW_OBJ_MAP:      return MW_CLS_MAP;
    case MW_OBJ_CLOSURE:
    case MW_OBJ_FN:       return MW_CLS_FN;
    case MW_OBJ_FIBER:    return MW_CLS_FIBER;
    case MW_OBJ_FOREIGN:  return mw_foreign_class_id((const MwObjForeign *)o);
    case MW_OBJ_BYTEBUF:  return MW_CLS_BYTEBUF;
    case MW_OBJ_RAW_BYTES:
      if (mw_hdr_flags(h) == MW_RAW_FLAG_STRUCT_POD) {
        return (uint16_t)((mw_hdr_aux24(h) >> 8u) & 0xFFFFu);
      }
      return MW_CLS_OBJECT;
    default:
      return MW_CLS_OBJECT;
  }
}

static uint32_t hash_double_norm(MwFloat d) {
  if (d == MW_F(0.0)) {
    d = MW_F(0.0); /* Normalize -0.0 -> +0.0 */
  }
#if MW_OPT_FLOAT64
  uint64_t bits;
  memcpy(&bits, &d, sizeof(bits));
  return mw_fmix32((uint32_t)bits ^ (uint32_t)(bits >> 32u));
#else
  uint32_t bits;
  memcpy(&bits, &d, sizeof(bits));
  return mw_fmix32(bits);
#endif
}

uint32_t mw_hash_value(const MwVM *vm, MwValue v) {
  if (mw_is_null(v)) {
    return 0x1A2B3C4Du;
  }
  if (mw_is_bool(v)) {
    return mw_is_true(v) ? 0x5E6F7A8Bu : 0x9C0D1E2Fu;
  }
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return mw_fmix32((uint32_t)mw_as_int31(v));
  }
#if MW_OPT_INLINE_STR
  if (mw_is_inline_str(v)) {
    return mw_fmix32(v);
  }
#endif
#else
  if (mw_is_double(v)) {
    double d = mw_as_double(v);
    if (d == 0.0) {
      d = 0.0;
    }
    if (d >= (double)MW_INT31_MIN && d <= (double)MW_INT31_MAX) {
      int32_t i = (int32_t)d;
      if ((double)i == d) {
        return mw_fmix32((uint32_t)i);
      }
    }
    return hash_double_norm(d);
  }
#endif
  if (!mw_is_obj(v)) {
    return mw_fmix32((uint32_t)v);
  }
  const MwObj *o = mw_as_obj(vm, v);
  switch (mw_hdr_type(o->hdr)) {
    case MW_OBJ_NUM: {
      const MwObjNum *n = (const MwObjNum *)o;
#if !MW_OPT_FLOAT64
      uint32_t fl = mw_hdr_flags(n->hdr);
      if (fl == MW_NUM_FLAG_UINT32) {
        return mw_fmix32(mw_obj_num_get_u32(n) ^ 0x9E3779B9u);
      }
      if (fl == MW_NUM_FLAG_INT32) {
        return mw_fmix32((uint32_t)mw_obj_num_get_i32(n));
      }
#endif
      return hash_double_norm(mw_obj_num_get_float(n));
    }
    case MW_OBJ_STRING:
      return ((const MwObjString *)o)->hash;
    case MW_OBJ_RANGE: {
      const MwObjRange *r = (const MwObjRange *)o;
      uint32_t h = mw_hash_value(vm, r->from) ^ (mw_hash_value(vm, r->to) * 0x9E3779B9u);
      return h ^ mw_hdr_flags(r->hdr);
    }
    case MW_OBJ_CLASS:
      return mw_fmix32((uint32_t)mw_class_id((const MwObjClass *)o) ^ 0x517CC1B7u);
    case MW_OBJ_RAW_BYTES:
      if (mw_hdr_flags(o->hdr) == MW_RAW_FLAG_STRUCT_POD) {
        uint32_t words = mw_hdr_aux24(o->hdr) & 0xFFu;
        return mw_hash_bytes_ascii(mw_raw_data_const((const MwObjRawBytes *)o), words * 4u, NULL);
      }
      return mw_fmix32((uint32_t)v);
    default:
      return mw_fmix32((uint32_t)v);
  }
}

bool mw_values_equal(const MwVM *vm, MwValue a, MwValue b) {
  if (a == b) {
    return true;
  }
  /* Special numeric equality: -0.0 == +0.0 and lossless int32/uint32 vs float */
  if (mw_is_num(vm, a) && mw_is_num(vm, b)) {
#if MW_VALUE_BITS == 32 && !MW_OPT_FLOAT64
    if (mw_is_obj(a) && mw_is_obj(b)) {
      const MwObjNum *na = (const MwObjNum *)mw_as_obj(vm, a);
      const MwObjNum *nb = (const MwObjNum *)mw_as_obj(vm, b);
      uint32_t fa = mw_hdr_flags(na->hdr);
      uint32_t fb = mw_hdr_flags(nb->hdr);
      if (fa == MW_NUM_FLAG_UINT32 && fb == MW_NUM_FLAG_UINT32) {
        return mw_obj_num_get_u32(na) == mw_obj_num_get_u32(nb);
      }
      if (fa == MW_NUM_FLAG_INT32 && fb == MW_NUM_FLAG_INT32) {
        return mw_obj_num_get_i32(na) == mw_obj_num_get_i32(nb);
      }
    }
#endif
    MwFloat da = mw_as_num(vm, a);
    MwFloat db = mw_as_num(vm, b);
    if (isnan(da) && isnan(db)) {
      return true; /* Canonical NaN equality for Map/Object.same/List.indexOf */
    }
    return da == db;
  }
  if (!mw_is_obj(a) || !mw_is_obj(b)) {
    return false;
  }
  const MwObj *oa = mw_as_obj(vm, a);
  const MwObj *ob = mw_as_obj(vm, b);
  MwObjType ta = mw_hdr_type(oa->hdr);
  if (ta != mw_hdr_type(ob->hdr)) {
    return false;
  }
  if (ta == MW_OBJ_STRING) {
    const MwObjString *sa = (const MwObjString *)oa;
    const MwObjString *sb = (const MwObjString *)ob;
    uint32_t la = mw_str_len(sa);
    if (la != mw_str_len(sb) || sa->hash != sb->hash) {
      return false;
    }
    return memcmp(mw_str_bytes(sa), mw_str_bytes(sb), la) == 0;
  }
  if (ta == MW_OBJ_RANGE) {
    const MwObjRange *ra = (const MwObjRange *)oa;
    const MwObjRange *rb = (const MwObjRange *)ob;
    return mw_hdr_flags(ra->hdr) == mw_hdr_flags(rb->hdr) &&
           mw_values_equal(vm, ra->from, rb->from) &&
           mw_values_equal(vm, ra->to, rb->to);
  }
  if (ta == MW_OBJ_RAW_BYTES && mw_hdr_flags(oa->hdr) == MW_RAW_FLAG_STRUCT_POD &&
      mw_hdr_flags(ob->hdr) == MW_RAW_FLAG_STRUCT_POD) {
    if (mw_hdr_aux24(oa->hdr) != mw_hdr_aux24(ob->hdr)) {
      return false;
    }
    uint32_t words = mw_hdr_aux24(oa->hdr) & 0xFFu;
    return memcmp(mw_raw_data_const((const MwObjRawBytes *)oa),
                  mw_raw_data_const((const MwObjRawBytes *)ob), words * 4u) == 0;
  }
  return false;
}

bool mw_map_is_valid_key(const MwVM *vm, MwValue v) {
  if (mw_is_null(v) || mw_is_bool(v) || mw_is_num(vm, v) || mw_is_string(vm, v)) {
    return true;
  }
  if (!mw_is_obj(v)) {
    return false;
  }
  MwObjHeader h = mw_as_obj(vm, v)->hdr;
  MwObjType t = mw_hdr_type(h);
  if (t == MW_OBJ_RANGE || t == MW_OBJ_CLASS) {
    return true;
  }
  if (t == MW_OBJ_RAW_BYTES && mw_hdr_flags(h) == MW_RAW_FLAG_STRUCT_POD) {
    return true;
  }
  return false;
}

/* ===========================================================================
 * Range, List, TypedList & Zero-Tombstone Map
 * =========================================================================== */

bool mw_new_range(MwVM *vm, MwValue from, MwValue to, bool is_inclusive, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rf = mw_root_push(&rs, from);
  MwRoot rt = mw_root_push(&rs, to);

  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRange));
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjRange *r = (MwObjRange *)(vm->heap_base + off);
  r->hdr.word = mw_hdr_make(MW_OBJ_RANGE, is_inclusive ? MW_RANGE_FLAG_INCLUSIVE : 0u, 0u);
  r->from = mw_root_get(&rs, rf);
  r->to = mw_root_get(&rs, rt);
  *out = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

bool mw_new_list(MwVM *vm, uint32_t initial_cap, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwValue data = MW_VAL_NULL;

  if (initial_cap > 0u) {
    uint32_t arr_off = mw_alloc_raw(
        vm, (uint32_t)sizeof(MwObjArray) + initial_cap * (uint32_t)sizeof(MwValue));
    if (arr_off == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjArray *arr = (MwObjArray *)(vm->heap_base + arr_off);
    arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, initial_cap);
    MwValue *vals = mw_arr_vals(arr);
    for (uint32_t i = 0u; i < initial_cap; i++) {
      vals[i] = MW_VAL_NULL;
    }
    data = mw_ram_val(arr_off);
  }
  MwRoot rdata = mw_root_push(&rs, data);

  uint32_t loff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjList));
  if (loff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjList *list = (MwObjList *)(vm->heap_base + loff);
  list->hdr.word = mw_hdr_make(MW_OBJ_LIST, MW_LIST_FLAG_UNTYPED, 0u);
  list->data = mw_root_get(&rs, rdata);
  list->count = 0u;
  list->capacity = initial_cap;
  *out = mw_ram_val(loff);
  mw_roots_leave(&rs);
  return true;
}

static bool list_grow(MwVM *vm, MwRootScope *rs, MwRoot rlist, uint32_t min_cap) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(rs, rlist));
  uint32_t cap = list->capacity;
  uint32_t new_cap = (cap < 4u) ? 4u : ((cap < 16u) ? (cap * 2u) : (cap + (cap >> 1u)));
  if (new_cap < min_cap) {
    new_cap = min_cap;
  }
  if (new_cap > 0x00FFFFFFu) {
    vm->heap.oom_flag = true;
    return false;
  }

  uint32_t arr_off =
      mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + new_cap * (uint32_t)sizeof(MwValue));
  if (arr_off == 0u) {
    return false;
  }
  MwObjArray *new_arr = (MwObjArray *)(vm->heap_base + arr_off);
  new_arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, new_cap);
  MwValue *dst = mw_arr_vals(new_arr);

  /* Re-dereference list after allocation! */
  list = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(rs, rlist));
  if (list->count > 0u && mw_is_ram_obj(list->data)) {
    MwObjArray *old_arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
    memcpy(dst, mw_arr_vals(old_arr), list->count * sizeof(MwValue));
  }
  for (uint32_t i = list->count; i < new_cap; i++) {
    dst[i] = MW_VAL_NULL;
  }
  list->data = mw_ram_val(arr_off);
  list->capacity = new_cap;
  return true;
}

static bool tlist_pack_val(const MwVM *vm, uint8_t kind, MwValue item, uint32_t *out_w) {
  if (kind == MW_RAW_BOOL) {
    if (!mw_is_bool(item)) { return false; }
    *out_w = mw_as_bool(item) ? 1u : 0u;
    return true;
  }
  if (!mw_is_num(vm, item)) { return false; }
  if (kind == MW_RAW_F32) {
    float f = (float)mw_as_num(vm, item);
    memcpy(out_w, &f, 4u);
    return true;
  }
  if (kind == MW_RAW_U32) {
    *out_w = mw_num_to_u32(vm, item);
    return true;
  }
  if (kind == MW_RAW_U8) {
    *out_w = (uint32_t)(mw_num_to_i32(vm, item) & 0xFF);
    return true;
  }
  *out_w = (uint32_t)mw_num_to_i32(vm, item);
  return true;
}

static bool tlist_unpack_val(MwVM *vm, uint8_t kind, uint32_t w, MwValue *out) {
  if (kind == MW_RAW_BOOL) {
    *out = mw_bool_val(w != 0u);
    return true;
  }
  if (kind == MW_RAW_F32) {
    float f;
    memcpy(&f, &w, 4u);
    return mw_make_num(vm, (MwFloat)f, out);
  }
  if (kind == MW_RAW_U32 || kind == MW_RAW_U8) {
    return mw_make_u32(vm, w, out);
  }
  int32_t i;
  memcpy(&i, &w, 4u);
  return mw_make_i32(vm, i, out);
}

bool mw_list_add(MwVM *vm, MwValue list_val, MwValue item) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, list_val);
  if (MW_UNLIKELY(mw_hdr_flags(list->hdr) == MW_LIST_FLAG_TYPED_PRIM)) {
    uint8_t kind = (uint8_t)((mw_hdr_aux24(list->hdr) >> 2u) & 0xFFu);
    uint32_t w = 0u;
    if (!tlist_pack_val(vm, kind, item, &w)) { return false; }
    return mw_tlist_add_u32(vm, list_val, w);
  }
  if (MW_LIKELY(list->count < list->capacity)) {
    MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
    mw_arr_vals(arr)[list->count++] = item;
    return true;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rl = mw_root_push(&rs, list_val);
  MwRoot ri = mw_root_push(&rs, item);
  if (!list_grow(vm, &rs, rl, list->count + 1u)) {
    mw_roots_leave(&rs);
    return false;
  }
  list = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rl));
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
  mw_arr_vals(arr)[list->count++] = mw_root_get(&rs, ri);
  mw_roots_leave(&rs);
  return true;
}

bool mw_list_get(MwVM *vm, MwValue list_val, int32_t index, MwValue *out) {
  const MwObjList *list = (const MwObjList *)mw_as_obj(vm, list_val);
  if (MW_UNLIKELY(mw_hdr_flags(list->hdr) == MW_LIST_FLAG_TYPED_PRIM)) {
    uint8_t kind = (uint8_t)((mw_hdr_aux24(list->hdr) >> 2u) & 0xFFu);
    uint32_t w = 0u;
    if (!mw_tlist_get_u32(vm, list_val, index, &w)) { return false; }
    return tlist_unpack_val(vm, kind, w, out);
  }
  int32_t cnt = (int32_t)list->count;
  if (index < 0) {
    index += cnt;
  }
  if (index < 0 || index >= cnt) {
    return false;
  }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, list->data);
  const MwValue *vals = (const MwValue *)(arr + 1);
  *out = vals[index];
  return true;
}

bool mw_list_set(MwVM *vm, MwValue list_val, int32_t index, MwValue item) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, list_val);
  if (MW_UNLIKELY(mw_hdr_flags(list->hdr) == MW_LIST_FLAG_TYPED_PRIM)) {
    uint8_t kind = (uint8_t)((mw_hdr_aux24(list->hdr) >> 2u) & 0xFFu);
    uint32_t w = 0u;
    if (!tlist_pack_val(vm, kind, item, &w)) { return false; }
    return mw_tlist_set_u32(vm, list_val, index, w);
  }
  int32_t cnt = (int32_t)list->count;
  if (index < 0) {
    index += cnt;
  }
  if (index < 0 || index >= cnt) {
    return false;
  }
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
  mw_arr_vals(arr)[index] = item;
  return true;
}

bool mw_list_insert(MwVM *vm, MwValue list_val, int32_t index, MwValue item) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, list_val);
  int32_t cnt = (int32_t)list->count;
  if (index < 0) {
    index += cnt + 1;
  }
  if (index < 0 || index > cnt) {
    return false;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rl = mw_root_push(&rs, list_val);
  MwRoot ri = mw_root_push(&rs, item);
  if (list->count >= list->capacity) {
    if (!list_grow(vm, &rs, rl, list->count + 1u)) {
      mw_roots_leave(&rs);
      return false;
    }
  }
  list = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rl));
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
  MwValue *vals = mw_arr_vals(arr);
  uint32_t idx = (uint32_t)index;
  if (idx < list->count) {
    memmove(&vals[idx + 1u], &vals[idx], (list->count - idx) * sizeof(MwValue));
  }
  vals[idx] = mw_root_get(&rs, ri);
  list->count++;
  mw_roots_leave(&rs);
  return true;
}

bool mw_list_remove_at(MwVM *vm, MwValue list_val, int32_t index, MwValue *out_removed) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, list_val);
  int32_t cnt = (int32_t)list->count;
  if (index < 0) {
    index += cnt;
  }
  if (index < 0 || index >= cnt) {
    return false;
  }
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
  MwValue *vals = mw_arr_vals(arr);
  uint32_t idx = (uint32_t)index;
  if (out_removed != NULL) {
    *out_removed = vals[idx];
  }
  list->count--;
  if (idx < list->count) {
    memmove(&vals[idx], &vals[idx + 1u], (list->count - idx) * sizeof(MwValue));
  }
  vals[list->count] = MW_VAL_NULL;
  return true;
}

/* --- Typed Homogeneous Primitive Lists (RAW_BYTES backing = 0 GC element scan!) --- */
bool mw_new_typed_list(MwVM *vm, uint8_t elem_shift, uint8_t prim_kind, uint32_t initial_cap,
                       MwValue *out) {
  MW_ASSERT(elem_shift <= 3u);
  MwRootScope rs = mw_roots_enter(vm);
  MwValue data = MW_VAL_NULL;
  if (initial_cap > 0u) {
    uint32_t byte_len = initial_cap << elem_shift;
    uint32_t boff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + byte_len);
    if (boff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjRawBytes *rb = (MwObjRawBytes *)(vm->heap_base + boff);
    rb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, byte_len);
    memset(mw_raw_data(rb), 0, byte_len);
    data = mw_ram_val(boff);
  }
  MwRoot rdata = mw_root_push(&rs, data);
  uint32_t loff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjList));
  if (loff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjList *list = (MwObjList *)(vm->heap_base + loff);
  uint32_t aux = ((uint32_t)prim_kind << 2u) | (uint32_t)elem_shift;
  list->hdr.word = mw_hdr_make(MW_OBJ_LIST, MW_LIST_FLAG_TYPED_PRIM, aux);
  list->data = mw_root_get(&rs, rdata);
  list->count = 0u;
  list->capacity = initial_cap;
  *out = mw_ram_val(loff);
  mw_roots_leave(&rs);
  return true;
}

bool mw_tlist_add_u32(MwVM *vm, MwValue list_val, uint32_t raw_word) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, list_val);
  uint32_t shift = mw_hdr_aux24(list->hdr) & 3u;
  if (list->count >= list->capacity) {
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rl = mw_root_push(&rs, list_val);
    uint32_t cap = list->capacity;
    uint32_t new_cap = (cap < 4u) ? 4u : ((cap < 16u) ? (cap * 2u) : (cap + (cap >> 1u)));
    uint32_t byte_len = new_cap << shift;
    uint32_t boff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + byte_len);
    if (boff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + boff);
    nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, byte_len);
    uint8_t *dst = mw_raw_data(nrb);
    list = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rl));
    if (list->count > 0u && mw_is_ram_obj(list->data)) {
      MwObjRawBytes *orb = (MwObjRawBytes *)mw_as_ram_ptr(vm, list->data);
      memcpy(dst, mw_raw_data(orb), (size_t)(list->count << shift));
    }
    list->data = mw_ram_val(boff);
    list->capacity = new_cap;
    mw_roots_leave(&rs);
  }
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, list->data);
  uint8_t *base = mw_raw_data(rb);
  uint32_t idx = list->count++;
  if (shift == 0u) {
    base[idx] = (uint8_t)(raw_word & 0xFFu);
  } else if (shift == 1u) {
    uint16_t v16 = (uint16_t)(raw_word & 0xFFFFu);
    memcpy(base + (idx << 1u), &v16, 2u);
  } else {
    memcpy(base + (idx << 2u), &raw_word, 4u);
  }
  return true;
}

bool mw_tlist_get_u32(const MwVM *vm, MwValue list_val, int32_t index, uint32_t *out_word) {
  const MwObjList *list = (const MwObjList *)mw_as_obj(vm, list_val);
  int32_t cnt = (int32_t)list->count;
  if (index < 0) {
    index += cnt;
  }
  if (index < 0 || index >= cnt) {
    return false;
  }
  uint32_t shift = mw_hdr_aux24(list->hdr) & 3u;
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, list->data);
  const uint8_t *base = mw_raw_data_const(rb);
  uint32_t idx = (uint32_t)index;
  if (shift == 0u) {
    *out_word = (uint32_t)base[idx];
  } else if (shift == 1u) {
    uint16_t v16;
    memcpy(&v16, base + (idx << 1u), 2u);
    *out_word = (uint32_t)v16;
  } else {
    uint32_t v32;
    memcpy(&v32, base + (idx << 2u), 4u);
    *out_word = v32;
  }
  return true;
}

bool mw_tlist_set_u32(MwVM *vm, MwValue list_val, int32_t index, uint32_t raw_word) {
  MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, list_val);
  int32_t cnt = (int32_t)list->count;
  if (index < 0) {
    index += cnt;
  }
  if (index < 0 || index >= cnt) {
    return false;
  }
  uint32_t shift = mw_hdr_aux24(list->hdr) & 3u;
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, list->data);
  uint8_t *base = mw_raw_data(rb);
  uint32_t idx = (uint32_t)index;
  if (shift == 0u) {
    base[idx] = (uint8_t)(raw_word & 0xFFu);
  } else if (shift == 1u) {
    uint16_t v16 = (uint16_t)(raw_word & 0xFFFFu);
    memcpy(base + (idx << 1u), &v16, 2u);
  } else {
    memcpy(base + (idx << 2u), &raw_word, 4u);
  }
  return true;
}

/* --- Zero-Tombstone Power-of-2 Map (Backward-Shift Deletion) --- */
static uint32_t next_pow2_min4(uint32_t n) {
  uint32_t p = 4u;
  while (p < n) {
    p <<= 1u;
  }
  return p;
}

static bool map_alloc_entries(MwVM *vm, uint32_t cap, MwValue *out) {
  uint32_t off =
      mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + cap * (uint32_t)sizeof(MwMapEntry));
  if (off == 0u) {
    return false;
  }
  MwObjArray *arr = (MwObjArray *)(vm->heap_base + off);
  arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_MAP_ENTRY, cap);
  MwMapEntry *entries = mw_arr_map_entries(arr);
  for (uint32_t i = 0u; i < cap; i++) {
    entries[i].key = MW_VAL_UNDEFINED;
    entries[i].value = MW_VAL_NULL;
  }
  *out = mw_ram_val(off);
  return true;
}

bool mw_new_map(MwVM *vm, uint32_t initial_cap, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwValue entries = MW_VAL_NULL;
  uint32_t cap = 0u;
  if (initial_cap > 0u) {
    cap = next_pow2_min4(initial_cap);
    if (!map_alloc_entries(vm, cap, &entries)) {
      mw_roots_leave(&rs);
      return false;
    }
  }
  MwRoot re = mw_root_push(&rs, entries);
  uint32_t moff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjMap));
  if (moff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjMap *m = (MwObjMap *)(vm->heap_base + moff);
  m->hdr.word = mw_hdr_make(MW_OBJ_MAP, MW_MAP_FLAG_UNTYPED, (cap > 0u) ? (cap - 1u) : 0u);
  m->entries = mw_root_get(&rs, re);
  m->count = 0u;
  *out = mw_ram_val(moff);
  mw_roots_leave(&rs);
  return true;
}

static bool map_resize(MwVM *vm, MwRootScope *rs, MwRoot rmap, uint32_t new_cap) {
  MwValue new_arr_val = MW_VAL_NULL;
  if (!map_alloc_entries(vm, new_cap, &new_arr_val)) {
    return false;
  }
  MwObjMap *map = (MwObjMap *)mw_as_ram_ptr(vm, mw_root_get(rs, rmap));
  MwObjArray *new_arr = (MwObjArray *)mw_as_ram_ptr(vm, new_arr_val);
  MwMapEntry *dst = mw_arr_map_entries(new_arr);
  uint32_t mask = new_cap - 1u;

  if (mw_is_ram_obj(map->entries)) {
    MwObjArray *old_arr = (MwObjArray *)mw_as_ram_ptr(vm, map->entries);
    uint32_t old_cap = mw_arr_cap(old_arr);
    MwMapEntry *src = mw_arr_map_entries(old_arr);
    for (uint32_t i = 0u; i < old_cap; i++) {
      if (!mw_is_undefined(src[i].key)) {
        uint32_t idx = mw_hash_value(vm, src[i].key) & mask;
        while (!mw_is_undefined(dst[idx].key)) {
          idx = (idx + 1u) & mask;
        }
        dst[idx] = src[i];
      }
    }
  }
  map->entries = new_arr_val;
  map->hdr.word = mw_hdr_make(MW_OBJ_MAP, mw_hdr_flags(map->hdr), mask);
  return true;
}

bool mw_map_get(const MwVM *vm, MwValue map_val, MwValue key, MwValue *out, bool *out_found) {
  const MwObjMap *map = (const MwObjMap *)mw_as_obj(vm, map_val);
  if (map->count == 0u || !mw_is_obj(map->entries)) {
    if (out != NULL) { *out = MW_VAL_NULL; }
    if (out_found != NULL) { *out_found = false; }
    return true;
  }
  uint32_t mask = mw_hdr_aux24(map->hdr);
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, map->entries);
  const MwMapEntry *entries = (const MwMapEntry *)(arr + 1);
  uint32_t idx = mw_hash_value(vm, key) & mask;

  for (;;) {
    MwValue k = entries[idx].key;
    if (mw_is_undefined(k)) {
      if (out != NULL) { *out = MW_VAL_NULL; }
      if (out_found != NULL) { *out_found = false; }
      return true;
    }
    if (mw_values_equal(vm, k, key)) {
      if (out != NULL) { *out = entries[idx].value; }
      if (out_found != NULL) { *out_found = true; }
      return true;
    }
    idx = (idx + 1u) & mask;
  }
}

bool mw_map_set(MwVM *vm, MwValue map_val, MwValue key, MwValue value) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rm = mw_root_push(&rs, map_val);
  MwRoot rk = mw_root_push(&rs, key);
  MwRoot rv = mw_root_push(&rs, value);

  MwObjMap *map = (MwObjMap *)mw_as_ram_ptr(vm, mw_root_get(&rs, rm));
  uint32_t cap = mw_is_ram_obj(map->entries) ? (mw_hdr_aux24(map->hdr) + 1u) : 0u;
  if (cap == 0u || (map->count + 1u) * 4u > cap * 3u) {
    uint32_t new_cap = (cap == 0u) ? 4u : (cap * 2u);
    if (!map_resize(vm, &rs, rm, new_cap)) {
      mw_roots_leave(&rs);
      return false;
    }
    map = (MwObjMap *)mw_as_ram_ptr(vm, mw_root_get(&rs, rm));
  }

  uint32_t mask = mw_hdr_aux24(map->hdr);
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, map->entries);
  MwMapEntry *entries = mw_arr_map_entries(arr);
  MwValue k_val = mw_root_get(&rs, rk);
  uint32_t idx = mw_hash_value(vm, k_val) & mask;

  for (;;) {
    MwValue cur = entries[idx].key;
    if (mw_is_undefined(cur)) {
      entries[idx].key = k_val;
      entries[idx].value = mw_root_get(&rs, rv);
      map->count++;
      mw_roots_leave(&rs);
      return true;
    }
    if (mw_values_equal(vm, cur, k_val)) {
      entries[idx].value = mw_root_get(&rs, rv);
      mw_roots_leave(&rs);
      return true;
    }
    idx = (idx + 1u) & mask;
  }
}

bool mw_map_remove(MwVM *vm, MwValue map_val, MwValue key, MwValue *out_removed, bool *out_found) {
  MwObjMap *map = (MwObjMap *)mw_as_ram_ptr(vm, map_val);
  if (map->count == 0u || !mw_is_ram_obj(map->entries)) {
    if (out_removed != NULL) { *out_removed = MW_VAL_NULL; }
    if (out_found != NULL) { *out_found = false; }
    return true;
  }
  uint32_t mask = mw_hdr_aux24(map->hdr);
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, map->entries);
  MwMapEntry *entries = mw_arr_map_entries(arr);
  uint32_t hole = mw_hash_value(vm, key) & mask;

  for (;;) {
    MwValue cur = entries[hole].key;
    if (mw_is_undefined(cur)) {
      if (out_removed != NULL) { *out_removed = MW_VAL_NULL; }
      if (out_found != NULL) { *out_found = false; }
      return true;
    }
    if (mw_values_equal(vm, cur, key)) {
      break;
    }
    hole = (hole + 1u) & mask;
  }

  if (out_removed != NULL) { *out_removed = entries[hole].value; }
  if (out_found != NULL) { *out_found = true; }
  map->count--;

  /* Backward-shift deletion (ZERO tombstones!) */
  uint32_t curr = (hole + 1u) & mask;
  while (!mw_is_undefined(entries[curr].key)) {
    uint32_t home = mw_hash_value(vm, entries[curr].key) & mask;
    if (((curr - home) & mask) >= ((curr - hole) & mask)) {
      entries[hole] = entries[curr];
      hole = curr;
    }
    curr = (curr + 1u) & mask;
  }
  entries[hole].key = MW_VAL_UNDEFINED;
  entries[hole].value = MW_VAL_NULL;
  return true;
}

/* ===========================================================================
 * Classes, Sorted Own-Method Tables, Global 512B MLC & Instances
 * =========================================================================== */

bool mw_class_table_ensure(MwVM *vm, uint16_t min_cap) {
  uint32_t old_cap = 0u;
  if (mw_is_ram_obj(vm->class_table)) {
    old_cap = mw_arr_cap((const MwObjArray *)mw_as_ram_ptr(vm, vm->class_table));
    if (old_cap >= min_cap) {
      return true;
    }
  }
  uint32_t new_cap = (old_cap < 32u) ? 32u : (old_cap * 2u);
  while (new_cap < min_cap) {
    new_cap *= 2u;
  }
  uint32_t off =
      mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + new_cap * (uint32_t)sizeof(MwValue));
  if (off == 0u) {
    return false;
  }
  MwObjArray *narr = (MwObjArray *)(vm->heap_base + off);
  narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, new_cap);
  MwValue *dst = mw_arr_vals(narr);
  if (old_cap > 0u && mw_is_ram_obj(vm->class_table)) {
    MwObjArray *oarr = (MwObjArray *)mw_as_ram_ptr(vm, vm->class_table);
    memcpy(dst, mw_arr_vals(oarr), old_cap * sizeof(MwValue));
  }
  for (uint32_t i = old_cap; i < new_cap; i++) {
    dst[i] = MW_VAL_NULL;
  }
  vm->class_table = mw_ram_val(off);
  return true;
}

bool mw_new_class(MwVM *vm, MwValue name, MwValue superclass, uint8_t own_fields,
                  uint32_t own_ref_bitmap, bool is_foreign, uint16_t *out_cid, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rname = mw_root_push(&rs, name);
  MwRoot rsuper = mw_root_push(&rs, superclass);

  uint16_t cid = (vm->class_count < MW_CLS_CORE_END) ? MW_CLS_CORE_END : vm->class_count;
  if (out_cid != NULL && *out_cid != 0xFFFFu) {
    cid = *out_cid;
  }
  if (!mw_class_table_ensure(vm, (uint16_t)(cid + 1u))) {
    mw_roots_leave(&rs);
    return false;
  }

  uint32_t coff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjClass));
  if (coff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }

  uint8_t field_base = 0u;
  uint32_t combined_bitmap = own_ref_bitmap;
  MwValue sup_val = mw_root_get(&rs, rsuper);
  if (mw_is_obj(sup_val)) {
    const MwObjClass *sup = (const MwObjClass *)mw_as_obj(vm, sup_val);
    field_base = mw_class_num_fields(sup);
    combined_bitmap = sup->ref_bitmap;
    if (field_base < 32u) {
      combined_bitmap |= (own_ref_bitmap << field_base);
    }
  }
  uint8_t total_fields = (uint8_t)(field_base + own_fields);

  uint8_t inst_flags = MW_INST_FLAG_ALL_REFS;
  if (total_fields == 0u || combined_bitmap == 0u) {
    inst_flags = (total_fields == 0u) ? MW_INST_FLAG_NO_REFS : MW_INST_FLAG_NO_REFS;
  } else if (total_fields <= 32u) {
    uint32_t all_mask = (total_fields == 32u) ? 0xFFFFFFFFu : ((1u << total_fields) - 1u);
    inst_flags = ((combined_bitmap & all_mask) == all_mask) ? MW_INST_FLAG_ALL_REFS
                                                            : MW_INST_FLAG_MIXED_REFS;
  } else {
    inst_flags = MW_INST_FLAG_MIXED_REFS;
  }

  MwObjClass *cls = (MwObjClass *)(vm->heap_base + coff);
  memset(cls, 0, sizeof(*cls));
  cls->hdr.word = mw_hdr_make(MW_OBJ_CLASS, is_foreign ? MW_CLASS_FLAG_FOREIGN : 0u,
                              ((uint32_t)total_fields << 16u) | (uint32_t)cid);
  cls->metaclass = MW_VAL_NULL;
  cls->superclass = sup_val;
  cls->name = mw_root_get(&rs, rname);
  cls->methods = MW_VAL_NULL;
  cls->attributes = MW_VAL_NULL;
  cls->ref_bitmap_ext = MW_VAL_NULL;
  cls->ref_bitmap = combined_bitmap;
  cls->method_count = 0u;
  cls->field_base = field_base;
  cls->inst_flags = inst_flags;

  MwValue cval = mw_ram_val(coff);
  MwObjArray *ct = (MwObjArray *)mw_as_ram_ptr(vm, vm->class_table);
  mw_arr_vals(ct)[cid] = cval;
  if (cid >= vm->class_count) {
    vm->class_count = (uint16_t)(cid + 1u);
  }
  if (out_cid != NULL) {
    *out_cid = cid;
  }
  *out = cval;
  mw_roots_leave(&rs);
  return true;
}

bool mw_class_bind_method(MwVM *vm, MwValue cls_val, MwMethodEntry entry) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rcls = mw_root_push(&rs, cls_val);
  /* Root RAM method payload across potential method-array growth! */
  MwRoot rpay = mw_root_push(&rs, MW_VAL_NULL);
  if ((entry.type == MW_METHOD_BLOCK_RAM || entry.type == MW_METHOD_CTOR_RAM) &&
      entry.payload >= MW_HEAP_MIN_OFF) {
    mw_root_set(&rs, rpay, mw_ram_val(entry.payload));
  }

  MwObjClass *cls = (MwObjClass *)mw_as_ram_ptr(vm, mw_root_get(&rs, rcls));
  uint32_t cap = mw_is_ram_obj(cls->methods)
                     ? mw_arr_cap((const MwObjArray *)mw_as_ram_ptr(vm, cls->methods))
                     : 0u;

  /* Check if symbol already exists (overwrite in place, 0 allocs) */
  if (cls->method_count > 0u && mw_is_ram_obj(cls->methods)) {
    MwMethodEntry *ms = mw_arr_methods((MwObjArray *)mw_as_ram_ptr(vm, cls->methods));
    uint32_t lo = 0u, hi = cls->method_count;
    while (lo < hi) {
      uint32_t mid = lo + ((hi - lo) >> 1u);
      if (ms[mid].symbol < entry.symbol) {
        lo = mid + 1u;
      } else {
        hi = mid;
      }
    }
    if (lo < cls->method_count && ms[lo].symbol == entry.symbol) {
      ms[lo] = entry;
      if (vm->mlc != NULL) {
        memset(vm->mlc, 0, (size_t)MW_MLC_SIZE * sizeof(MwMlcEntry));
      }
      mw_roots_leave(&rs);
      return true;
    }
  }

  /* Grow sorted own-method table if full (1.5x growth minimizes MCU SRAM slack) */
  if (cls->method_count >= cap) {
    uint32_t new_cap = (cap < 4u) ? 4u : (cap + (cap >> 1u));
    uint32_t aoff = mw_alloc_raw(
        vm, (uint32_t)sizeof(MwObjArray) + new_cap * (uint32_t)sizeof(MwMethodEntry));
    if (aoff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjArray *narr = (MwObjArray *)(vm->heap_base + aoff);
    narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_METHOD_ENTRY, new_cap);
    MwMethodEntry *dst = mw_arr_methods(narr);
    memset(dst, 0, new_cap * sizeof(MwMethodEntry));

    cls = (MwObjClass *)mw_as_ram_ptr(vm, mw_root_get(&rs, rcls));
    if (cls->method_count > 0u && mw_is_ram_obj(cls->methods)) {
      MwMethodEntry *src = mw_arr_methods((MwObjArray *)mw_as_ram_ptr(vm, cls->methods));
      memcpy(dst, src, cls->method_count * sizeof(MwMethodEntry));
    }
    cls->methods = mw_ram_val(aoff);
  }

  /* Refresh entry.payload in case GC moved it */
  if (mw_is_ram_obj(mw_root_get(&rs, rpay))) {
    entry.payload = mw_as_ram_off(mw_root_get(&rs, rpay));
  }

  /* Binary search insertion point to keep sorted by symbol ascending */
  MwMethodEntry *ms = mw_arr_methods((MwObjArray *)mw_as_ram_ptr(vm, cls->methods));
  uint32_t lo = 0u, hi = cls->method_count;
  while (lo < hi) {
    uint32_t mid = lo + ((hi - lo) >> 1u);
    if (ms[mid].symbol < entry.symbol) {
      lo = mid + 1u;
    } else {
      hi = mid;
    }
  }
  if (lo < cls->method_count) {
    memmove(&ms[lo + 1u], &ms[lo], (cls->method_count - lo) * sizeof(MwMethodEntry));
  }
  ms[lo] = entry;
  cls->method_count++;

  if (vm->mlc != NULL) {
    memset(vm->mlc, 0, (size_t)MW_MLC_SIZE * sizeof(MwMlcEntry));
  }
  mw_roots_leave(&rs);
  return true;
}

bool mw_class_lookup_method(MwVM *vm, uint16_t class_id, uint16_t sym_id, MwMethodEntry *out) {
  if (!mw_is_obj(vm->class_table)) {
    return false;
  }
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  if (class_id >= mw_arr_cap(ct)) {
    return false;
  }
  MwValue cur_val = ((const MwValue *)(ct + 1))[class_id];

  while (mw_is_obj(cur_val)) {
    const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, cur_val);
    if (cls->method_count > 0u && mw_is_obj(cls->methods)) {
      const MwObjArray *marr = (const MwObjArray *)mw_as_obj(vm, cls->methods);
      const MwMethodEntry *ms = (const MwMethodEntry *)(marr + 1);
      uint32_t lo = 0u, hi = cls->method_count;
      while (lo < hi) {
        uint32_t mid = lo + ((hi - lo) >> 1u);
        if (ms[mid].symbol < sym_id) {
          lo = mid + 1u;
        } else if (ms[mid].symbol > sym_id) {
          hi = mid;
        } else {
          *out = ms[mid];
          return true;
        }
      }
    }
    cur_val = cls->superclass;
  }
  return false;
}

bool mw_new_instance(MwVM *vm, uint16_t class_id, MwValue *out) {
  MW_ASSERT(mw_is_obj(vm->class_table));
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  MW_ASSERT(class_id < mw_arr_cap(ct));
  MwValue cv = ((const MwValue *)(ct + 1))[class_id];
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, cv);

  uint8_t nf = mw_class_num_fields(cls);
  uint8_t iflags = cls->inst_flags;
  uint32_t ref_bm = cls->ref_bitmap;

  uint32_t sz = (uint32_t)sizeof(MwObjInstance) + (uint32_t)nf * (uint32_t)sizeof(MwReg);
  uint32_t off = mw_alloc_raw(vm, sz);
  if (off == 0u) {
    return false;
  }
  MwObjInstance *inst = (MwObjInstance *)(vm->heap_base + off);
  inst->hdr.word = mw_hdr_make(MW_OBJ_INSTANCE, iflags, ((uint32_t)nf << 16u) | (uint32_t)class_id);
  MwReg *fields = mw_inst_fields(inst);
#if MW_VALUE_BITS == 32
  if (nf > 0u) {
    memset(fields, 0, (size_t)nf * sizeof(MwReg));
  }
  MW_UNUSED(ref_bm);
#else
  for (uint32_t i = 0u; i < nf; i++) {
    if (iflags == MW_INST_FLAG_ALL_REFS ||
        (iflags == MW_INST_FLAG_MIXED_REFS && i < 32u && ((ref_bm & (1u << i)) != 0u))) {
      fields[i].val = MW_VAL_NULL;
    } else {
      fields[i].u32 = 0u;
    }
  }
#endif
  *out = mw_ram_val(off);
  return true;
}

/* ===========================================================================
 * Functions, Closures, Upvalues, Fibers, Modules & Symbols
 * =========================================================================== */

bool mw_new_fn(MwVM *vm, MwValue module, const uint32_t *code, uint32_t code_words,
               const MwValue *consts, uint32_t const_count, uint8_t arity, uint8_t num_upvalues,
               uint8_t num_raw_regs, uint8_t max_regs, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rmod = mw_root_push(&rs, module);

  /* Copy bytecode into MW_OBJ_RAW_BYTES */
  uint32_t code_bytes = code_words * 4u;
  uint32_t coff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + code_bytes);
  if (coff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjRawBytes *crb = (MwObjRawBytes *)(vm->heap_base + coff);
  crb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, code_bytes);
  if (code_bytes > 0u && code != NULL) {
    memcpy(mw_raw_data(crb), code, code_bytes);
  }
  MwRoot rcode = mw_root_push(&rs, mw_ram_val(coff));

  /* Copy constants into MW_OBJ_ARRAY(VAL) (rooting caller constants in case GC fires?
   * Caller must pass ROM/immediate or already-rooted constants — allocate array first!) */
  MwValue k_val = MW_VAL_NULL;
  if (const_count > 0u) {
    uint32_t koff = mw_alloc_raw(
        vm, (uint32_t)sizeof(MwObjArray) + const_count * (uint32_t)sizeof(MwValue));
    if (koff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjArray *karr = (MwObjArray *)(vm->heap_base + koff);
    karr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, const_count);
    MwValue *dst = mw_arr_vals(karr);
    if (consts != NULL) {
      memcpy(dst, consts, const_count * sizeof(MwValue));
    } else {
      for (uint32_t i = 0u; i < const_count; i++) {
        dst[i] = MW_VAL_NULL;
      }
    }
    k_val = mw_ram_val(koff);
  }
  MwRoot rk = mw_root_push(&rs, k_val);

  uint32_t foff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjFn));
  if (foff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjFn *fn = (MwObjFn *)(vm->heap_base + foff);
  memset(fn, 0, sizeof(*fn));
  fn->hdr.word = mw_hdr_make(MW_OBJ_FN, (num_raw_regs > 0u) ? MW_FN_FLAG_TYPED : 0u, 0u);
  fn->module = mw_root_get(&rs, rmod);
  fn->code = mw_root_get(&rs, rcode);
  fn->constants = mw_root_get(&rs, rk);
  fn->debug_name = MW_VAL_NULL;
  fn->debug_lines = MW_VAL_NULL;
  fn->arity = arity;
  fn->num_upvalues = num_upvalues;
  fn->num_raw_regs = num_raw_regs;
  fn->max_regs = (max_regs < 1u) ? 1u : max_regs;
  *out = mw_ram_val(foff);
  mw_roots_leave(&rs);
  return true;
}

bool mw_new_closure(MwVM *vm, MwValue fn_val, uint16_t owner_class_id, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rfn = mw_root_push(&rs, fn_val);
  const MwObjFn *fn = (const MwObjFn *)mw_as_obj(vm, fn_val);
  uint8_t nup = fn->num_upvalues;

  uint32_t sz = (uint32_t)sizeof(MwObjClosure) + (uint32_t)nup * (uint32_t)sizeof(MwValue);
  uint32_t off = mw_alloc_raw(vm, sz);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  uint32_t fb_flag = 0u;
  if (owner_class_id != 0u && mw_is_obj(vm->class_table)) {
    const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
    if (owner_class_id < mw_arr_cap(ct)) {
      MwValue cv = ((const MwValue *)(ct + 1))[owner_class_id];
      if (mw_is_obj(cv) && ((const MwObjClass *)mw_as_obj(vm, cv))->field_base != 0u) {
        fb_flag = 1u;
      }
    }
  }
  MwObjClosure *cl = (MwObjClosure *)(vm->heap_base + off);
  cl->hdr.word =
      mw_hdr_make(MW_OBJ_CLOSURE, fb_flag, ((uint32_t)owner_class_id << 8u) | (uint32_t)nup);
  cl->fn = mw_root_get(&rs, rfn);
  MwValue *ups = mw_closure_upvalues(cl);
  for (uint32_t i = 0u; i < nup; i++) {
    ups[i] = MW_VAL_NULL;
  }
  *out = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

bool mw_new_upvalue(MwVM *vm, MwValue fiber_val, uint32_t slot_idx, bool is_raw,
                    uint8_t raw_words, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rfib = mw_root_push(&rs, fiber_val);

  uint32_t sz = (uint32_t)sizeof(MwObjUpvalue);
  uint32_t flags = 0u;
  uint32_t aux = slot_idx & 0x00FFFFFFu;
  if (is_raw) {
    flags = MW_UV_FLAG_RAW;
    aux = ((uint32_t)raw_words << 16u) | (slot_idx & 0xFFFFu);
    uint32_t inline_wc = (2u * (uint32_t)sizeof(MwValue)) / 4u;
    if (raw_words > inline_wc) {
      sz += ((uint32_t)raw_words - inline_wc) * 4u;
    }
  }
  uint32_t off = mw_alloc_raw(vm, sz);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjUpvalue *uv = (MwObjUpvalue *)(vm->heap_base + off);
  memset(uv, 0, sz);
  uv->hdr.word = mw_hdr_make(MW_OBJ_UPVALUE, flags, aux);
  uv->val_or_fiber = mw_root_get(&rs, rfib);
  uv->next = MW_VAL_NULL;
  *out = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

bool mw_new_fiber(MwVM *vm, MwValue callee, uint32_t initial_regs, uint32_t initial_frames,
                  MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rcal = mw_root_push(&rs, callee);

  if (initial_regs < 32u) { initial_regs = 32u; }
  if (initial_frames < 8u) { initial_frames = 8u; }

  uint32_t reg_bytes = initial_regs * (uint32_t)sizeof(MwReg);
  uint32_t roff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + reg_bytes);
  if (roff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjRawBytes *rrb = (MwObjRawBytes *)(vm->heap_base + roff);
  rrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, reg_bytes);
  MwReg *regs = (MwReg *)mw_raw_data(rrb);
  for (uint32_t i = 0u; i < initial_regs; i++) {
    regs[i].val = MW_VAL_NULL;
  }
  MwRoot rregs = mw_root_push(&rs, mw_ram_val(roff));

  uint32_t fr_off = mw_alloc_raw(
      vm, (uint32_t)sizeof(MwObjArray) + initial_frames * (uint32_t)sizeof(MwCallFrame));
  if (fr_off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjArray *farr = (MwObjArray *)(vm->heap_base + fr_off);
  farr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_CALL_FRAME, initial_frames);
  memset(mw_arr_frames(farr), 0, initial_frames * sizeof(MwCallFrame));
  MwRoot rframes = mw_root_push(&rs, mw_ram_val(fr_off));

  uint32_t foff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjFiber));
  if (foff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjFiber *fib = (MwObjFiber *)(vm->heap_base + foff);
  memset(fib, 0, sizeof(*fib));
  fib->hdr.word = mw_hdr_make(MW_OBJ_FIBER, MW_FIBER_STATE_ROOT, 0u);
  fib->caller = MW_VAL_NULL;
  fib->exec.regs = mw_root_get(&rs, rregs);
  fib->exec.frames = mw_root_get(&rs, rframes);
  fib->exec.open_upvalues = MW_VAL_NULL;
  fib->exec.error = MW_VAL_NULL;

  MwValue cal = mw_root_get(&rs, rcal);
  if (mw_is_obj(cal)) {
    farr = (MwObjArray *)mw_as_ram_ptr(vm, fib->exec.frames);
    MwCallFrame *cf = &mw_arr_frames(farr)[0];
    cf->callee = cal;
    cf->pc_off = 0u;
    cf->reg_base = 0u;
    cf->owner_class_id = 0u;
    cf->ret_reg = 0xFFu;
    cf->field_base = 0u;
    fib->exec.frame_count = 1u;
  }

  *out = mw_ram_val(foff);
  mw_roots_leave(&rs);
  return true;
}

bool mw_new_module(MwVM *vm, MwValue name, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rname = mw_root_push(&rs, name);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjModule));
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjModule *m = (MwObjModule *)(vm->heap_base + off);
  m->hdr.word = mw_hdr_make(MW_OBJ_MODULE, 0u, 0u);
  m->name = mw_root_get(&rs, rname);
  m->variables = MW_VAL_NULL;
  m->var_names = MW_VAL_NULL;
  m->var_count = 0u;
  *out = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

bool mw_new_foreign(MwVM *vm, uint16_t class_id, uint32_t data_size, MwValue *out) {
  uint32_t total = (uint32_t)sizeof(MwObjForeign) + data_size;
  uint32_t off = mw_alloc_raw(vm, total);
  if (off == 0u) {
    return false;
  }
  MwObjForeign *f = (MwObjForeign *)(vm->heap_base + off);
  f->hdr.word = mw_hdr_make(MW_OBJ_FOREIGN, 0u, (uint32_t)class_id);
  f->size = data_size;
  if (data_size > 0u) {
    memset(mw_foreign_data(f), 0, data_size);
  }
  *out = mw_ram_val(off);
  return true;
}

bool mw_new_bytebuf(MwVM *vm, uint32_t byte_len, MwValue *out) {
  MwRootScope rs = mw_roots_enter(vm);
  MwValue backing = MW_VAL_NULL;
  if (byte_len > 0u) {
    uint32_t boff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + byte_len);
    if (boff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjRawBytes *rb = (MwObjRawBytes *)(vm->heap_base + boff);
    rb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, byte_len);
    memset(mw_raw_data(rb), 0, byte_len);
    backing = mw_ram_val(boff);
  }
  MwRoot rback = mw_root_push(&rs, backing);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjByteBuf));
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjByteBuf *bb = (MwObjByteBuf *)(vm->heap_base + off);
  bb->hdr.word = mw_hdr_make(MW_OBJ_BYTEBUF, MW_BB_MODE_OWNED, 0u);
  bb->backing = mw_root_get(&rs, rback);
  bb->ext_ptr = NULL;
  bb->offset = 0u;
  bb->length = byte_len;
  *out = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

bool mw_intern_symbol(MwVM *vm, const uint8_t *name, size_t len, uint16_t *out_sym) {
  /* Scan existing dynamic symbols */
  if (mw_is_ram_obj(vm->method_names)) {
    const MwObjArray *arr = (const MwObjArray *)mw_as_ram_ptr(vm, vm->method_names);
    const MwValue *vals = (const MwValue *)(arr + 1);
    uint8_t scratch[4];
    for (uint32_t i = 0u; i < vm->method_count; i++) {
      if (mw_is_string(vm, vals[i])) {
        MwStrSlice sl = mw_str_view(vm, vals[i], scratch);
        if (sl.len == len && (len == 0u || memcmp(sl.ptr, name, len) == 0)) {
          *out_sym = (uint16_t)(MW_SYM_CORE_BASE + i);
          return true;
        }
      }
    }
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwValue s_val = MW_VAL_NULL;
  if (!mw_make_string(vm, name, len, &s_val)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rstr = mw_root_push(&rs, s_val);

  uint32_t cap = mw_is_ram_obj(vm->method_names)
                     ? mw_arr_cap((const MwObjArray *)mw_as_ram_ptr(vm, vm->method_names))
                     : 0u;
  if (vm->method_count >= cap) {
    uint32_t new_cap = (cap < 16u) ? 16u : (cap * 2u);
    uint32_t off =
        mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + new_cap * (uint32_t)sizeof(MwValue));
    if (off == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjArray *narr = (MwObjArray *)(vm->heap_base + off);
    narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, new_cap);
    MwValue *dst = mw_arr_vals(narr);
    if (vm->method_count > 0u && mw_is_ram_obj(vm->method_names)) {
      MwObjArray *oarr = (MwObjArray *)mw_as_ram_ptr(vm, vm->method_names);
      memcpy(dst, mw_arr_vals(oarr), vm->method_count * sizeof(MwValue));
    }
    for (uint32_t i = vm->method_count; i < new_cap; i++) {
      dst[i] = MW_VAL_NULL;
    }
    vm->method_names = mw_ram_val(off);
  }

  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, vm->method_names);
  uint32_t idx = vm->method_count++;
  mw_arr_vals(arr)[idx] = mw_root_get(&rs, rstr);
  *out_sym = (uint16_t)(MW_SYM_CORE_BASE + idx);
  mw_roots_leave(&rs);
  return true;
}
