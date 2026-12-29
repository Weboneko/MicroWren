#include "core/mw_core_ext.h"
#include "core/mw_fiber.h"
#if MW_OPT_META
#include "compiler/mw_compiler.h"
#endif

/* ===========================================================================
 * 1. Freestanding Error, Validation & Range Helpers (Zero <stdio.h>/<stdlib.h>)
 * =========================================================================== */

static bool ext_error(MwVM *vm, const char *msg) {
  MwValue err = MW_VAL_NULL;
  if (mw_make_cstring(vm, msg, &err)) {
    mw_vm_exec(vm)->error = err;
  }
  return false;
}

static bool ext_error_sfx(MwVM *vm, const char *prefix, const char *suffix) {
  char buf[96];
  size_t plen = strlen(prefix);
  size_t slen = strlen(suffix);
  if (plen + slen >= sizeof(buf)) {
    return ext_error(vm, suffix);
  }
  memcpy(buf, prefix, plen);
  memcpy(buf + plen, suffix, slen + 1u);
  return ext_error(vm, buf);
}

static bool ext_validate_num(MwVM *vm, MwValue v, const char *name) {
  if (mw_is_num(vm, v)) {
    return true;
  }
  return ext_error_sfx(vm, name, " must be a number.");
}

static bool ext_is_int_val(const MwVM *vm, MwValue v) {
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return true;
  }
#if !MW_OPT_FLOAT64
  if (mw_is_obj(v)) {
    const MwObj *o = mw_as_obj(vm, v);
    if (mw_hdr_type(o->hdr) == MW_OBJ_NUM) {
      uint32_t fl = mw_hdr_flags(o->hdr);
      if (fl == MW_NUM_FLAG_UINT32 || fl == MW_NUM_FLAG_INT32) {
        return true;
      }
    }
  }
#endif
#endif
  if (!mw_is_num(vm, v)) {
    return false;
  }
  MwFloat d = mw_as_num(vm, v);
  return !isnan(d) && !isinf(d) && (mw_trunc(d) == d);
}

static bool ext_validate_int_float(MwVM *vm, MwFloat d, const char *name) {
  if (!isnan(d) && !isinf(d) && (mw_trunc(d) == d)) {
    return true;
  }
  return ext_error_sfx(vm, name, " must be an integer.");
}

static bool ext_validate_int(MwVM *vm, MwValue v, const char *name) {
  if (!ext_validate_num(vm, v, name)) {
    return false;
  }
  if (ext_is_int_val(vm, v)) {
    return true;
  }
  return ext_error_sfx(vm, name, " must be an integer.");
}

static bool ext_validate_string(MwVM *vm, MwValue v, const char *name) {
  if (mw_is_string(vm, v)) {
    return true;
  }
  return ext_error_sfx(vm, name, " must be a string.");
}

static bool ext_validate_key(MwVM *vm, MwValue v) {
  if (mw_map_is_valid_key(vm, v)) {
    return true;
  }
  return ext_error(vm, "Key must be a value type.");
}

static bool ext_validate_index_float(MwVM *vm, uint32_t count, MwFloat d, const char *name,
                                     uint32_t *out_idx) {
  if (!ext_validate_int_float(vm, d, name)) {
    return false;
  }
  if (d < MW_F(0.0)) {
    d = (MwFloat)count + d;
  }
  if (d >= MW_F(0.0) && d < (MwFloat)count) {
    *out_idx = (uint32_t)d;
    return true;
  }
  return ext_error_sfx(vm, name, " out of bounds.");
}

static bool ext_validate_index(MwVM *vm, MwValue v, uint32_t count, const char *name,
                               uint32_t *out_idx) {
  if (!ext_validate_num(vm, v, name)) {
    return false;
  }
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    int32_t idx = mw_as_int31(v);
    if (idx < 0) {
      int64_t adj = (int64_t)count + (int64_t)idx;
      if (adj < 0 || adj >= (int64_t)count) {
        return ext_error_sfx(vm, name, " out of bounds.");
      }
      *out_idx = (uint32_t)adj;
      return true;
    }
    if ((uint32_t)idx >= count) {
      return ext_error_sfx(vm, name, " out of bounds.");
    }
    *out_idx = (uint32_t)idx;
    return true;
  }
#endif
  return ext_validate_index_float(vm, count, mw_as_num(vm, v), name, out_idx);
}

static bool ext_calculate_range(MwVM *vm, const MwObjRange *range, uint32_t *io_length,
                                int32_t *out_step, uint32_t *out_start) {
  *out_step = 0;
  MwFloat rfrom = mw_as_num(vm, range->from);
  MwFloat rto = mw_as_num(vm, range->to);
  bool is_incl = (mw_hdr_flags(range->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
  uint32_t len = *io_length;

  /* Edge case: empty range at the end of a sequence (e.g. list[0..-1], list[0...list.count]). */
  if (rfrom == (MwFloat)len && rto == (is_incl ? MW_F(-1.0) : (MwFloat)len)) {
    *io_length = 0u;
    *out_start = 0u;
    return true;
  }

  uint32_t from = 0u;
  if (!ext_validate_index_float(vm, len, rfrom, "Range start", &from)) {
    return false;
  }

  if (!ext_validate_int_float(vm, rto, "Range end")) {
    return false;
  }

  if (rto < MW_F(0.0)) {
    rto = (MwFloat)len + rto;
  }

  if (!is_incl) {
    if (rto == (MwFloat)from) {
      *io_length = 0u;
      *out_start = from;
      return true;
    }
    rto += (rto >= (MwFloat)from) ? MW_F(-1.0) : MW_F(1.0);
  }

  if (rto < MW_F(0.0) || rto >= (MwFloat)len) {
    return ext_error(vm, "Range end out of bounds.");
  }

  uint32_t to = (uint32_t)rto;
  *io_length = (from <= to ? (to - from) : (from - to)) + 1u;
  *out_step = (from < to) ? 1 : -1;
  *out_start = from;
  return true;
}

static size_t ext_format_num(const MwVM *vm, MwValue v, char buf[32]) {
#if MW_VALUE_BITS == 32
  if (mw_is_int31(v)) {
    return mw_i32_to_str(mw_as_int31(v), buf);
  }
#if !MW_OPT_FLOAT64
  if (mw_is_obj(v)) {
    const MwObjNum *n = (const MwObjNum *)mw_as_obj(vm, v);
    uint32_t fl = mw_hdr_flags(n->hdr);
    if (fl == MW_NUM_FLAG_UINT32) {
      return mw_u32_to_str(mw_obj_num_get_u32(n), buf);
    }
    if (fl == MW_NUM_FLAG_INT32) {
      return mw_i32_to_str(mw_obj_num_get_i32(n), buf);
    }
  }
#endif
#endif
  return mw_float_to_str(mw_as_num(vm, v), buf);
}

static bool ext_list_elem_val(MwVM *vm, MwValue list_val, uint32_t idx, MwValue *out) {
  const MwObjList *list = (const MwObjList *)mw_as_obj(vm, list_val);
  uint32_t fl = mw_hdr_flags(list->hdr);
  if (fl == MW_LIST_FLAG_UNTYPED) {
    const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, list->data);
    *out = ((const MwValue *)(arr + 1))[idx];
    return true;
  }
  if (fl == MW_LIST_FLAG_TYPED_PRIM) {
    uint32_t raw_w = 0u;
    if (!mw_tlist_get_u32(vm, list_val, (int32_t)idx, &raw_w)) {
      return false;
    }
    uint32_t kind = (mw_hdr_aux24(list->hdr) >> 2u) & 0xFFu;
    if (kind == MW_RAW_I32) {
      int32_t si;
      memcpy(&si, &raw_w, sizeof(si));
      return mw_make_i32(vm, si, out);
    }
    if (kind == MW_RAW_F32) {
      float fv;
      memcpy(&fv, &raw_w, sizeof(fv));
      return mw_make_num(vm, (MwFloat)fv, out);
    }
    if (kind == MW_RAW_BOOL) {
      *out = mw_bool_val(raw_w != 0u);
      return true;
    }
    return mw_make_u32(vm, raw_w, out);
  }
  *out = MW_VAL_NULL;
  return true;
}

/* ===========================================================================
 * 2. GC-Safe Heap-Backed String Builder & Rich C Value Formatter
 * =========================================================================== */

typedef struct {
  MwRootScope *rs;
  MwRoot       rbuf;
  uint32_t     len;
  uint32_t     cap;
} MwStrBuf;

static void sb_init(MwRootScope *rs, MwStrBuf *sb) {
  sb->rs = rs;
  sb->rbuf = mw_root_push(rs, MW_VAL_NULL);
  sb->len = 0u;
  sb->cap = 0u;
}

static bool sb_reserve(MwVM *vm, MwStrBuf *sb, uint32_t extra) {
  if (extra > 0x00FFFFFFu || sb->len > 0x00FFFFFFu - extra) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t need = sb->len + extra;
  if (need <= sb->cap) {
    return true;
  }
  uint32_t new_cap = (sb->cap < 32u) ? 32u : sb->cap;
  while (new_cap < need) {
    if (new_cap > (0x00FFFFFFu >> 1u)) {
      new_cap = 0x00FFFFFFu;
      break;
    }
    new_cap *= 2u;
  }
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + new_cap);
  if (off == 0u) {
    return false;
  }
  MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
  nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, new_cap);
  if (sb->len > 0u) {
    MwValue old_v = mw_root_get(sb->rs, sb->rbuf);
    const MwObjRawBytes *orb = (const MwObjRawBytes *)mw_as_ram_ptr(vm, old_v);
    memcpy(mw_raw_data(nrb), mw_raw_data_const(orb), (size_t)sb->len);
  }
  mw_root_set(sb->rs, sb->rbuf, mw_ram_val(off));
  sb->cap = new_cap;
  return true;
}

/* Append non-GC-heap bytes (stack / static literals). */
static bool sb_append_mem(MwVM *vm, MwStrBuf *sb, const uint8_t *data, uint32_t n) {
  if (n == 0u) {
    return true;
  }
  if (!sb_reserve(vm, sb, n)) {
    return false;
  }
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(sb->rs, sb->rbuf));
  memcpy(mw_raw_data(rb) + sb->len, data, (size_t)n);
  sb->len += n;
  return true;
}

static bool sb_append_cstr(MwVM *vm, MwStrBuf *sb, const char *s) {
  return sb_append_mem(vm, sb, (const uint8_t *)s, (uint32_t)strlen(s));
}

/* GC-safe append of a Wren String MwValue (roots value before growing buffer). */
static bool sb_append_str_val(MwVM *vm, MwStrBuf *sb, MwValue str_val) {
  uint8_t scratch[4];
  MwStrSlice sl = mw_str_view(vm, str_val, scratch);
  if (sl.len == 0u) {
    return true;
  }
  MwRootScope inner = mw_roots_enter(vm);
  MwRoot rstr = mw_root_push(&inner, str_val);
  if (!sb_reserve(vm, sb, sl.len)) {
    mw_roots_leave(&inner);
    return false;
  }
  sl = mw_str_view(vm, mw_root_get(&inner, rstr), scratch);
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(sb->rs, sb->rbuf));
  memcpy(mw_raw_data(rb) + sb->len, sl.ptr, (size_t)sl.len);
  sb->len += sl.len;
  mw_roots_leave(&inner);
  return true;
}

static bool sb_to_string(MwVM *vm, const MwStrBuf *sb, MwValue *out) {
  if (sb->len == 0u) {
    return mw_make_string(vm, (const uint8_t *)"", 0u, out);
  }
  if (sb->len <= 3u) {
    uint8_t tmp[4];
    const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(sb->rs, sb->rbuf));
    memcpy(tmp, mw_raw_data_const(rb), (size_t)sb->len);
    return mw_make_string(vm, tmp, (size_t)sb->len, out);
  }
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + sb->len + 1u);
  if (off == 0u) {
    return false;
  }
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(sb->rs, sb->rbuf));
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  memcpy(dst, mw_raw_data_const(rb), (size_t)sb->len);
  dst[sb->len] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)sb->len, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, sb->len);
  str->hash = hash;
  *out = mw_ram_val(off);
  return true;
}

static bool sb_append_value(MwVM *vm, MwStrBuf *sb, MwValue v, uint32_t depth) {
  if (mw_is_null(v)) {
    return sb_append_cstr(vm, sb, "null");
  }
  if (mw_is_bool(v)) {
    return sb_append_cstr(vm, sb, mw_as_bool(v) ? "true" : "false");
  }
  if (mw_is_num(vm, v)) {
    char num_buf[32];
    size_t n = ext_format_num(vm, v, num_buf);
    return sb_append_mem(vm, sb, (const uint8_t *)num_buf, (uint32_t)n);
  }
  if (mw_is_string(vm, v)) {
    return sb_append_str_val(vm, sb, v);
  }
  if (!mw_is_obj(v)) {
    return sb_append_cstr(vm, sb, "<object>");
  }

  const MwObj *o = mw_as_obj(vm, v);
  MwObjType t = mw_hdr_type(o->hdr);

  if (t == MW_OBJ_CLASS) {
    const MwObjClass *cls = (const MwObjClass *)o;
    return sb_append_str_val(vm, sb, cls->name);
  }
  if (t == MW_OBJ_FN || t == MW_OBJ_CLOSURE) {
    return sb_append_cstr(vm, sb, "<fn>");
  }
  if (t == MW_OBJ_RANGE) {
    const MwObjRange *r = (const MwObjRange *)o;
    char fb[32], tb[32];
    size_t fl = ext_format_num(vm, r->from, fb);
    size_t tl = ext_format_num(vm, r->to, tb);
    bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
    if (!sb_append_mem(vm, sb, (const uint8_t *)fb, (uint32_t)fl)) { return false; }
    if (!sb_append_cstr(vm, sb, incl ? ".." : "...")) { return false; }
    return sb_append_mem(vm, sb, (const uint8_t *)tb, (uint32_t)tl);
  }
  if (t == MW_OBJ_LIST) {
    if (depth >= 8u || vm->temp_root_top + 4u >= MW_MAX_TEMP_ROOTS) {
      return sb_append_cstr(vm, sb, "[...]");
    }
    MwRootScope inner = mw_roots_enter(vm);
    MwRoot rlist = mw_root_push(&inner, v);
    if (!sb_append_cstr(vm, sb, "[")) {
      mw_roots_leave(&inner);
      return false;
    }
    uint32_t cnt = ((const MwObjList *)mw_as_obj(vm, mw_root_get(&inner, rlist)))->count;
    for (uint32_t i = 0u; i < cnt; i++) {
      if (i > 0u && !sb_append_cstr(vm, sb, ", ")) {
        mw_roots_leave(&inner);
        return false;
      }
      MwValue elem = MW_VAL_NULL;
      if (!ext_list_elem_val(vm, mw_root_get(&inner, rlist), i, &elem)) {
        mw_roots_leave(&inner);
        return false;
      }
      if (!sb_append_value(vm, sb, elem, depth + 1u)) {
        mw_roots_leave(&inner);
        return false;
      }
    }
    bool ok = sb_append_cstr(vm, sb, "]");
    mw_roots_leave(&inner);
    return ok;
  }
  if (t == MW_OBJ_MAP) {
    if (depth >= 8u || vm->temp_root_top + 5u >= MW_MAX_TEMP_ROOTS) {
      return sb_append_cstr(vm, sb, "{...}");
    }
    MwRootScope inner = mw_roots_enter(vm);
    MwRoot rmap = mw_root_push(&inner, v);
    MwRoot rval = mw_root_push(&inner, MW_VAL_NULL);
    if (!sb_append_cstr(vm, sb, "{")) {
      mw_roots_leave(&inner);
      return false;
    }
    const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, mw_root_get(&inner, rmap));
    uint32_t cap = mw_is_obj(m->entries)
                       ? mw_arr_cap((const MwObjArray *)mw_as_obj(vm, m->entries))
                       : 0u;
    bool first = true;
    for (uint32_t i = 0u; i < cap; i++) {
      m = (const MwObjMap *)mw_as_obj(vm, mw_root_get(&inner, rmap));
      if (!mw_is_obj(m->entries)) {
        break;
      }
      const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, m->entries);
      const MwMapEntry *ents = (const MwMapEntry *)(arr + 1);
      MwValue ek = ents[i].key;
      if (mw_is_undefined(ek)) {
        continue;
      }
      mw_root_set(&inner, rval, ents[i].value);
      if (!first && !sb_append_cstr(vm, sb, ", ")) {
        mw_roots_leave(&inner);
        return false;
      }
      first = false;
      if (!sb_append_value(vm, sb, ek, depth + 1u) ||
          !sb_append_cstr(vm, sb, ": ") ||
          !sb_append_value(vm, sb, mw_root_get(&inner, rval), depth + 1u)) {
        mw_roots_leave(&inner);
        return false;
      }
    }
    bool ok = sb_append_cstr(vm, sb, "}");
    mw_roots_leave(&inner);
    return ok;
  }

  /* Instance / Fiber / Foreign / ByteBuffer / Boxed struct -> "instance of <ClassName>" */
  uint16_t cid = mw_val_class_id(vm, v);
  if (mw_is_obj(vm->class_table)) {
    const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
    if (cid < mw_arr_cap(ct)) {
      MwValue cv = ((const MwValue *)(ct + 1))[cid];
      if (mw_is_obj(cv)) {
        MwValue cname = ((const MwObjClass *)mw_as_obj(vm, cv))->name;
        MwRootScope inner = mw_roots_enter(vm);
        MwRoot rcn = mw_root_push(&inner, cname);
        bool ok = sb_append_cstr(vm, sb, "instance of ") &&
                  sb_append_str_val(vm, sb, mw_root_get(&inner, rcn));
        mw_roots_leave(&inner);
        return ok;
      }
    }
  }
  return sb_append_cstr(vm, sb, "instance of Object");
}

static bool ext_write_value(MwVM *vm, MwValue v) {
  if (vm->config.write_fn == NULL) {
    return true;
  }
  /* Fast zero-alloc paths for primitives & strings */
  if (mw_is_null(v)) {
    vm->config.write_fn(vm, "null", 4u);
    return true;
  }
  if (mw_is_bool(v)) {
    if (mw_as_bool(v)) {
      vm->config.write_fn(vm, "true", 4u);
    } else {
      vm->config.write_fn(vm, "false", 5u);
    }
    return true;
  }
  if (mw_is_num(vm, v)) {
    char num_buf[32];
    size_t n = ext_format_num(vm, v, num_buf);
    vm->config.write_fn(vm, num_buf, n);
    return true;
  }
  if (mw_is_string(vm, v)) {
    uint8_t sc[4];
    MwStrSlice sl = mw_str_view(vm, v, sc);
    vm->config.write_fn(vm, (const char *)sl.ptr, (size_t)sl.len);
    return true;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwStrBuf sb;
  sb_init(&rs, &sb);
  if (!sb_append_value(vm, &sb, v, 0u)) {
    mw_roots_leave(&rs);
    return false;
  }
  if (sb.len > 0u) {
    const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(&rs, sb.rbuf));
    vm->config.write_fn(vm, (const char *)mw_raw_data_const(rb), (size_t)sb.len);
  }
  mw_roots_leave(&rs);
  return true;
}

/* ===========================================================================
 * 3. Num Primitives (Math, Bitwise, Arithmetic, Comparisons, Ranges & Statics)
 * =========================================================================== */

#define DEF_EXT_NUM_UNARY(name, expr)                                         \
  static bool prim_ext_num_##name(MwVM *vm, uint32_t ab, uint8_t arity) {     \
    MW_UNUSED(arity);                                                         \
    MwFloat d = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);                     \
    MwValue out = MW_VAL_NULL;                                                \
    if (!mw_make_num(vm, (expr), &out)) { return false; }                     \
    mw_vm_reg_at(vm, ab)->val = out;                                          \
    return true;                                                              \
  }

DEF_EXT_NUM_UNARY(abs,      mw_fabs(d))
DEF_EXT_NUM_UNARY(floor,    mw_floor(d))
DEF_EXT_NUM_UNARY(ceil,     mw_ceil(d))
DEF_EXT_NUM_UNARY(round,    mw_round(d))
DEF_EXT_NUM_UNARY(truncate, mw_trunc(d))
DEF_EXT_NUM_UNARY(sqrt,     mw_sqrt(d))
DEF_EXT_NUM_UNARY(negate,   -d)

#if MW_OPT_NUM_MATH
DEF_EXT_NUM_UNARY(acos, mw_acos(d))
DEF_EXT_NUM_UNARY(asin, mw_asin(d))
DEF_EXT_NUM_UNARY(atan, mw_atan(d))
DEF_EXT_NUM_UNARY(cbrt, mw_cbrt(d))
DEF_EXT_NUM_UNARY(cos,  mw_cos(d))
DEF_EXT_NUM_UNARY(sin,  mw_sin(d))
DEF_EXT_NUM_UNARY(tan,  mw_tan(d))
DEF_EXT_NUM_UNARY(log,  mw_log(d))
DEF_EXT_NUM_UNARY(log2, mw_log2(d))
DEF_EXT_NUM_UNARY(exp,  mw_exp(d))
#else
#define DEF_EXT_NUM_MATH_DISABLED(name)                                       \
  static bool prim_ext_num_##name(MwVM *vm, uint32_t ab, uint8_t arity) {     \
    MW_UNUSED(ab);                                                            \
    MW_UNUSED(arity);                                                         \
    return ext_error(vm, "Math functions are disabled.");                     \
  }
DEF_EXT_NUM_MATH_DISABLED(acos)
DEF_EXT_NUM_MATH_DISABLED(asin)
DEF_EXT_NUM_MATH_DISABLED(atan)
DEF_EXT_NUM_MATH_DISABLED(cbrt)
DEF_EXT_NUM_MATH_DISABLED(cos)
DEF_EXT_NUM_MATH_DISABLED(sin)
DEF_EXT_NUM_MATH_DISABLED(tan)
DEF_EXT_NUM_MATH_DISABLED(log)
DEF_EXT_NUM_MATH_DISABLED(log2)
DEF_EXT_NUM_MATH_DISABLED(exp)
#undef DEF_EXT_NUM_MATH_DISABLED
#endif

static bool prim_ext_num_atan2(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "x value")) { return false; }
#if MW_OPT_NUM_MATH
  MwFloat y = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat x = mw_as_num(vm, v1);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, mw_atan2(y, x), &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
#else
  return ext_error(vm, "Math functions are disabled.");
#endif
}

static bool prim_ext_num_pow(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "Power value")) { return false; }
#if MW_OPT_NUM_MATH
  MwFloat a = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat b = mw_as_num(vm, v1);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, mw_pow(a, b), &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
#else
  return ext_error(vm, "Math functions are disabled.");
#endif
}

static bool prim_ext_num_sign(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwFloat d = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  int32_t s = (d > MW_F(0.0)) ? 1 : ((d < MW_F(0.0)) ? -1 : 0);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_i32(vm, s, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_fraction(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwFloat d = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat unused = MW_F(0.0);
#if MW_OPT_FLOAT64
  MwFloat frac = modf(d, &unused);
#else
  MwFloat frac = modff(d, &unused);
#endif
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, frac, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_min(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "Other value")) { return false; }
  MwFloat a = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat b = mw_as_num(vm, v1);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, (a <= b) ? a : b, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_max(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "Other value")) { return false; }
  MwFloat a = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat b = mw_as_num(vm, v1);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, (a > b) ? a : b, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_clamp(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_num(vm, v1, "Min value")) { return false; }
  if (!ext_validate_num(vm, v2, "Max value")) { return false; }
  MwFloat val = mw_as_num(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat lo = mw_as_num(vm, v1);
  MwFloat hi = mw_as_num(vm, v2);
  MwFloat res = (val < lo) ? lo : ((val > hi) ? hi : val);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, res, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_is_nan(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(isnan(mw_as_num(vm, mw_vm_reg_at(vm, ab)->val)) != 0);
  return true;
}

static bool prim_ext_num_is_inf(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(isinf(mw_as_num(vm, mw_vm_reg_at(vm, ab)->val)) != 0);
  return true;
}

static bool prim_ext_num_is_int(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(ext_is_int_val(vm, mw_vm_reg_at(vm, ab)->val));
  return true;
}

static bool prim_ext_num_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  char buf[32];
  size_t len = ext_format_num(vm, mw_vm_reg_at(vm, ab)->val, buf);
  MwValue s = MW_VAL_NULL;
  if (!mw_make_string(vm, (const uint8_t *)buf, len, &s)) { return false; }
  mw_vm_reg_at(vm, ab)->val = s;
  return true;
}

/* Num static constants & Num.fromString */
static bool prim_ext_num_pi(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, MW_FLOAT_PI, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_tau(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, MW_FLOAT_TAU, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_nan(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = MW_ROM_NAN;
  return true;
}

static bool prim_ext_num_infinity(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = MW_ROM_POS_INF;
  return true;
}

static bool prim_ext_num_largest(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, MW_FLOAT_MAX, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_smallest(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, MW_FLOAT_MIN, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_max_safe(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, MW_FLOAT_MAX_SAFE, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_min_safe(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, MW_FLOAT_MIN_SAFE, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_from_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v1, sc);
  if (sl.len == 0u) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
    return true;
  }
  MwFloat parsed = MW_F(0.0);
  bool overflow = false;
  if (!mw_str_to_num(sl.ptr, (size_t)sl.len, &parsed, &overflow)) {
    if (overflow) {
      return ext_error(vm, "Number literal is too large.");
    }
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
    return true;
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, parsed, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

/* Num bitwise, arithmetic, comparison & range operators */
static bool prim_ext_num_bit_not(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  uint32_t u = ~mw_num_to_u32(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, u, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

#define DEF_EXT_NUM_BITWISE(name, expr)                                       \
  static bool prim_ext_num_bit_##name(MwVM *vm, uint32_t ab, uint8_t arity) { \
    MW_UNUSED(arity);                                                         \
    MwValue v0 = mw_vm_reg_at(vm, ab)->val;                                   \
    MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;                              \
    if (!ext_validate_num(vm, v1, "Right operand")) { return false; }         \
    uint32_t a = mw_num_to_u32(vm, v0);                                       \
    uint32_t b = mw_num_to_u32(vm, v1);                                       \
    MwValue out = MW_VAL_NULL;                                                \
    if (!mw_make_u32(vm, (expr), &out)) { return false; }                     \
    mw_vm_reg_at(vm, ab)->val = out;                                          \
    return true;                                                              \
  }

DEF_EXT_NUM_BITWISE(and, a & b)
DEF_EXT_NUM_BITWISE(or,  a | b)
DEF_EXT_NUM_BITWISE(xor, a ^ b)
DEF_EXT_NUM_BITWISE(shl, a << (b & 31u))
DEF_EXT_NUM_BITWISE(shr, a >> (b & 31u))

#define DEF_EXT_NUM_ARITH(name, expr)                                         \
  static bool prim_ext_num_##name(MwVM *vm, uint32_t ab, uint8_t arity) {     \
    MW_UNUSED(arity);                                                         \
    MwValue v0 = mw_vm_reg_at(vm, ab)->val;                                   \
    MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;                              \
    if (!ext_validate_num(vm, v1, "Right operand")) { return false; }         \
    MwFloat a = mw_as_num(vm, v0);                                            \
    MwFloat b = mw_as_num(vm, v1);                                            \
    MwValue out = MW_VAL_NULL;                                                \
    if (!mw_make_num(vm, (expr), &out)) { return false; }                     \
    mw_vm_reg_at(vm, ab)->val = out;                                          \
    return true;                                                              \
  }

DEF_EXT_NUM_ARITH(plus, a + b)
DEF_EXT_NUM_ARITH(sub,  a - b)
DEF_EXT_NUM_ARITH(mul,  a * b)
DEF_EXT_NUM_ARITH(div,  a / b)
DEF_EXT_NUM_ARITH(mod,  mw_fmod(a, b))

#define DEF_EXT_NUM_CMP(name, op)                                             \
  static bool prim_ext_num_##name(MwVM *vm, uint32_t ab, uint8_t arity) {     \
    MW_UNUSED(arity);                                                         \
    MwValue v0 = mw_vm_reg_at(vm, ab)->val;                                   \
    MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;                              \
    if (!ext_validate_num(vm, v1, "Right operand")) { return false; }         \
    mw_vm_reg_at(vm, ab)->val = mw_bool_val(mw_as_num(vm, v0) op mw_as_num(vm, v1)); \
    return true;                                                              \
  }

DEF_EXT_NUM_CMP(lt, <)
DEF_EXT_NUM_CMP(le, <=)
DEF_EXT_NUM_CMP(gt, >)
DEF_EXT_NUM_CMP(ge, >=)

static bool ext_num_eq_ieee(const MwVM *vm, MwValue a, MwValue b) {
  if (!mw_is_num(vm, b)) {
    return false;
  }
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
  return mw_as_num(vm, a) == mw_as_num(vm, b);
}

static bool prim_ext_num_eq(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(ext_num_eq_ieee(vm, v0, v1));
  return true;
}

static bool prim_ext_num_neq(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(!ext_num_eq_ieee(vm, v0, v1));
  return true;
}

static bool prim_ext_num_dotdot(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "Right hand side of range")) { return false; }
  MwValue out = MW_VAL_NULL;
  if (!mw_new_range(vm, v0, v1, true, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_num_dotdotdot(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "Right hand side of range")) { return false; }
  MwValue out = MW_VAL_NULL;
  if (!mw_new_range(vm, v0, v1, false, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

/* ===========================================================================
 * 4. String Primitives (UTF-8, Slicing, Repeat, Replace, Split, Trim)
 * =========================================================================== */

static bool ext_str_codepoint_str(MwVM *vm, MwValue str_val, uint32_t byte_idx, MwValue *out) {
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, str_val, sc);
  uint32_t br = 1u;
  int32_t cp = mw_utf8_decode(sl.ptr + byte_idx, sl.len - byte_idx, &br);
  if (cp < 0) {
    uint8_t raw = sl.ptr[byte_idx];
    return mw_make_string(vm, &raw, 1u, out);
  }
  uint8_t enc[4];
  uint32_t elen = mw_utf8_encode((uint32_t)cp, enc);
  return mw_make_string(vm, enc, (size_t)elen, out);
}

static bool prim_ext_str_from_codepoint(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_int(vm, v1, "Code point")) { return false; }
  MwFloat d = mw_as_num(vm, v1);
  if (d < MW_F(0.0)) {
    return ext_error(vm, "Code point cannot be negative.");
  }
  if (d > MW_F(1114111.0)) { /* 0x10FFFF */
    return ext_error(vm, "Code point cannot be greater than 0x10ffff.");
  }
  uint8_t enc[4];
  uint32_t len = mw_utf8_encode((uint32_t)d, enc);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_string(vm, enc, (size_t)len, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_from_byte(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_int(vm, v1, "Byte")) { return false; }
  MwFloat d = mw_as_num(vm, v1);
  if (d < MW_F(0.0)) {
    return ext_error(vm, "Byte cannot be negative.");
  }
  if (d > MW_F(255.0)) {
    return ext_error(vm, "Byte cannot be greater than 0xff.");
  }
  uint8_t b = (uint8_t)((uint32_t)d);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_string(vm, &b, 1u, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_byte_at(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, v1, sl.len, "Index", &idx)) { return false; }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, sl.ptr[idx], &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_byte_count(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, mw_vm_reg_at(vm, ab)->val, sc);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, sl.len, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_count(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v = mw_vm_reg_at(vm, ab)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v, sc);
  bool is_ascii = false;
  if (mw_is_obj(v)) {
    is_ascii = (mw_hdr_flags(mw_as_obj(vm, v)->hdr) & MW_STR_FLAG_ASCII) != 0u;
  } else {
    is_ascii = true;
    for (uint32_t i = 0u; i < sl.len; i++) {
      if ((sl.ptr[i] & 0x80u) != 0u) { is_ascii = false; break; }
    }
  }
  uint32_t cnt = mw_utf8_count(sl.ptr, sl.len, is_ascii);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, cnt, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_codepoint_at(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, v1, sl.len, "Index", &idx)) { return false; }
  int32_t cp = -1;
  if ((sl.ptr[idx] & 0xC0u) != 0x80u) {
    cp = mw_utf8_decode(sl.ptr + idx, sl.len - idx, NULL);
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_i32(vm, cp, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_contains(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  uint8_t s0[4], s1[4];
  MwStrSlice hay = mw_str_view(vm, v0, s0);
  MwStrSlice ndl = mw_str_view(vm, v1, s1);
  int32_t idx = mw_bytes_find(hay.ptr, hay.len, ndl.ptr, ndl.len, 0u);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(idx >= 0);
  return true;
}

static bool prim_ext_str_starts_with(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  uint8_t s0[4], s1[4];
  MwStrSlice a = mw_str_view(vm, v0, s0);
  MwStrSlice b = mw_str_view(vm, v1, s1);
  bool ok = (b.len <= a.len) && (b.len == 0u || memcmp(a.ptr, b.ptr, (size_t)b.len) == 0);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(ok);
  return true;
}

static bool prim_ext_str_ends_with(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  uint8_t s0[4], s1[4];
  MwStrSlice a = mw_str_view(vm, v0, s0);
  MwStrSlice b = mw_str_view(vm, v1, s1);
  bool ok = (b.len <= a.len) &&
            (b.len == 0u || memcmp(a.ptr + (a.len - b.len), b.ptr, (size_t)b.len) == 0);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(ok);
  return true;
}

static bool prim_ext_str_index_of1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  uint8_t s0[4], s1[4];
  MwStrSlice hay = mw_str_view(vm, v0, s0);
  MwStrSlice ndl = mw_str_view(vm, v1, s1);
  int32_t idx = mw_bytes_find(hay.ptr, hay.len, ndl.ptr, ndl.len, 0u);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_i32(vm, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_index_of2(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  uint8_t s0[4], s1[4];
  MwStrSlice hay = mw_str_view(vm, v0, s0);
  MwStrSlice ndl = mw_str_view(vm, v1, s1);
  uint32_t start = 0u;
  if (!ext_validate_index(vm, v2, hay.len, "Start", &start)) { return false; }
  int32_t idx = mw_bytes_find(hay.ptr, hay.len, ndl.ptr, ndl.len, start);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_i32(vm, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_iterate(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);
  if (mw_is_null(v1)) {
    if (sl.len == 0u) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
    MwValue z = MW_VAL_NULL;
    if (!mw_make_u32(vm, 0u, &z)) { return false; }
    mw_vm_reg_at(vm, ab)->val = z;
    return true;
  }
  if (!ext_validate_int(vm, v1, "Iterator")) { return false; }
  MwFloat d = mw_as_num(vm, v1);
  if (d < MW_F(0.0) || d >= (MwFloat)sl.len) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  uint32_t idx = (uint32_t)d;
  do {
    idx++;
    if (idx >= sl.len) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
  } while ((sl.ptr[idx] & 0xC0u) == 0x80u);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_iterate_byte(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);
  if (mw_is_null(v1)) {
    if (sl.len == 0u) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
    MwValue z = MW_VAL_NULL;
    if (!mw_make_u32(vm, 0u, &z)) { return false; }
    mw_vm_reg_at(vm, ab)->val = z;
    return true;
  }
  if (!ext_validate_int(vm, v1, "Iterator")) { return false; }
  MwFloat d = mw_as_num(vm, v1);
  if (d < MW_F(0.0) || d >= (MwFloat)sl.len) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  uint32_t idx = (uint32_t)d + 1u;
  if (idx >= sl.len) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_iterator_value(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, v1, sl.len, "Iterator", &idx)) { return false; }
  MwValue out = MW_VAL_NULL;
  if (!ext_str_codepoint_str(vm, v0, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(vm);
  MW_UNUSED(ab);
  MW_UNUSED(arity);
  return true;
}

static bool prim_ext_str_plus(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Right operand")) { return false; }
  uint8_t s0[4], s1[4];
  MwStrSlice a = mw_str_view(vm, v0, s0);
  MwStrSlice b = mw_str_view(vm, v1, s1);
  if (a.len > 0x00FFFFFFu - b.len) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t total = a.len + b.len;
  if (total <= 3u) {
    uint8_t tmp[4];
    memcpy(tmp, a.ptr, (size_t)a.len);
    memcpy(tmp + a.len, b.ptr, (size_t)b.len);
    MwValue out = MW_VAL_NULL;
    if (!mw_make_string(vm, tmp, (size_t)total, &out)) { return false; }
    mw_vm_reg_at(vm, ab)->val = out;
    return true;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot ra = mw_root_push(&rs, v0);
  MwRoot rb = mw_root_push(&rs, v1);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + total + 1u);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  a = mw_str_view(vm, mw_root_get(&rs, ra), s0);
  b = mw_str_view(vm, mw_root_get(&rs, rb), s1);
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  memcpy(dst, a.ptr, (size_t)a.len);
  memcpy(dst + a.len, b.ptr, (size_t)b.len);
  dst[total] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)total, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, total);
  str->hash = hash;
  mw_vm_reg_at(vm, ab)->val = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_str_subscript(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);

  if (mw_is_num(vm, v1)) {
    uint32_t idx = 0u;
    if (!ext_validate_index(vm, v1, sl.len, "Subscript", &idx)) { return false; }
    MwValue out = MW_VAL_NULL;
    if (!ext_str_codepoint_str(vm, v0, idx, &out)) { return false; }
    mw_vm_reg_at(vm, ab)->val = out;
    return true;
  }

  if (!mw_is_obj(v1) || mw_hdr_type(mw_as_obj(vm, v1)->hdr) != MW_OBJ_RANGE) {
    return ext_error(vm, "Subscript must be a number or a range.");
  }

  const MwObjRange *range = (const MwObjRange *)mw_as_obj(vm, v1);
  uint32_t count = sl.len;
  int32_t step = 0;
  uint32_t start = 0u;
  if (!ext_calculate_range(vm, range, &count, &step, &start)) { return false; }

  if (count == 0u) {
    MwValue empty = MW_VAL_NULL;
    if (!mw_make_string(vm, (const uint8_t *)"", 0u, &empty)) { return false; }
    mw_vm_reg_at(vm, ab)->val = empty;
    return true;
  }

  /* Pass 1: compute exact UTF-8 output byte length (matches wrenNewStringFromRange). */
  uint32_t out_len = 0u;
  for (uint32_t i = 0u; i < count; i++) {
    uint32_t bi = (step >= 0) ? (start + i) : (start - i);
    if ((sl.ptr[bi] & 0xC0u) == 0x80u) {
      continue;
    }
    uint32_t br = 0u;
    int32_t cp = mw_utf8_decode(sl.ptr + bi, sl.len - bi, &br);
    if (cp >= 0) {
      out_len += br;
    }
  }

  if (out_len <= 3u) {
    uint8_t tmp[4];
    uint32_t pos = 0u;
    for (uint32_t i = 0u; i < count; i++) {
      uint32_t bi = (step >= 0) ? (start + i) : (start - i);
      if ((sl.ptr[bi] & 0xC0u) == 0x80u) { continue; }
      int32_t cp = mw_utf8_decode(sl.ptr + bi, sl.len - bi, NULL);
      if (cp >= 0) {
        pos += mw_utf8_encode((uint32_t)cp, tmp + pos);
      }
    }
    MwValue out = MW_VAL_NULL;
    if (!mw_make_string(vm, tmp, (size_t)pos, &out)) { return false; }
    mw_vm_reg_at(vm, ab)->val = out;
    return true;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, v0);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + out_len + 1u);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  sl = mw_str_view(vm, mw_root_get(&rs, rsrc), sc);
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  uint32_t pos = 0u;
  for (uint32_t i = 0u; i < count; i++) {
    uint32_t bi = (step >= 0) ? (start + i) : (start - i);
    if ((sl.ptr[bi] & 0xC0u) == 0x80u) { continue; }
    int32_t cp = mw_utf8_decode(sl.ptr + bi, sl.len - bi, NULL);
    if (cp >= 0) {
      pos += mw_utf8_encode((uint32_t)cp, dst + pos);
    }
  }
  dst[pos] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)pos, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, pos);
  str->hash = hash;
  mw_vm_reg_at(vm, ab)->val = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_str_mul(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_num(vm, v1) || !ext_is_int_val(vm, v1) || mw_as_num(vm, v1) < MW_F(0.0)) {
    return ext_error(vm, "Count must be a non-negative integer.");
  }
  MwFloat df = mw_as_num(vm, v1);
  if (df > MW_F(16777215.0)) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t count = (uint32_t)df;
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, v0, sc);
  if (count == 0u || sl.len == 0u) {
    MwValue empty = MW_VAL_NULL;
    if (!mw_make_string(vm, (const uint8_t *)"", 0u, &empty)) { return false; }
    mw_vm_reg_at(vm, ab)->val = empty;
    return true;
  }
  if (count == 1u) {
    mw_vm_reg_at(vm, ab)->val = v0;
    return true;
  }
  if (sl.len > 0x00FFFFFFu / count) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t total = sl.len * count;
  if (total <= 3u) {
    uint8_t tmp[4];
    for (uint32_t i = 0u; i < count; i++) {
      memcpy(tmp + i * sl.len, sl.ptr, (size_t)sl.len);
    }
    MwValue out = MW_VAL_NULL;
    if (!mw_make_string(vm, tmp, (size_t)total, &out)) { return false; }
    mw_vm_reg_at(vm, ab)->val = out;
    return true;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, v0);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + total + 1u);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  sl = mw_str_view(vm, mw_root_get(&rs, rsrc), sc);
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  for (uint32_t i = 0u; i < count; i++) {
    memcpy(dst + i * sl.len, sl.ptr, (size_t)sl.len);
  }
  dst[total] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)total, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, total);
  str->hash = hash;
  mw_vm_reg_at(vm, ab)->val = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_str_replace(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  uint8_t s0[4], s1[4], s2[4];
  if (!mw_is_string(vm, v1) || mw_str_view(vm, v1, s1).len == 0u) {
    return ext_error(vm, "From must be a non-empty string.");
  }
  if (!mw_is_string(vm, v2)) {
    return ext_error(vm, "To must be a string.");
  }

  MwStrSlice src = mw_str_view(vm, v0, s0);
  MwStrSlice from = mw_str_view(vm, v1, s1);
  MwStrSlice to = mw_str_view(vm, v2, s2);

  /* Pass 1: count matches to compute exact output byte length. */
  uint32_t matches = 0u;
  uint32_t pos = 0u;
  while (pos < src.len) {
    int32_t hit = mw_bytes_find(src.ptr, src.len, from.ptr, from.len, pos);
    if (hit < 0) {
      break;
    }
    matches++;
    pos = (uint32_t)hit + from.len;
  }
  if (matches == 0u) {
    mw_vm_reg_at(vm, ab)->val = v0;
    return true;
  }

  uint64_t new_len64 = (uint64_t)src.len - (uint64_t)matches * (uint64_t)from.len +
                       (uint64_t)matches * (uint64_t)to.len;
  if (new_len64 > 0x00FFFFFFULL) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t total = (uint32_t)new_len64;

  if (total <= 3u) {
    uint8_t tmp[4];
    uint32_t out_pos = 0u;
    uint32_t last = 0u;
    while (last < src.len) {
      int32_t hit = mw_bytes_find(src.ptr, src.len, from.ptr, from.len, last);
      if (hit < 0) {
        break;
      }
      uint32_t seg = (uint32_t)hit - last;
      if (seg > 0u) {
        memcpy(tmp + out_pos, src.ptr + last, (size_t)seg);
        out_pos += seg;
      }
      if (to.len > 0u) {
        memcpy(tmp + out_pos, to.ptr, (size_t)to.len);
        out_pos += to.len;
      }
      last = (uint32_t)hit + from.len;
    }
    if (last < src.len) {
      uint32_t tail = src.len - last;
      memcpy(tmp + out_pos, src.ptr + last, (size_t)tail);
      out_pos += tail;
    }
    MwValue out = MW_VAL_NULL;
    if (!mw_make_string(vm, tmp, (size_t)out_pos, &out)) { return false; }
    mw_vm_reg_at(vm, ab)->val = out;
    return true;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, v0);
  MwRoot rfrom = mw_root_push(&rs, v1);
  MwRoot rto = mw_root_push(&rs, v2);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + total + 1u);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  src = mw_str_view(vm, mw_root_get(&rs, rsrc), s0);
  from = mw_str_view(vm, mw_root_get(&rs, rfrom), s1);
  to = mw_str_view(vm, mw_root_get(&rs, rto), s2);
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  uint32_t out_pos = 0u;
  uint32_t last = 0u;
  while (last < src.len) {
    int32_t hit = mw_bytes_find(src.ptr, src.len, from.ptr, from.len, last);
    if (hit < 0) {
      break;
    }
    uint32_t seg = (uint32_t)hit - last;
    if (seg > 0u) {
      memcpy(dst + out_pos, src.ptr + last, (size_t)seg);
      out_pos += seg;
    }
    if (to.len > 0u) {
      memcpy(dst + out_pos, to.ptr, (size_t)to.len);
      out_pos += to.len;
    }
    last = (uint32_t)hit + from.len;
  }
  if (last < src.len) {
    uint32_t tail = src.len - last;
    memcpy(dst + out_pos, src.ptr + last, (size_t)tail);
    out_pos += tail;
  }
  dst[out_pos] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)out_pos, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, out_pos);
  str->hash = hash;
  mw_vm_reg_at(vm, ab)->val = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

static bool ext_make_substr_rooted(MwVM *vm, MwRootScope *rs, MwRoot rsrc, uint32_t start,
                                   uint32_t len, MwValue *out) {
  uint8_t sc[4];
  if (len <= 3u) {
    MwStrSlice sl = mw_str_view(vm, mw_root_get(rs, rsrc), sc);
    uint8_t tmp[4];
    if (len > 0u) {
      memcpy(tmp, sl.ptr + start, (size_t)len);
    }
    return mw_make_string(vm, tmp, (size_t)len, out);
  }
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + len + 1u);
  if (off == 0u) {
    return false;
  }
  MwStrSlice sl = mw_str_view(vm, mw_root_get(rs, rsrc), sc);
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  memcpy(dst, sl.ptr + start, (size_t)len);
  dst[len] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)len, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, len);
  str->hash = hash;
  *out = mw_ram_val(off);
  return true;
}

static bool prim_ext_str_split(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint8_t s0[4], s1[4];
  if (!mw_is_string(vm, v1) || mw_str_view(vm, v1, s1).len == 0u) {
    return ext_error(vm, "Delimiter must be a non-empty string.");
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, v0);
  MwRoot rdel = mw_root_push(&rs, v1);
  MwValue list_v = MW_VAL_NULL;
  if (!mw_new_list(vm, 4u, &list_v)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rlist = mw_root_push(&rs, list_v);

  uint32_t last = 0u;
  for (;;) {
    MwStrSlice src = mw_str_view(vm, mw_root_get(&rs, rsrc), s0);
    MwStrSlice del = mw_str_view(vm, mw_root_get(&rs, rdel), s1);
    if (last >= src.len) {
      break;
    }
    int32_t hit = mw_bytes_find(src.ptr, src.len, del.ptr, del.len, last);
    if (hit < 0) {
      break;
    }
    MwValue part = MW_VAL_NULL;
    if (!ext_make_substr_rooted(vm, &rs, rsrc, last, (uint32_t)hit - last, &part) ||
        !mw_list_add(vm, mw_root_get(&rs, rlist), part)) {
      mw_roots_leave(&rs);
      return false;
    }
    last = (uint32_t)hit + del.len;
  }

  MwStrSlice src = mw_str_view(vm, mw_root_get(&rs, rsrc), s0);
  MwValue tail = MW_VAL_NULL;
  if (last < src.len) {
    if (!ext_make_substr_rooted(vm, &rs, rsrc, last, src.len - last, &tail)) {
      mw_roots_leave(&rs);
      return false;
    }
  } else {
    if (!mw_make_string(vm, (const uint8_t *)"", 0u, &tail)) {
      mw_roots_leave(&rs);
      return false;
    }
  }
  if (!mw_list_add(vm, mw_root_get(&rs, rlist), tail)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rlist);
  mw_roots_leave(&rs);
  return true;
}

static bool ext_chars_contains_cp(const uint8_t *chars, uint32_t len, int32_t target) {
  uint32_t i = 0u;
  while (i < len) {
    if ((chars[i] & 0xC0u) == 0x80u) {
      i++;
      continue;
    }
    uint32_t step = 1u;
    int32_t cp = mw_utf8_decode(chars + i, len - i, &step);
    if (cp == target) {
      return true;
    }
    i += step;
  }
  return false;
}

static bool ext_str_trim_impl(MwVM *vm, uint32_t ab, bool trim_start, bool trim_end,
                              bool has_chars) {
  static const uint8_t k_default_ws[4] = { '\t', '\r', '\n', ' ' };
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  uint8_t s0[4], s1[4];
  const uint8_t *chars_ptr = k_default_ws;
  uint32_t chars_len = 4u;

  if (has_chars) {
    MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
    if (!mw_is_string(vm, v1)) {
      return ext_error(vm, "Characters must be a string.");
    }
    MwStrSlice cs = mw_str_view(vm, v1, s1);
    chars_ptr = cs.ptr;
    chars_len = cs.len;
  }

  MwStrSlice sl = mw_str_view(vm, v0, s0);
  if (sl.len == 0u || chars_len == 0u) {
    mw_vm_reg_at(vm, ab)->val = v0;
    return true;
  }

  uint32_t start = 0u;
  if (trim_start) {
    while (start < sl.len) {
      uint32_t step = 1u;
      int32_t cp = mw_utf8_decode(sl.ptr + start, sl.len - start, &step);
      if (cp < 0 || !ext_chars_contains_cp(chars_ptr, chars_len, cp)) {
        break;
      }
      start += step;
    }
    if (start >= sl.len) {
      MwValue empty = MW_VAL_NULL;
      if (!mw_make_string(vm, (const uint8_t *)"", 0u, &empty)) { return false; }
      mw_vm_reg_at(vm, ab)->val = empty;
      return true;
    }
  }

  uint32_t end_excl = sl.len;
  if (trim_end) {
    int32_t pos = (int32_t)sl.len - 1;
    bool found = false;
    while (pos >= (int32_t)start) {
      if ((sl.ptr[pos] & 0xC0u) == 0x80u) {
        pos--;
        continue;
      }
      uint32_t step = 1u;
      int32_t cp = mw_utf8_decode(sl.ptr + pos, sl.len - (uint32_t)pos, &step);
      if (cp != -1 && !ext_chars_contains_cp(chars_ptr, chars_len, cp)) {
        end_excl = (uint32_t)pos + step;
        found = true;
        break;
      }
      pos--;
    }
    if (!found) {
      MwValue empty = MW_VAL_NULL;
      if (!mw_make_string(vm, (const uint8_t *)"", 0u, &empty)) { return false; }
      mw_vm_reg_at(vm, ab)->val = empty;
      return true;
    }
  }

  if (start == 0u && end_excl == sl.len) {
    mw_vm_reg_at(vm, ab)->val = v0;
    return true;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, v0);
  MwValue out = MW_VAL_NULL;
  bool ok = ext_make_substr_rooted(vm, &rs, rsrc, start, end_excl - start, &out);
  mw_roots_leave(&rs);
  if (!ok) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_str_trim0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return ext_str_trim_impl(vm, ab, true, true, false);
}

static bool prim_ext_str_trim1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return ext_str_trim_impl(vm, ab, true, true, true);
}

static bool prim_ext_str_trim_start0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return ext_str_trim_impl(vm, ab, true, false, false);
}

static bool prim_ext_str_trim_start1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return ext_str_trim_impl(vm, ab, true, false, true);
}

static bool prim_ext_str_trim_end0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return ext_str_trim_impl(vm, ab, false, true, false);
}

static bool prim_ext_str_trim_end1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return ext_str_trim_impl(vm, ab, false, true, true);
}

/* ===========================================================================
 * 5. List Primitives
 * =========================================================================== */

static bool prim_ext_list_new(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_new_list(vm, 0u, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_list_filled(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_int(vm, v1, "Size")) { return false; }
  MwFloat d = mw_as_num(vm, v1);
  if (d < MW_F(0.0)) {
    return ext_error(vm, "Size cannot be negative.");
  }
  if (d > MW_F(16777215.0)) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t size = (uint32_t)d;

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rfill = mw_root_push(&rs, v2);
  MwValue lv = MW_VAL_NULL;
  if (!mw_new_list(vm, size, &lv)) {
    mw_roots_leave(&rs);
    return false;
  }
  if (size > 0u) {
    MwValue fill = mw_root_get(&rs, rfill);
    MwObjList *list = (MwObjList *)mw_as_ram_ptr(vm, lv);
    MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, list->data);
    MwValue *vals = mw_arr_vals(arr);
    for (uint32_t i = 0u; i < size; i++) {
      vals[i] = fill;
    }
    list->count = size;
  }
  mw_vm_reg_at(vm, ab)->val = lv;
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_add(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue item = mw_vm_reg_at(vm, ab + 1u)->val;
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot ri = mw_root_push(&rs, item);
  if (!mw_list_add(vm, lv, item)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, ri);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_add_core(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue item = mw_vm_reg_at(vm, ab + 1u)->val;
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rl = mw_root_push(&rs, lv);
  if (!mw_list_add(vm, lv, item)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rl);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_clear(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwObjList *l = (MwObjList *)mw_as_ram_ptr(vm, mw_vm_reg_at(vm, ab)->val);
  l->count = 0u;
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_list_count(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, l->count, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_list_is_empty(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(l->count == 0u);
  return true;
}

static bool prim_ext_list_insert(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue iv = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue item = mw_vm_reg_at(vm, ab + 2u)->val;
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, lv);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, iv, l->count + 1u, "Index", &idx)) { return false; }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot ri = mw_root_push(&rs, item);
  if (!mw_list_insert(vm, lv, (int32_t)idx, item)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, ri);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_iterate(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (mw_is_null(v1)) {
    if (l->count == 0u) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
    MwValue z = MW_VAL_NULL;
    if (!mw_make_u32(vm, 0u, &z)) { return false; }
    mw_vm_reg_at(vm, ab)->val = z;
    return true;
  }
  if (!ext_validate_int(vm, v1, "Iterator")) { return false; }
  MwFloat d = mw_as_num(vm, v1);
  if (l->count == 0u || d < MW_F(0.0) || d >= (MwFloat)(l->count - 1u)) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, (uint32_t)d + 1u, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_list_iterator_value(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, lv);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, v1, l->count, "Iterator", &idx)) { return false; }
  MwValue out = MW_VAL_NULL;
  if (!ext_list_elem_val(vm, lv, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_list_remove_at(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue iv = mw_vm_reg_at(vm, ab + 1u)->val;
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, lv);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, iv, l->count, "Index", &idx)) { return false; }
  MwValue rem = MW_VAL_NULL;
  if (!mw_list_remove_at(vm, lv, (int32_t)idx, &rem)) { return false; }
  mw_vm_reg_at(vm, ab)->val = rem;
  return true;
}

static int32_t ext_list_find_idx(const MwVM *vm, MwValue lv, MwValue target) {
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, lv);
  if (l->count == 0u || !mw_is_obj(l->data)) {
    return -1;
  }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, l->data);
  const MwValue *vals = (const MwValue *)(arr + 1);
  for (uint32_t i = 0u; i < l->count; i++) {
    if (mw_values_equal(vm, vals[i], target)) {
      return (int32_t)i;
    }
  }
  return -1;
}

static bool prim_ext_list_remove(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue target = mw_vm_reg_at(vm, ab + 1u)->val;
  int32_t idx = ext_list_find_idx(vm, lv, target);
  if (idx < 0) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
    return true;
  }
  MwValue rem = MW_VAL_NULL;
  if (!mw_list_remove_at(vm, lv, idx, &rem)) { return false; }
  mw_vm_reg_at(vm, ab)->val = rem;
  return true;
}

static bool prim_ext_list_index_of(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue target = mw_vm_reg_at(vm, ab + 1u)->val;
  int32_t idx = ext_list_find_idx(vm, lv, target);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_i32(vm, idx, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_list_swap(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue va = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue vb = mw_vm_reg_at(vm, ab + 2u)->val;
  MwObjList *l = (MwObjList *)mw_as_ram_ptr(vm, lv);
  uint32_t ia = 0u, ib = 0u;
  if (!ext_validate_index(vm, va, l->count, "Index 0", &ia)) { return false; }
  if (!ext_validate_index(vm, vb, l->count, "Index 1", &ib)) { return false; }
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, l->data);
  MwValue *vals = mw_arr_vals(arr);
  MwValue tmp = vals[ia];
  vals[ia] = vals[ib];
  vals[ib] = tmp;
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_list_subscript(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue iv = mw_vm_reg_at(vm, ab + 1u)->val;
  const MwObjList *l = (const MwObjList *)mw_as_obj(vm, lv);

  if (mw_is_num(vm, iv)) {
    uint32_t idx = 0u;
    if (!ext_validate_index(vm, iv, l->count, "Subscript", &idx)) { return false; }
    MwValue out = MW_VAL_NULL;
    if (!ext_list_elem_val(vm, lv, idx, &out)) { return false; }
    mw_vm_reg_at(vm, ab)->val = out;
    return true;
  }

  if (!mw_is_obj(iv) || mw_hdr_type(mw_as_obj(vm, iv)->hdr) != MW_OBJ_RANGE) {
    return ext_error(vm, "Subscript must be a number or a range.");
  }

  const MwObjRange *range = (const MwObjRange *)mw_as_obj(vm, iv);
  uint32_t count = l->count;
  int32_t step = 0;
  uint32_t start = 0u;
  if (!ext_calculate_range(vm, range, &count, &step, &start)) { return false; }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rl = mw_root_push(&rs, lv);
  MwValue res_v = MW_VAL_NULL;
  if (!mw_new_list(vm, count, &res_v)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rres = mw_root_push(&rs, res_v);
  for (uint32_t i = 0u; i < count; i++) {
    uint32_t si = (step >= 0) ? (start + i) : (start - i);
    MwValue elem = MW_VAL_NULL;
    if (!ext_list_elem_val(vm, mw_root_get(&rs, rl), si, &elem)) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjList *dst_l = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres));
    MwObjArray *dst_a = (MwObjArray *)mw_as_ram_ptr(vm, dst_l->data);
    mw_arr_vals(dst_a)[i] = elem;
  }
  ((MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres)))->count = count;
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rres);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_subscript_set(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwValue iv = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue vv = mw_vm_reg_at(vm, ab + 2u)->val;
  MwObjList *l = (MwObjList *)mw_as_ram_ptr(vm, lv);
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, iv, l->count, "Subscript", &idx)) { return false; }
  MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, l->data);
  mw_arr_vals(arr)[idx] = vv;
  mw_vm_reg_at(vm, ab)->val = vv;
  return true;
}

static bool prim_ext_list_plus(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint32_t n0 = ((const MwObjList *)mw_as_obj(vm, v0))->count;

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rl0 = mw_root_push(&rs, v0);
  MwRoot rl1 = mw_root_push(&rs, v1);

  if (mw_is_obj(v1) && mw_hdr_type(mw_as_obj(vm, v1)->hdr) == MW_OBJ_LIST) {
    uint32_t n1 = ((const MwObjList *)mw_as_obj(vm, v1))->count;
    if (n0 > 0x00FFFFFFu - n1) {
      vm->heap.oom_flag = true;
      mw_roots_leave(&rs);
      return false;
    }
    uint32_t total = n0 + n1;
    MwValue res_v = MW_VAL_NULL;
    if (!mw_new_list(vm, total, &res_v)) {
      mw_roots_leave(&rs);
      return false;
    }
    MwRoot rres = mw_root_push(&rs, res_v);
    for (uint32_t i = 0u; i < n0; i++) {
      MwValue e = MW_VAL_NULL;
      if (!ext_list_elem_val(vm, mw_root_get(&rs, rl0), i, &e)) {
        mw_roots_leave(&rs);
        return false;
      }
      MwObjList *dl = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres));
      mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, dl->data))[i] = e;
    }
    for (uint32_t i = 0u; i < n1; i++) {
      MwValue e = MW_VAL_NULL;
      if (!ext_list_elem_val(vm, mw_root_get(&rs, rl1), i, &e)) {
        mw_roots_leave(&rs);
        return false;
      }
      MwObjList *dl = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres));
      mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, dl->data))[n0 + i] = e;
    }
    ((MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres)))->count = total;
    mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rres);
    mw_roots_leave(&rs);
    return true;
  }

  /* Support concatenating Range or String onto List in C as well. */
  MwValue res_v = MW_VAL_NULL;
  if (!mw_new_list(vm, n0 + 4u, &res_v)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rres = mw_root_push(&rs, res_v);
  for (uint32_t i = 0u; i < n0; i++) {
    MwValue e = MW_VAL_NULL;
    if (!ext_list_elem_val(vm, mw_root_get(&rs, rl0), i, &e) ||
        !mw_list_add(vm, mw_root_get(&rs, rres), e)) {
      mw_roots_leave(&rs);
      return false;
    }
  }
  MwValue cur1 = mw_root_get(&rs, rl1);
  if (mw_is_string(vm, cur1)) {
    uint8_t sc[4];
    uint32_t pos = 0u;
    for (;;) {
      MwStrSlice sl = mw_str_view(vm, mw_root_get(&rs, rl1), sc);
      if (pos >= sl.len) { break; }
      MwValue ch = MW_VAL_NULL;
      if (!ext_str_codepoint_str(vm, mw_root_get(&rs, rl1), pos, &ch) ||
          !mw_list_add(vm, mw_root_get(&rs, rres), ch)) {
        mw_roots_leave(&rs);
        return false;
      }
      sl = mw_str_view(vm, mw_root_get(&rs, rl1), sc);
      do { pos++; } while (pos < sl.len && (sl.ptr[pos] & 0xC0u) == 0x80u);
    }
  } else if (mw_is_obj(cur1) && mw_hdr_type(mw_as_obj(vm, cur1)->hdr) == MW_OBJ_RANGE) {
    const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, cur1);
    MwFloat from = mw_as_num(vm, r->from);
    MwFloat to = mw_as_num(vm, r->to);
    bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
    if (!(from == to && !incl)) {
      MwFloat cur = from;
      for (;;) {
        MwValue nv = MW_VAL_NULL;
        if (!mw_make_num(vm, cur, &nv) || !mw_list_add(vm, mw_root_get(&rs, rres), nv)) {
          mw_roots_leave(&rs);
          return false;
        }
        if (from < to) {
          cur += MW_F(1.0);
          if (cur > to || (!incl && cur == to)) { break; }
        } else {
          cur -= MW_F(1.0);
          if (cur < to || (!incl && cur == to)) { break; }
        }
      }
    }
  } else {
    mw_roots_leave(&rs);
    return ext_error(vm, "Right operand must be a sequence.");
  }

  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rres);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_mul(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_num(vm, v1) || !ext_is_int_val(vm, v1) || mw_as_num(vm, v1) < MW_F(0.0)) {
    return ext_error(vm, "Count must be a non-negative integer.");
  }
  MwFloat df = mw_as_num(vm, v1);
  if (df > MW_F(16777215.0)) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t count = (uint32_t)df;
  uint32_t n0 = ((const MwObjList *)mw_as_obj(vm, v0))->count;
  if (count == 0u || n0 == 0u) {
    MwValue empty = MW_VAL_NULL;
    if (!mw_new_list(vm, 0u, &empty)) { return false; }
    mw_vm_reg_at(vm, ab)->val = empty;
    return true;
  }
  if (n0 > 0x00FFFFFFu / count) {
    vm->heap.oom_flag = true;
    return false;
  }
  uint32_t total = n0 * count;

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rl0 = mw_root_push(&rs, v0);
  MwValue res_v = MW_VAL_NULL;
  if (!mw_new_list(vm, total, &res_v)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rres = mw_root_push(&rs, res_v);
  for (uint32_t c = 0u; c < count; c++) {
    for (uint32_t i = 0u; i < n0; i++) {
      MwValue e = MW_VAL_NULL;
      if (!ext_list_elem_val(vm, mw_root_get(&rs, rl0), i, &e)) {
        mw_roots_leave(&rs);
        return false;
      }
      MwObjList *dl = (MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres));
      mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, dl->data))[c * n0 + i] = e;
    }
  }
  ((MwObjList *)mw_as_ram_ptr(vm, mw_root_get(&rs, rres)))->count = total;
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rres);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_list_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue lv = mw_vm_reg_at(vm, ab)->val;
  MwRootScope rs = mw_roots_enter(vm);
  MwStrBuf sb;
  sb_init(&rs, &sb);
  if (!sb_append_value(vm, &sb, lv, 0u)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwValue out = MW_VAL_NULL;
  bool ok = sb_to_string(vm, &sb, &out);
  mw_roots_leave(&rs);
  if (!ok) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

/* ===========================================================================
 * 6. Map Primitives
 * =========================================================================== */

static bool prim_ext_map_new(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue out = MW_VAL_NULL;
  if (!mw_new_map(vm, 0u, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_map_subscript(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mv = mw_vm_reg_at(vm, ab)->val;
  MwValue kv = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_key(vm, kv)) { return false; }
  MwValue out = MW_VAL_NULL;
  (void)mw_map_get(vm, mv, kv, &out, NULL);
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_map_subscript_set(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mv = mw_vm_reg_at(vm, ab)->val;
  MwValue kv = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue vv = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_key(vm, kv)) { return false; }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rv = mw_root_push(&rs, vv);
  if (!mw_map_set(vm, mv, kv, vv)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rv);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_map_add_core(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mv = mw_vm_reg_at(vm, ab)->val;
  MwValue kv = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue vv = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_key(vm, kv)) { return false; }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rm = mw_root_push(&rs, mv);
  if (!mw_map_set(vm, mv, kv, vv)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rm);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_map_clear(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwObjMap *m = (MwObjMap *)mw_as_ram_ptr(vm, mw_vm_reg_at(vm, ab)->val);
  if (mw_is_ram_obj(m->entries)) {
    MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, m->entries);
    uint32_t cap = mw_arr_cap(arr);
    MwMapEntry *ents = mw_arr_map_entries(arr);
    for (uint32_t i = 0u; i < cap; i++) {
      ents[i].key = MW_VAL_UNDEFINED;
      ents[i].value = MW_VAL_NULL;
    }
  }
  m->count = 0u;
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_map_contains_key(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mv = mw_vm_reg_at(vm, ab)->val;
  MwValue kv = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_key(vm, kv)) { return false; }
  MwValue dummy = MW_VAL_NULL;
  bool found = false;
  (void)mw_map_get(vm, mv, kv, &dummy, &found);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(found);
  return true;
}

static bool prim_ext_map_count(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, m->count, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_map_is_empty(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(m->count == 0u);
  return true;
}

static bool prim_ext_map_remove(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mv = mw_vm_reg_at(vm, ab)->val;
  MwValue kv = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_key(vm, kv)) { return false; }
  MwValue rem = MW_VAL_NULL;
  (void)mw_map_remove(vm, mv, kv, &rem, NULL);
  mw_vm_reg_at(vm, ab)->val = rem;
  return true;
}

static bool prim_ext_map_iterate(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (m->count == 0u || !mw_is_obj(m->entries)) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, m->entries);
  uint32_t cap = mw_arr_cap(arr);
  const MwMapEntry *ents = (const MwMapEntry *)(arr + 1);
  uint32_t idx = 0u;
  if (!mw_is_null(v1)) {
    if (!ext_validate_int(vm, v1, "Iterator")) { return false; }
    MwFloat d = mw_as_num(vm, v1);
    if (d < MW_F(0.0) || d >= (MwFloat)cap) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
    idx = (uint32_t)d + 1u;
  }
  for (; idx < cap; idx++) {
    if (!mw_is_undefined(ents[idx].key)) {
      MwValue out = MW_VAL_NULL;
      if (!mw_make_u32(vm, idx, &out)) { return false; }
      mw_vm_reg_at(vm, ab)->val = out;
      return true;
    }
  }
  mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
  return true;
}

static bool prim_ext_map_key_iter_val(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint32_t cap = mw_is_obj(m->entries)
                     ? mw_arr_cap((const MwObjArray *)mw_as_obj(vm, m->entries))
                     : 0u;
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, v1, cap, "Iterator", &idx)) { return false; }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, m->entries);
  const MwMapEntry *e = &((const MwMapEntry *)(arr + 1))[idx];
  if (mw_is_undefined(e->key)) {
    return ext_error(vm, "Invalid map iterator.");
  }
  mw_vm_reg_at(vm, ab)->val = e->key;
  return true;
}

static bool prim_ext_map_val_iter_val(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  uint32_t cap = mw_is_obj(m->entries)
                     ? mw_arr_cap((const MwObjArray *)mw_as_obj(vm, m->entries))
                     : 0u;
  uint32_t idx = 0u;
  if (!ext_validate_index(vm, v1, cap, "Iterator", &idx)) { return false; }
  const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, m->entries);
  const MwMapEntry *e = &((const MwMapEntry *)(arr + 1))[idx];
  if (mw_is_undefined(e->key)) {
    return ext_error(vm, "Invalid map iterator.");
  }
  mw_vm_reg_at(vm, ab)->val = e->value;
  return true;
}

static bool prim_ext_map_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mv = mw_vm_reg_at(vm, ab)->val;
  MwRootScope rs = mw_roots_enter(vm);
  MwStrBuf sb;
  sb_init(&rs, &sb);
  if (!sb_append_value(vm, &sb, mv, 0u)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwValue out = MW_VAL_NULL;
  bool ok = sb_to_string(vm, &sb, &out);
  mw_roots_leave(&rs);
  if (!ok) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

/* ===========================================================================
 * 7. Range Primitives
 * =========================================================================== */

static bool prim_ext_range_from(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = r->from;
  return true;
}

static bool prim_ext_range_to(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = r->to;
  return true;
}

static bool prim_ext_range_min(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat a = mw_as_num(vm, r->from);
  MwFloat b = mw_as_num(vm, r->to);
#if MW_OPT_FLOAT64
  MwFloat m = fmin(a, b);
#else
  MwFloat m = fminf(a, b);
#endif
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, m, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_range_max(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwFloat a = mw_as_num(vm, r->from);
  MwFloat b = mw_as_num(vm, r->to);
#if MW_OPT_FLOAT64
  MwFloat m = fmax(a, b);
#else
  MwFloat m = fmaxf(a, b);
#endif
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, m, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_range_is_incl(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val((mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u);
  return true;
}

static bool prim_ext_range_iterate(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwFloat from = mw_as_num(vm, r->from);
  MwFloat to = mw_as_num(vm, r->to);
  bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;

  if (from == to && !incl) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  if (mw_is_null(v1)) {
    mw_vm_reg_at(vm, ab)->val = r->from;
    return true;
  }
  if (!ext_validate_num(vm, v1, "Iterator")) { return false; }
  MwFloat iter = mw_as_num(vm, v1);
  if (from < to) {
    iter += MW_F(1.0);
    if (iter > to) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
  } else {
    iter -= MW_F(1.0);
    if (iter < to) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
  }
  if (!incl && iter == to) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, iter, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_range_iterator_value(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = mw_vm_reg_at(vm, ab + 1u)->val;
  return true;
}

static bool prim_ext_range_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  char buf[72];
  size_t pos = ext_format_num(vm, r->from, buf);
  bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
  if (incl) {
    memcpy(buf + pos, "..", 2u);
    pos += 2u;
  } else {
    memcpy(buf + pos, "...", 3u);
    pos += 3u;
  }
  pos += ext_format_num(vm, r->to, buf + pos);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_string(vm, (const uint8_t *)buf, pos, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_range_contains(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  MwValue elem = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_num(vm, elem)) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  MwFloat from = mw_as_num(vm, r->from);
  MwFloat to = mw_as_num(vm, r->to);
  MwFloat x = mw_as_num(vm, elem);
  bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
  bool found = false;
  if (!isnan(x) && !isnan(from) && !isnan(to)) {
    if (from == to) {
      found = incl && (x == from);
    } else if (from < to) {
      if (x >= from && (incl ? (x <= to) : (x < to))) {
        MwFloat diff = x - from;
        found = !isinf(diff) && (mw_trunc(diff) == diff);
      }
    } else {
      if (x <= from && (incl ? (x >= to) : (x > to))) {
        MwFloat diff = from - x;
        found = !isinf(diff) && (mw_trunc(diff) == diff);
      }
    }
  }
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(found);
  return true;
}

/* ===========================================================================
 * 8. Object, Class, Bool, Null & Fn Primitives
 * =========================================================================== */

static bool prim_ext_obj_same(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(mw_values_equal(vm, v1, v2));
  return true;
}

static bool prim_ext_obj_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  uint16_t cid = mw_val_class_id(vm, v0);
  MwValue cname = MW_VAL_NULL;
  if (mw_is_obj(vm->class_table)) {
    const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
    if (cid < mw_arr_cap(ct)) {
      MwValue cv = ((const MwValue *)(ct + 1))[cid];
      if (mw_is_obj(cv)) {
        cname = ((const MwObjClass *)mw_as_obj(vm, cv))->name;
      }
    }
  }
  if (!mw_is_string(vm, cname)) {
    MwValue fallback = MW_VAL_NULL;
    if (!mw_make_cstring(vm, "instance of Object", &fallback)) { return false; }
    mw_vm_reg_at(vm, ab)->val = fallback;
    return true;
  }

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rname = mw_root_push(&rs, cname);
  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, cname, sc);
  uint32_t total = 12u + sl.len; /* "instance of " = 12 bytes */
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + total + 1u);
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  sl = mw_str_view(vm, mw_root_get(&rs, rname), sc);
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(str);
  memcpy(dst, "instance of ", 12u);
  memcpy(dst + 12u, sl.ptr, (size_t)sl.len);
  dst[total] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, (size_t)total, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, total);
  str->hash = hash;
  mw_vm_reg_at(vm, ab)->val = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_obj_type(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  if (mw_is_obj(v0) && mw_hdr_type(mw_as_obj(vm, v0)->hdr) == MW_OBJ_CLASS) {
    const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, v0);
    if (mw_is_obj(cls->metaclass)) {
      mw_vm_reg_at(vm, ab)->val = cls->metaclass;
      return true;
    }
    const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
    mw_vm_reg_at(vm, ab)->val = ((const MwValue *)(ct + 1))[MW_CLS_CLASS];
    return true;
  }
  uint16_t cid = mw_val_class_id(vm, v0);
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  mw_vm_reg_at(vm, ab)->val = ((const MwValue *)(ct + 1))[cid];
  return true;
}

static bool prim_ext_obj_eq(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(mw_values_equal(vm, v0, v1));
  return true;
}

static bool prim_ext_obj_neq(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(!mw_values_equal(vm, v0, v1));
  return true;
}

static bool prim_ext_obj_not(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
  return true;
}

static bool prim_ext_obj_is(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_obj(v1) || mw_hdr_type(mw_as_obj(vm, v1)->hdr) != MW_OBJ_CLASS) {
    return ext_error(vm, "Right operand must be a class.");
  }
  uint16_t target_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, v1));
  uint16_t cur_cid = mw_val_class_id(vm, v0);
  if (mw_is_obj(v0) && mw_hdr_type(mw_as_obj(vm, v0)->hdr) == MW_OBJ_CLASS) {
    MwValue meta = ((const MwObjClass *)mw_as_obj(vm, v0))->metaclass;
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
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(match);
  return true;
}

static bool prim_ext_class_name(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = cls->name;
  return true;
}

static bool prim_ext_class_supertype(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = cls->superclass;
  return true;
}

static bool prim_ext_class_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = cls->name;
  return true;
}

static bool prim_ext_class_attributes(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  mw_vm_reg_at(vm, ab)->val = cls->attributes;
  return true;
}

static bool prim_ext_bool_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  bool b = mw_as_bool(mw_vm_reg_at(vm, ab)->val);
  MwValue s = MW_VAL_NULL;
  if (!mw_make_cstring(vm, b ? "true" : "false", &s)) { return false; }
  mw_vm_reg_at(vm, ab)->val = s;
  return true;
}

static bool prim_ext_bool_not(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(!mw_as_bool(mw_vm_reg_at(vm, ab)->val));
  return true;
}

static bool prim_ext_null_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue s = MW_VAL_NULL;
  if (!mw_make_cstring(vm, "null", &s)) { return false; }
  mw_vm_reg_at(vm, ab)->val = s;
  return true;
}

static bool prim_ext_null_not(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_vm_reg_at(vm, ab)->val = MW_VAL_TRUE;
  return true;
}

static bool prim_ext_fn_new(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue arg = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_obj(arg)) {
    return ext_error(vm, "Argument must be a function.");
  }
  MwObjType t = mw_hdr_type(mw_as_obj(vm, arg)->hdr);
  if (t != MW_OBJ_FN && t != MW_OBJ_CLOSURE) {
    return ext_error(vm, "Argument must be a function.");
  }
  mw_vm_reg_at(vm, ab)->val = arg;
  return true;
}

static bool prim_ext_fn_arity(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObj *o = mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  const MwObjFn *fn = (mw_hdr_type(o->hdr) == MW_OBJ_FN)
                          ? (const MwObjFn *)o
                          : (const MwObjFn *)mw_as_obj(vm, ((const MwObjClosure *)o)->fn);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, fn->arity, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_fn_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue s = MW_VAL_NULL;
  if (!mw_make_cstring(vm, "<fn>", &s)) { return false; }
  mw_vm_reg_at(vm, ab)->val = s;
  return true;
}

/* ===========================================================================
 * 9. System Primitives
 * =========================================================================== */

static bool prim_ext_sys_clock(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwFloat t = (vm->config.clock_fn != NULL)
                  ? (MwFloat)vm->config.clock_fn(vm->config.user_data)
                  : MW_F(0.0);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, t, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_sys_gc(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  mw_gc_collect(vm);
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_sys_print0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  if (vm->config.write_fn != NULL) {
    vm->config.write_fn(vm, "\n", 1u);
  }
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_sys_print1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rv = mw_root_push(&rs, v1);
  if (!ext_write_value(vm, v1)) {
    mw_roots_leave(&rs);
    return false;
  }
  if (vm->config.write_fn != NULL) {
    vm->config.write_fn(vm, "\n", 1u);
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rv);
  mw_roots_leave(&rs);
  return true;
}

static bool ext_write_all_seq(MwVM *vm, MwValue seq, bool trailing_newline) {
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rseq = mw_root_push(&rs, seq);

  if (mw_is_string(vm, seq)) {
    if (!ext_write_value(vm, seq)) {
      mw_roots_leave(&rs);
      return false;
    }
  } else if (mw_is_obj(seq)) {
    MwObjType t = mw_hdr_type(mw_as_obj(vm, seq)->hdr);
    if (t == MW_OBJ_LIST) {
      uint32_t cnt = ((const MwObjList *)mw_as_obj(vm, seq))->count;
      for (uint32_t i = 0u; i < cnt; i++) {
        MwValue elem = MW_VAL_NULL;
        if (!ext_list_elem_val(vm, mw_root_get(&rs, rseq), i, &elem) ||
            !ext_write_value(vm, elem)) {
          mw_roots_leave(&rs);
          return false;
        }
      }
    } else if (t == MW_OBJ_RANGE) {
      const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, seq);
      MwFloat from = mw_as_num(vm, r->from);
      MwFloat to = mw_as_num(vm, r->to);
      bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
      if (!(from == to && !incl)) {
        MwFloat cur = from;
        for (;;) {
          char nb[32];
          size_t n = mw_float_to_str(cur, nb);
          if (vm->config.write_fn != NULL) {
            vm->config.write_fn(vm, nb, n);
          }
          if (from < to) {
            cur += MW_F(1.0);
            if (cur > to || (!incl && cur == to)) { break; }
          } else {
            cur -= MW_F(1.0);
            if (cur < to || (!incl && cur == to)) { break; }
          }
        }
      }
    } else if (t == MW_OBJ_MAP) {
      const MwObjMap *m = (const MwObjMap *)mw_as_obj(vm, seq);
      uint32_t cap = mw_is_obj(m->entries)
                         ? mw_arr_cap((const MwObjArray *)mw_as_obj(vm, m->entries))
                         : 0u;
      MwRoot rval = mw_root_push(&rs, MW_VAL_NULL);
      for (uint32_t i = 0u; i < cap; i++) {
        m = (const MwObjMap *)mw_as_obj(vm, mw_root_get(&rs, rseq));
        if (!mw_is_obj(m->entries)) { break; }
        const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, m->entries);
        const MwMapEntry *ents = (const MwMapEntry *)(arr + 1);
        if (mw_is_undefined(ents[i].key)) { continue; }
        mw_root_set(&rs, rval, ents[i].value);
        if (!ext_write_value(vm, ents[i].key)) {
          mw_roots_leave(&rs);
          return false;
        }
        if (vm->config.write_fn != NULL) {
          vm->config.write_fn(vm, ":", 1u);
        }
        if (!ext_write_value(vm, mw_root_get(&rs, rval))) {
          mw_roots_leave(&rs);
          return false;
        }
      }
    } else {
      mw_roots_leave(&rs);
      return ext_error(vm, "Argument must be a sequence.");
    }
  } else {
    mw_roots_leave(&rs);
    return ext_error(vm, "Argument must be a sequence.");
  }

  if (trailing_newline && vm->config.write_fn != NULL) {
    vm->config.write_fn(vm, "\n", 1u);
  }
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_sys_print_all(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue seq = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_write_all_seq(vm, seq, true)) { return false; }
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_sys_write(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rv = mw_root_push(&rs, v1);
  if (!ext_write_value(vm, v1)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rv);
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_sys_write_all(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue seq = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_write_all_seq(vm, seq, false)) { return false; }
  mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
  return true;
}

static bool prim_ext_sys_write_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_string(vm, v1, "Argument")) { return false; }
  if (vm->config.write_fn != NULL) {
    uint8_t sc[4];
    MwStrSlice sl = mw_str_view(vm, v1, sc);
    vm->config.write_fn(vm, (const char *)sl.ptr, (size_t)sl.len);
  }
  mw_vm_reg_at(vm, ab)->val = v1;
  return true;
}

/* ===========================================================================
 * 10. Random Primitives (WELL512a via mw_well512_*, Zero <time.h>/<stdlib.h>)
 * =========================================================================== */

#if MW_OPT_RANDOM

static MwFloat ext_random_unit(MwWell512 *rng) {
#if MW_OPT_FLOAT64
  /* Full 53-bit double mantissa in [0.0, 1.0), matching upstream Wren 0.4. */
  double res = (double)mw_well512_next(rng) * 2097152.0;
  res += (double)(mw_well512_next(rng) & 0x1FFFFFu);
  return res / 9007199254740992.0;
#else
  /* Full 24-bit float32 mantissa in [0.0f, 1.0f), zero double promotion. */
  return (float)(mw_well512_next(rng) >> 8u) * (1.0f / 16777216.0f);
#endif
}

static bool ext_random_alloc(MwVM *vm, uint16_t random_cid, const MwWell512 *rng, MwValue *out) {
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjForeign) + (uint32_t)sizeof(MwWell512));
  if (off == 0u) {
    return false;
  }
  MwObjForeign *f = (MwObjForeign *)(vm->heap_base + off);
  f->hdr.word = mw_hdr_make(MW_OBJ_FOREIGN, 0u, (uint32_t)random_cid);
  f->size = (uint32_t)sizeof(MwWell512);
  memcpy(mw_foreign_data(f), rng, sizeof(MwWell512));
  *out = mw_ram_val(off);
  return true;
}

static bool prim_ext_random_new0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  uint16_t cid = mw_class_id(cls);
  uint32_t seed = (vm->config.random_seed_fn != NULL)
                      ? vm->config.random_seed_fn(vm->config.user_data)
                      : 0x5A17C0DEu;
  MwWell512 rng;
  mw_well512_seed(&rng, seed);
  MwValue out = MW_VAL_NULL;
  if (!ext_random_alloc(vm, cid, &rng, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_random_new1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  const MwObjClass *cls = (const MwObjClass *)mw_as_obj(vm, mw_vm_reg_at(vm, ab)->val);
  uint16_t cid = mw_class_id(cls);
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwWell512 rng;

  if (mw_is_num(vm, v1)) {
    mw_well512_seed(&rng, mw_num_to_u32(vm, v1));
  } else if (mw_is_obj(v1) && mw_hdr_type(mw_as_obj(vm, v1)->hdr) == MW_OBJ_LIST) {
    const MwObjList *list = (const MwObjList *)mw_as_obj(vm, v1);
    if (list->count == 0u) {
      return ext_error(vm, "Sequence cannot be empty.");
    }
    uint32_t seeds[16];
    uint32_t n = (list->count < 16u) ? list->count : 16u;
    for (uint32_t i = 0u; i < n; i++) {
      MwValue elem = MW_VAL_NULL;
      if (mw_hdr_flags(list->hdr) == MW_LIST_FLAG_UNTYPED) {
        const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, list->data);
        elem = ((const MwValue *)(arr + 1))[i];
      } else {
        uint32_t w = 0u;
        (void)mw_tlist_get_u32(vm, v1, (int32_t)i, &w);
        seeds[i] = w;
        continue;
      }
      if (!mw_is_num(vm, elem)) {
        return ext_error(vm, "Sequence elements must all be numbers.");
      }
      seeds[i] = mw_num_to_u32(vm, elem);
    }
    for (uint32_t i = n; i < 16u; i++) {
      seeds[i] = seeds[i - n];
    }
    memcpy(rng.state, seeds, sizeof(seeds));
    rng.index = 0u;
  } else if (mw_is_obj(v1) && mw_hdr_type(mw_as_obj(vm, v1)->hdr) == MW_OBJ_RANGE) {
    const MwObjRange *r = (const MwObjRange *)mw_as_obj(vm, v1);
    MwFloat from = mw_as_num(vm, r->from);
    MwFloat to = mw_as_num(vm, r->to);
    bool incl = (mw_hdr_flags(r->hdr) & MW_RANGE_FLAG_INCLUSIVE) != 0u;
    if (from == to && !incl) {
      return ext_error(vm, "Sequence cannot be empty.");
    }
    uint32_t seeds[16];
    uint32_t n = 0u;
    MwFloat cur = from;
    while (n < 16u) {
      MwValue tmp = MW_VAL_NULL;
      /* Direct conversion without allocating! */
      uint32_t u = 0u;
      if (isfinite(cur)) {
        MwFloat t = mw_fmod(mw_trunc(cur), MW_F(4294967296.0));
        if (t < MW_F(0.0)) { t += MW_F(4294967296.0); }
        u = (uint32_t)t;
      }
      MW_UNUSED(tmp);
      seeds[n++] = u;
      if (from < to) {
        cur += MW_F(1.0);
        if (cur > to || (!incl && cur == to)) { break; }
      } else {
        cur -= MW_F(1.0);
        if (cur < to || (!incl && cur == to)) { break; }
      }
    }
    for (uint32_t i = n; i < 16u; i++) {
      seeds[i] = seeds[i - n];
    }
    memcpy(rng.state, seeds, sizeof(seeds));
    rng.index = 0u;
  } else {
    return ext_error(vm, "Seed must be a number or a sequence of numbers.");
  }

  MwValue out = MW_VAL_NULL;
  if (!ext_random_alloc(vm, cid, &rng, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool ext_random_load(MwVM *vm, MwValue v, MwWell512 *out_rng) {
  if (!mw_is_ram_obj(v)) { return false; }
  MwObjForeign *f = (MwObjForeign *)mw_as_ram_ptr(vm, v);
  if (mw_hdr_type(f->hdr) != MW_OBJ_FOREIGN || f->size < sizeof(MwWell512)) {
    return false;
  }
  memcpy(out_rng, mw_foreign_data(f), sizeof(MwWell512));
  return true;
}

static void ext_random_store(MwVM *vm, MwValue v, const MwWell512 *rng) {
  MwObjForeign *f = (MwObjForeign *)mw_as_ram_ptr(vm, v);
  memcpy(mw_foreign_data(f), rng, sizeof(MwWell512));
}

static bool prim_ext_random_float0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwWell512 rng;
  if (!ext_random_load(vm, v0, &rng)) { return ext_error(vm, "Invalid Random instance."); }
  MwFloat r = ext_random_unit(&rng);
  ext_random_store(vm, v0, &rng);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, r, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_random_float1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "End")) { return false; }
  MwWell512 rng;
  if (!ext_random_load(vm, v0, &rng)) { return ext_error(vm, "Invalid Random instance."); }
  MwFloat r = ext_random_unit(&rng) * mw_as_num(vm, v1);
  ext_random_store(vm, v0, &rng);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, r, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_random_float2(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_num(vm, v1, "Start")) { return false; }
  if (!ext_validate_num(vm, v2, "End")) { return false; }
  MwWell512 rng;
  if (!ext_random_load(vm, v0, &rng)) { return ext_error(vm, "Invalid Random instance."); }
  MwFloat start = mw_as_num(vm, v1);
  MwFloat end = mw_as_num(vm, v2);
  MwFloat r = ext_random_unit(&rng) * (end - start) + start;
  ext_random_store(vm, v0, &rng);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, r, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_random_int0(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwWell512 rng;
  if (!ext_random_load(vm, v0, &rng)) { return ext_error(vm, "Invalid Random instance."); }
  uint32_t u = mw_well512_next(&rng);
  ext_random_store(vm, v0, &rng);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, u, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_random_int1(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!ext_validate_num(vm, v1, "End")) { return false; }
  MwWell512 rng;
  if (!ext_random_load(vm, v0, &rng)) { return ext_error(vm, "Invalid Random instance."); }
  MwFloat r = mw_floor(ext_random_unit(&rng) * mw_as_num(vm, v1));
  ext_random_store(vm, v0, &rng);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, r, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_random_int2(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v0 = mw_vm_reg_at(vm, ab)->val;
  MwValue v1 = mw_vm_reg_at(vm, ab + 1u)->val;
  MwValue v2 = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!ext_validate_num(vm, v1, "Start")) { return false; }
  if (!ext_validate_num(vm, v2, "End")) { return false; }
  MwWell512 rng;
  if (!ext_random_load(vm, v0, &rng)) { return ext_error(vm, "Invalid Random instance."); }
  MwFloat start = mw_as_num(vm, v1);
  MwFloat end = mw_as_num(vm, v2);
  MwFloat r = mw_floor(ext_random_unit(&rng) * (end - start)) + start;
  ext_random_store(vm, v0, &rng);
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, r, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

#endif /* MW_OPT_RANDOM */

#if MW_OPT_BYTEBUFFER
/* ===========================================================================
 * 10b. ByteBuffer Wren Methods (Zero-Copy DMA & Endian-Explicit I/O)
 * =========================================================================== */
static bool prim_ext_bb_new(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue sz_v = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_num(vm, sz_v)) {
    return ext_error(vm, "ByteBuffer size must be a number.");
  }
  MwFloat d = mw_as_num(vm, sz_v);
  int32_t n = mw_num_to_i32(vm, sz_v);
  if (isnan(d) || isinf(d) || (MwFloat)n != d || n < 0 || n > 0x00FFFFFF) {
    return ext_error(vm, "ByteBuffer size must be a non-negative integer.");
  }
  MwValue bb = MW_VAL_NULL;
  if (!mw_new_bytebuf(vm, (uint32_t)n, &bb)) { return false; }
  mw_vm_reg_at(vm, ab)->val = bb;
  return true;
}

static bool prim_ext_bb_count(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v = mw_vm_reg_at(vm, ab)->val;
  if (!mw_is_obj(v) || mw_hdr_type(mw_as_obj(vm, v)->hdr) != MW_OBJ_BYTEBUF) {
    return ext_error(vm, "Receiver must be a ByteBuffer.");
  }
  uint32_t len = ((const MwObjByteBuf *)mw_as_obj(vm, v))->length;
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, len, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_bb_is_empty(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue v = mw_vm_reg_at(vm, ab)->val;
  if (!mw_is_obj(v) || mw_hdr_type(mw_as_obj(vm, v)->hdr) != MW_OBJ_BYTEBUF) {
    return ext_error(vm, "Receiver must be a ByteBuffer.");
  }
  uint32_t len = ((const MwObjByteBuf *)mw_as_obj(vm, v))->length;
  mw_vm_reg_at(vm, ab)->val = mw_bool_val(len == 0u);
  return true;
}

static bool bb_extract_offset(MwVM *vm, MwValue iv, uint32_t *out_off) {
  if (!mw_is_num(vm, iv)) {
    return ext_error(vm, "Offset must be a number.");
  }
  MwFloat d = mw_as_num(vm, iv);
  int32_t i = mw_num_to_i32(vm, iv);
  if (isnan(d) || isinf(d) || (MwFloat)i != d || i < 0) {
    return ext_error(vm, "Offset must be a non-negative integer.");
  }
  *out_off = (uint32_t)i;
  return true;
}

static bool bb_read_int_prim(MwVM *vm, uint32_t ab, uint8_t width, bool is_signed, bool is_be) {
  MwValue bb = mw_vm_reg_at(vm, ab)->val;
  uint32_t off = 0u;
  if (!bb_extract_offset(vm, mw_vm_reg_at(vm, ab + 1u)->val, &off)) { return false; }
  int32_t si = 0;
  uint32_t ui = 0u;
  if (!mw_bb_read_int(vm, bb, off, width, is_signed, is_be, is_signed ? &si : NULL,
                      is_signed ? NULL : &ui)) {
    return ext_error(vm, "ByteBuffer offset out of bounds or detached.");
  }
  MwValue out = MW_VAL_NULL;
  if (is_signed) {
    if (!mw_make_i32(vm, si, &out)) { return false; }
  } else {
    if (!mw_make_u32(vm, ui, &out)) { return false; }
  }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool bb_write_int_prim(MwVM *vm, uint32_t ab, uint8_t width, bool is_be) {
  MwValue bb = mw_vm_reg_at(vm, ab)->val;
  uint32_t off = 0u;
  if (!bb_extract_offset(vm, mw_vm_reg_at(vm, ab + 1u)->val, &off)) { return false; }
  MwValue vv = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!mw_is_num(vm, vv)) { return ext_error(vm, "Value must be a number."); }
  uint32_t raw = mw_num_to_u32(vm, vv);
  if (!mw_bb_write_int(vm, bb, off, width, is_be, raw)) {
    return ext_error(vm, "ByteBuffer write out of bounds, read-only, or detached.");
  }
  mw_vm_reg_at(vm, ab)->val = vv;
  return true;
}

static bool prim_ext_bb_read_i8(MwVM *vm, uint32_t ab, uint8_t arity)    { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 1u, true,  false); }
static bool prim_ext_bb_read_u8(MwVM *vm, uint32_t ab, uint8_t arity)    { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 1u, false, false); }
static bool prim_ext_bb_read_i16le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 2u, true,  false); }
static bool prim_ext_bb_read_i16be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 2u, true,  true);  }
static bool prim_ext_bb_read_u16le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 2u, false, false); }
static bool prim_ext_bb_read_u16be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 2u, false, true);  }
static bool prim_ext_bb_read_i32le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 4u, true,  false); }
static bool prim_ext_bb_read_i32be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 4u, true,  true);  }
static bool prim_ext_bb_read_u32le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 4u, false, false); }
static bool prim_ext_bb_read_u32be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_read_int_prim(vm, ab, 4u, false, true);  }

static bool prim_ext_bb_write_i8(MwVM *vm, uint32_t ab, uint8_t arity)    { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 1u, false); }
static bool prim_ext_bb_write_u8(MwVM *vm, uint32_t ab, uint8_t arity)    { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 1u, false); }
static bool prim_ext_bb_write_i16le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 2u, false); }
static bool prim_ext_bb_write_i16be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 2u, true);  }
static bool prim_ext_bb_write_u16le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 2u, false); }
static bool prim_ext_bb_write_u16be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 2u, true);  }
static bool prim_ext_bb_write_i32le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 4u, false); }
static bool prim_ext_bb_write_i32be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 4u, true);  }
static bool prim_ext_bb_write_u32le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 4u, false); }
static bool prim_ext_bb_write_u32be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_int_prim(vm, ab, 4u, true);  }

static bool bb_read_f32_prim(MwVM *vm, uint32_t ab, bool is_be) {
  MwValue bb = mw_vm_reg_at(vm, ab)->val;
  uint32_t off = 0u;
  if (!bb_extract_offset(vm, mw_vm_reg_at(vm, ab + 1u)->val, &off)) { return false; }
  float f = 0.0f;
  if (!mw_bb_read_f32(vm, bb, off, is_be, &f)) {
    return ext_error(vm, "ByteBuffer offset out of bounds or detached.");
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_num(vm, (MwFloat)f, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool bb_write_f32_prim(MwVM *vm, uint32_t ab, bool is_be) {
  MwValue bb = mw_vm_reg_at(vm, ab)->val;
  uint32_t off = 0u;
  if (!bb_extract_offset(vm, mw_vm_reg_at(vm, ab + 1u)->val, &off)) { return false; }
  MwValue vv = mw_vm_reg_at(vm, ab + 2u)->val;
  if (!mw_is_num(vm, vv)) { return ext_error(vm, "Value must be a number."); }
  if (!mw_bb_write_f32(vm, bb, off, is_be, (float)mw_as_num(vm, vv))) {
    return ext_error(vm, "ByteBuffer write out of bounds, read-only, or detached.");
  }
  mw_vm_reg_at(vm, ab)->val = vv;
  return true;
}

static bool prim_ext_bb_read_f32le(MwVM *vm, uint32_t ab, uint8_t arity)  { MW_UNUSED(arity); return bb_read_f32_prim(vm, ab, false); }
static bool prim_ext_bb_read_f32be(MwVM *vm, uint32_t ab, uint8_t arity)  { MW_UNUSED(arity); return bb_read_f32_prim(vm, ab, true);  }
static bool prim_ext_bb_write_f32le(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_f32_prim(vm, ab, false); }
static bool prim_ext_bb_write_f32be(MwVM *vm, uint32_t ab, uint8_t arity) { MW_UNUSED(arity); return bb_write_f32_prim(vm, ab, true);  }

static bool prim_ext_bb_slice(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue bb = mw_vm_reg_at(vm, ab)->val;
  uint32_t off = 0u, len = 0u;
  if (!bb_extract_offset(vm, mw_vm_reg_at(vm, ab + 1u)->val, &off) ||
      !bb_extract_offset(vm, mw_vm_reg_at(vm, ab + 2u)->val, &len)) {
    return false;
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_bb_slice(vm, bb, off, len, &out)) {
    return ext_error(vm, "ByteBuffer slice out of bounds or detached.");
  }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_bb_fill(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue bb_v = mw_vm_reg_at(vm, ab)->val;
  MwValue bv = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_num(vm, bv)) { return ext_error(vm, "Fill value must be a number."); }
  if (!mw_is_ram_obj(bb_v) || mw_hdr_type(mw_as_obj(vm, bb_v)->hdr) != MW_OBJ_BYTEBUF) {
    return ext_error(vm, "Receiver must be a ByteBuffer.");
  }
  MwObjByteBuf *bb = (MwObjByteBuf *)mw_as_ram_ptr(vm, bb_v);
  uint32_t mode = mw_hdr_flags(bb->hdr);
  if (mode == MW_BB_MODE_DETACHED || mode == MW_BB_MODE_VIEW_RO) {
    return ext_error(vm, "ByteBuffer is read-only or detached.");
  }
  uint8_t byte_val = (uint8_t)(mw_num_to_u32(vm, bv) & 0xFFu);
  if (bb->length > 0u) {
    uint8_t *dst = (mode == MW_BB_MODE_OWNED)
                       ? (mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, bb->backing)) + bb->offset)
                       : bb->ext_ptr;
    memset(dst, byte_val, bb->length);
  }
  mw_vm_reg_at(vm, ab)->val = bb_v;
  return true;
}

static bool prim_ext_bb_iterate(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue bb_v = mw_vm_reg_at(vm, ab)->val;
  MwValue iv = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_obj(bb_v) || mw_hdr_type(mw_as_obj(vm, bb_v)->hdr) != MW_OBJ_BYTEBUF) {
    return ext_error(vm, "Receiver must be a ByteBuffer.");
  }
  const MwObjByteBuf *bb = (const MwObjByteBuf *)mw_as_obj(vm, bb_v);
  if (mw_hdr_flags(bb->hdr) == MW_BB_MODE_DETACHED || bb->length == 0u) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
    return true;
  }
  uint32_t next_i = 0u;
  if (!mw_is_null(iv)) {
    if (!mw_is_num(vm, iv)) { return ext_error(vm, "Iterator must be a number."); }
    int32_t cur = mw_num_to_i32(vm, iv);
    if (cur < 0 || (uint32_t)(cur + 1) >= bb->length) {
      mw_vm_reg_at(vm, ab)->val = MW_VAL_FALSE;
      return true;
    }
    next_i = (uint32_t)(cur + 1);
  }
  MwValue out = MW_VAL_NULL;
  if (!mw_make_u32(vm, next_i, &out)) { return false; }
  mw_vm_reg_at(vm, ab)->val = out;
  return true;
}

static bool prim_ext_bb_to_string(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue s = MW_VAL_NULL;
  if (!mw_make_cstring(vm, "instance of ByteBuffer", &s)) { return false; }
  mw_vm_reg_at(vm, ab)->val = s;
  return true;
}
#endif /* MW_OPT_BYTEBUFFER */

#if MW_OPT_META
/* ===========================================================================
 * 10c. Optional Wren Meta Module (Meta.compile / compileExpression / eval / getModuleVariables)
 * =========================================================================== */
static bool meta_compile_helper(MwVM *vm, uint32_t ab, bool is_expr, bool exec_now) {
  MwValue src_v = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_string(vm, src_v)) {
    return ext_error(vm, "Source code must be a string.");
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, src_v);

  uint8_t sc[4];
  MwStrSlice sl = mw_str_view(vm, mw_root_get(&rs, rsrc), sc);
  MwValue fn_val = MW_VAL_NULL;
  MwResult cr = MW_RESULT_COMPILE_ERROR;

  if (is_expr) {
    uint32_t wrap_len = sl.len + 10u;
    uint32_t woff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + wrap_len + 1u);
    if (woff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjRawBytes *wrb = (MwObjRawBytes *)(vm->heap_base + woff);
    wrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, wrap_len + 1u);
    MwRoot rw = mw_root_push(&rs, mw_ram_val(woff));
    sl = mw_str_view(vm, mw_root_get(&rs, rsrc), sc);
    uint8_t *dst = mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(&rs, rw)));
    memcpy(dst, "return (", 8u);
    if (sl.len > 0u) { memcpy(dst + 8u, sl.ptr, sl.len); }
    dst[8u + sl.len] = ')';
    dst[9u + sl.len] = '\n';
    dst[10u + sl.len] = '\0';

    bool prev_inh = vm->heap.gc_inhibit;
    vm->heap.gc_inhibit = true;
    const char *p = (const char *)mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(&rs, rw)));
    cr = mw_compile_source(vm, "<meta>", p, (size_t)wrap_len, &fn_val);
    vm->heap.gc_inhibit = prev_inh;
  } else {
    bool prev_inh = vm->heap.gc_inhibit;
    vm->heap.gc_inhibit = true;
    sl = mw_str_view(vm, mw_root_get(&rs, rsrc), sc);
    cr = mw_compile_source(vm, "<meta>", (const char *)sl.ptr, (size_t)sl.len, &fn_val);
    vm->heap.gc_inhibit = prev_inh;
  }

  if (cr != MW_RESULT_OK) {
    mw_roots_leave(&rs);
    if (cr == MW_RESULT_OUT_OF_MEMORY) { return false; }
    if (exec_now) {
      return ext_error(vm, "Could not compile source code.");
    }
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
    return true;
  }

  MwRoot rfn = mw_root_push(&rs, fn_val);
  if (exec_now) {
    MwValue saved_mod = vm->active_module;
    MwRoot rsmod = mw_root_push(&rs, saved_mod);
    MwValue cl_v = MW_VAL_NULL;
    if (!mw_new_closure(vm, mw_root_get(&rs, rfn), 0u, &cl_v)) {
      mw_roots_leave(&rs);
      return false;
    }
    MwRoot rcl = mw_root_push(&rs, cl_v);
#if MW_OPT_FIBERS
    MwValue prev_fib = vm->fiber;
    MwRoot rpf = mw_root_push(&rs, prev_fib);
    MwReg eval_res;
    eval_res.val = MW_VAL_NULL;
    MwResult er = mw_vm_exec_fn(vm, mw_root_get(&rs, rcl), &eval_res);
    vm->fiber = mw_root_get(&rs, rpf);
    vm->active_module = mw_root_get(&rs, rsmod);
    if (er != MW_RESULT_OK) {
      mw_roots_leave(&rs);
      return false;
    }
    mw_vm_reg_at(vm, ab)->val = eval_res.val;
#else
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
#endif
    mw_roots_leave(&rs);
    return true;
  }

  MwValue cl = MW_VAL_NULL;
  if (!mw_new_closure(vm, mw_root_get(&rs, rfn), 0u, &cl)) {
    mw_roots_leave(&rs);
    return false;
  }
  mw_vm_reg_at(vm, ab)->val = cl;
  mw_roots_leave(&rs);
  return true;
}

static bool prim_ext_meta_compile(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return meta_compile_helper(vm, ab, false, false);
}

static bool prim_ext_meta_compile_expr(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return meta_compile_helper(vm, ab, true, false);
}

static bool prim_ext_meta_eval(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  return meta_compile_helper(vm, ab, false, true);
}

static bool prim_ext_meta_get_mod_vars(MwVM *vm, uint32_t ab, uint8_t arity) {
  MW_UNUSED(arity);
  MwValue mname = mw_vm_reg_at(vm, ab + 1u)->val;
  if (!mw_is_string(vm, mname)) {
    return ext_error(vm, "Module name must be a string.");
  }
  MwValue mod_v = MW_VAL_NULL;
  bool found = false;
  if (mw_is_obj(vm->modules)) {
    (void)mw_map_get(vm, vm->modules, mname, &mod_v, &found);
  }
  if (!found || !mw_is_obj(mod_v)) {
    mw_vm_reg_at(vm, ab)->val = MW_VAL_NULL;
    return true;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rmod = mw_root_push(&rs, mod_v);
  MwValue list = MW_VAL_NULL;
  if (!mw_new_list(vm, 4u, &list)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rlist = mw_root_push(&rs, list);
  const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mw_root_get(&rs, rmod));
  if (mw_is_obj(mo->var_names)) {
    uint32_t lim = mo->var_count;
    for (uint32_t i = 0u; i < lim; i++) {
      mo = (const MwObjModule *)mw_as_obj(vm, mw_root_get(&rs, rmod));
      const MwObjArray *narr = (const MwObjArray *)mw_as_obj(vm, mo->var_names);
      if (i >= mw_arr_cap(narr)) { break; }
      MwValue vn = ((const MwValue *)(narr + 1))[i];
      if (mw_is_string(vm, vn)) {
        if (!mw_list_add(vm, mw_root_get(&rs, rlist), vn)) {
          mw_roots_leave(&rs);
          return false;
        }
      }
    }
  }
  mw_vm_reg_at(vm, ab)->val = mw_root_get(&rs, rlist);
  mw_roots_leave(&rs);
  return true;
}
#endif /* MW_OPT_META */

/* ===========================================================================
 * 11. Immutable Extended Primitive Table
 * =========================================================================== */

enum {
  /* Num instance */
  EP_NUM_ACOS = 0u,
  EP_NUM_ASIN,
  EP_NUM_ATAN,
  EP_NUM_ATAN2,
  EP_NUM_CBRT,
  EP_NUM_COS,
  EP_NUM_SIN,
  EP_NUM_TAN,
  EP_NUM_LOG,
  EP_NUM_LOG2,
  EP_NUM_EXP,
  EP_NUM_POW,
  EP_NUM_SIGN,
  EP_NUM_FRACTION,
  EP_NUM_MIN,
  EP_NUM_MAX,
  EP_NUM_CLAMP,
  EP_NUM_IS_NAN,
  EP_NUM_IS_INF,
  EP_NUM_IS_INT,
  EP_NUM_ABS,
  EP_NUM_FLOOR,
  EP_NUM_CEIL,
  EP_NUM_ROUND,
  EP_NUM_TRUNC,
  EP_NUM_SQRT,
  EP_NUM_TO_STRING,
  EP_NUM_BIT_NOT,
  EP_NUM_BIT_AND,
  EP_NUM_BIT_OR,
  EP_NUM_BIT_XOR,
  EP_NUM_BIT_SHL,
  EP_NUM_BIT_SHR,
  EP_NUM_SUB,
  EP_NUM_PLUS,
  EP_NUM_MUL,
  EP_NUM_DIV,
  EP_NUM_MOD,
  EP_NUM_LT,
  EP_NUM_LE,
  EP_NUM_GT,
  EP_NUM_GE,
  EP_NUM_EQ,
  EP_NUM_NEQ,
  EP_NUM_DOTDOT,
  EP_NUM_DOTDOTDOT,
  EP_NUM_NEGATE,
  /* Num static */
  EP_NUM_PI,
  EP_NUM_TAU,
  EP_NUM_NAN,
  EP_NUM_INFINITY,
  EP_NUM_LARGEST,
  EP_NUM_SMALLEST,
  EP_NUM_MAX_SAFE,
  EP_NUM_MIN_SAFE,
  EP_NUM_FROM_STRING,
  /* String static + instance */
  EP_STR_FROM_CP,
  EP_STR_FROM_BYTE,
  EP_STR_BYTE_AT,
  EP_STR_BYTE_COUNT,
  EP_STR_COUNT,
  EP_STR_CP_AT,
  EP_STR_CONTAINS,
  EP_STR_ENDS_WITH,
  EP_STR_INDEX_OF1,
  EP_STR_INDEX_OF2,
  EP_STR_ITERATE,
  EP_STR_ITERATE_BYTE,
  EP_STR_ITER_VALUE,
  EP_STR_STARTS_WITH,
  EP_STR_PLUS,
  EP_STR_SUBSCRIPT,
  EP_STR_MUL,
  EP_STR_REPLACE,
  EP_STR_SPLIT,
  EP_STR_TRIM0,
  EP_STR_TRIM1,
  EP_STR_TRIM_START0,
  EP_STR_TRIM_START1,
  EP_STR_TRIM_END0,
  EP_STR_TRIM_END1,
  EP_STR_TO_STRING,
  /* List static + instance */
  EP_LIST_NEW,
  EP_LIST_FILLED,
  EP_LIST_ADD,
  EP_LIST_ADD_CORE,
  EP_LIST_CLEAR,
  EP_LIST_COUNT,
  EP_LIST_IS_EMPTY,
  EP_LIST_INSERT,
  EP_LIST_ITERATE,
  EP_LIST_ITER_VALUE,
  EP_LIST_REMOVE_AT,
  EP_LIST_REMOVE,
  EP_LIST_INDEX_OF,
  EP_LIST_SWAP,
  EP_LIST_SUBSCRIPT,
  EP_LIST_SUBSCRIPT_SET,
  EP_LIST_PLUS,
  EP_LIST_MUL,
  EP_LIST_TO_STRING,
  /* Map static + instance */
  EP_MAP_NEW,
  EP_MAP_SUBSCRIPT,
  EP_MAP_SUBSCRIPT_SET,
  EP_MAP_ADD_CORE,
  EP_MAP_CLEAR,
  EP_MAP_CONTAINS_KEY,
  EP_MAP_COUNT,
  EP_MAP_IS_EMPTY,
  EP_MAP_REMOVE,
  EP_MAP_ITERATE,
  EP_MAP_KEY_ITER_VAL,
  EP_MAP_VAL_ITER_VAL,
  EP_MAP_TO_STRING,
  /* Range */
  EP_RANGE_FROM,
  EP_RANGE_TO,
  EP_RANGE_MIN,
  EP_RANGE_MAX,
  EP_RANGE_IS_INCL,
  EP_RANGE_ITERATE,
  EP_RANGE_ITER_VALUE,
  EP_RANGE_TO_STRING,
  EP_RANGE_CONTAINS,
  /* Object / Class / Bool / Null / Fn */
  EP_OBJ_SAME,
  EP_OBJ_TO_STRING,
  EP_OBJ_TYPE,
  EP_OBJ_EQ,
  EP_OBJ_NEQ,
  EP_OBJ_NOT,
  EP_OBJ_IS,
  EP_CLASS_NAME,
  EP_CLASS_SUPERTYPE,
  EP_CLASS_TO_STRING,
  EP_CLASS_ATTRIBUTES,
  EP_BOOL_TO_STRING,
  EP_BOOL_NOT,
  EP_NULL_TO_STRING,
  EP_NULL_NOT,
  EP_FN_NEW,
  EP_FN_ARITY,
  EP_FN_TO_STRING,
  /* System */
  EP_SYS_CLOCK,
  EP_SYS_GC,
  EP_SYS_PRINT0,
  EP_SYS_PRINT1,
  EP_SYS_PRINT_ALL,
  EP_SYS_WRITE,
  EP_SYS_WRITE_ALL,
  EP_SYS_WRITE_STR,
#if MW_OPT_RANDOM
  /* Random */
  EP_RAND_NEW0,
  EP_RAND_NEW1,
  EP_RAND_FLOAT0,
  EP_RAND_FLOAT1,
  EP_RAND_FLOAT2,
  EP_RAND_INT0,
  EP_RAND_INT1,
  EP_RAND_INT2,
#endif
#if MW_OPT_BYTEBUFFER
  EP_BB_NEW,
  EP_BB_COUNT,
  EP_BB_IS_EMPTY,
  EP_BB_READ_I8,
  EP_BB_READ_U8,
  EP_BB_READ_I16LE,
  EP_BB_READ_I16BE,
  EP_BB_READ_U16LE,
  EP_BB_READ_U16BE,
  EP_BB_READ_I32LE,
  EP_BB_READ_I32BE,
  EP_BB_READ_U32LE,
  EP_BB_READ_U32BE,
  EP_BB_READ_F32LE,
  EP_BB_READ_F32BE,
  EP_BB_WRITE_I8,
  EP_BB_WRITE_U8,
  EP_BB_WRITE_I16LE,
  EP_BB_WRITE_I16BE,
  EP_BB_WRITE_U16LE,
  EP_BB_WRITE_U16BE,
  EP_BB_WRITE_I32LE,
  EP_BB_WRITE_I32BE,
  EP_BB_WRITE_U32LE,
  EP_BB_WRITE_U32BE,
  EP_BB_WRITE_F32LE,
  EP_BB_WRITE_F32BE,
  EP_BB_SLICE,
  EP_BB_FILL,
  EP_BB_ITERATE,
  EP_BB_TO_STRING,
#endif
#if MW_OPT_META
  EP_META_COMPILE,
  EP_META_COMPILE_EXPR,
  EP_META_EVAL,
  EP_META_GET_MOD_VARS,
#endif
  EP_COUNT
};

static const MwPrimitiveFn k_ext_prims[EP_COUNT + MW_FIBER_PRIM_COUNT] = {
  prim_ext_num_acos,
  prim_ext_num_asin,
  prim_ext_num_atan,
  prim_ext_num_atan2,
  prim_ext_num_cbrt,
  prim_ext_num_cos,
  prim_ext_num_sin,
  prim_ext_num_tan,
  prim_ext_num_log,
  prim_ext_num_log2,
  prim_ext_num_exp,
  prim_ext_num_pow,
  prim_ext_num_sign,
  prim_ext_num_fraction,
  prim_ext_num_min,
  prim_ext_num_max,
  prim_ext_num_clamp,
  prim_ext_num_is_nan,
  prim_ext_num_is_inf,
  prim_ext_num_is_int,
  prim_ext_num_abs,
  prim_ext_num_floor,
  prim_ext_num_ceil,
  prim_ext_num_round,
  prim_ext_num_truncate,
  prim_ext_num_sqrt,
  prim_ext_num_to_string,
  prim_ext_num_bit_not,
  prim_ext_num_bit_and,
  prim_ext_num_bit_or,
  prim_ext_num_bit_xor,
  prim_ext_num_bit_shl,
  prim_ext_num_bit_shr,
  prim_ext_num_sub,
  prim_ext_num_plus,
  prim_ext_num_mul,
  prim_ext_num_div,
  prim_ext_num_mod,
  prim_ext_num_lt,
  prim_ext_num_le,
  prim_ext_num_gt,
  prim_ext_num_ge,
  prim_ext_num_eq,
  prim_ext_num_neq,
  prim_ext_num_dotdot,
  prim_ext_num_dotdotdot,
  prim_ext_num_negate,
  prim_ext_num_pi,
  prim_ext_num_tau,
  prim_ext_num_nan,
  prim_ext_num_infinity,
  prim_ext_num_largest,
  prim_ext_num_smallest,
  prim_ext_num_max_safe,
  prim_ext_num_min_safe,
  prim_ext_num_from_string,
  prim_ext_str_from_codepoint,
  prim_ext_str_from_byte,
  prim_ext_str_byte_at,
  prim_ext_str_byte_count,
  prim_ext_str_count,
  prim_ext_str_codepoint_at,
  prim_ext_str_contains,
  prim_ext_str_ends_with,
  prim_ext_str_index_of1,
  prim_ext_str_index_of2,
  prim_ext_str_iterate,
  prim_ext_str_iterate_byte,
  prim_ext_str_iterator_value,
  prim_ext_str_starts_with,
  prim_ext_str_plus,
  prim_ext_str_subscript,
  prim_ext_str_mul,
  prim_ext_str_replace,
  prim_ext_str_split,
  prim_ext_str_trim0,
  prim_ext_str_trim1,
  prim_ext_str_trim_start0,
  prim_ext_str_trim_start1,
  prim_ext_str_trim_end0,
  prim_ext_str_trim_end1,
  prim_ext_str_to_string,
  prim_ext_list_new,
  prim_ext_list_filled,
  prim_ext_list_add,
  prim_ext_list_add_core,
  prim_ext_list_clear,
  prim_ext_list_count,
  prim_ext_list_is_empty,
  prim_ext_list_insert,
  prim_ext_list_iterate,
  prim_ext_list_iterator_value,
  prim_ext_list_remove_at,
  prim_ext_list_remove,
  prim_ext_list_index_of,
  prim_ext_list_swap,
  prim_ext_list_subscript,
  prim_ext_list_subscript_set,
  prim_ext_list_plus,
  prim_ext_list_mul,
  prim_ext_list_to_string,
  prim_ext_map_new,
  prim_ext_map_subscript,
  prim_ext_map_subscript_set,
  prim_ext_map_add_core,
  prim_ext_map_clear,
  prim_ext_map_contains_key,
  prim_ext_map_count,
  prim_ext_map_is_empty,
  prim_ext_map_remove,
  prim_ext_map_iterate,
  prim_ext_map_key_iter_val,
  prim_ext_map_val_iter_val,
  prim_ext_map_to_string,
  prim_ext_range_from,
  prim_ext_range_to,
  prim_ext_range_min,
  prim_ext_range_max,
  prim_ext_range_is_incl,
  prim_ext_range_iterate,
  prim_ext_range_iterator_value,
  prim_ext_range_to_string,
  prim_ext_range_contains,
  prim_ext_obj_same,
  prim_ext_obj_to_string,
  prim_ext_obj_type,
  prim_ext_obj_eq,
  prim_ext_obj_neq,
  prim_ext_obj_not,
  prim_ext_obj_is,
  prim_ext_class_name,
  prim_ext_class_supertype,
  prim_ext_class_to_string,
  prim_ext_class_attributes,
  prim_ext_bool_to_string,
  prim_ext_bool_not,
  prim_ext_null_to_string,
  prim_ext_null_not,
  prim_ext_fn_new,
  prim_ext_fn_arity,
  prim_ext_fn_to_string,
  prim_ext_sys_clock,
  prim_ext_sys_gc,
  prim_ext_sys_print0,
  prim_ext_sys_print1,
  prim_ext_sys_print_all,
  prim_ext_sys_write,
  prim_ext_sys_write_all,
  prim_ext_sys_write_string,
#if MW_OPT_RANDOM
  prim_ext_random_new0,
  prim_ext_random_new1,
  prim_ext_random_float0,
  prim_ext_random_float1,
  prim_ext_random_float2,
  prim_ext_random_int0,
  prim_ext_random_int1,
  prim_ext_random_int2,
#endif
#if MW_OPT_BYTEBUFFER
  prim_ext_bb_new,
  prim_ext_bb_count,
  prim_ext_bb_is_empty,
  prim_ext_bb_read_i8,
  prim_ext_bb_read_u8,
  prim_ext_bb_read_i16le,
  prim_ext_bb_read_i16be,
  prim_ext_bb_read_u16le,
  prim_ext_bb_read_u16be,
  prim_ext_bb_read_i32le,
  prim_ext_bb_read_i32be,
  prim_ext_bb_read_u32le,
  prim_ext_bb_read_u32be,
  prim_ext_bb_read_f32le,
  prim_ext_bb_read_f32be,
  prim_ext_bb_write_i8,
  prim_ext_bb_write_u8,
  prim_ext_bb_write_i16le,
  prim_ext_bb_write_i16be,
  prim_ext_bb_write_u16le,
  prim_ext_bb_write_u16be,
  prim_ext_bb_write_i32le,
  prim_ext_bb_write_i32be,
  prim_ext_bb_write_u32le,
  prim_ext_bb_write_u32be,
  prim_ext_bb_write_f32le,
  prim_ext_bb_write_f32be,
  prim_ext_bb_slice,
  prim_ext_bb_fill,
  prim_ext_bb_iterate,
  prim_ext_bb_to_string,
#endif
#if MW_OPT_META
  prim_ext_meta_compile,
  prim_ext_meta_compile_expr,
  prim_ext_meta_eval,
  prim_ext_meta_get_mod_vars,
#endif
#if MW_OPT_FIBERS
  MW_FIBER_PRIM_TABLE_ENTRIES
#endif
};

uint32_t mw_core_ext_fiber_prim_base(void) {
  return (uint32_t)EP_COUNT;
}

const MwPrimitiveFn *mw_core_ext_get_prims(uint32_t *out_count) {
  if (out_count != NULL) {
    *out_count = (uint32_t)(sizeof(k_ext_prims) / sizeof(k_ext_prims[0]));
  }
  return k_ext_prims;
}

/* ===========================================================================
 * 12. Metaclass Wiring & Core Extended Primitive Binding
 * =========================================================================== */

static MwValue ext_class_at(const MwVM *vm, uint16_t cid) {
  const MwObjArray *ct = (const MwObjArray *)mw_as_obj(vm, vm->class_table);
  return ((const MwValue *)(ct + 1))[cid];
}

static bool ext_ensure_metaclass(MwVM *vm, uint16_t cid, uint16_t *out_meta_cid) {
  MwValue cls_val = ext_class_at(vm, cid);
  if (!mw_is_ram_obj(cls_val)) {
    return false;
  }
  if (cid == MW_CLS_CLASS) {
    ((MwObjClass *)mw_as_ram_ptr(vm, cls_val))->metaclass = cls_val;
    if (out_meta_cid != NULL) { *out_meta_cid = MW_CLS_CLASS; }
    return true;
  }
  MwObjClass *cls = (MwObjClass *)mw_as_ram_ptr(vm, cls_val);
  if (mw_is_obj(cls->metaclass)) {
    if (out_meta_cid != NULL) {
      *out_meta_cid = mw_class_id((const MwObjClass *)mw_as_obj(vm, cls->metaclass));
    }
    return true;
  }

  /* Build "<Name> metaclass" string on stack (zero extra heap churn). */
  uint8_t sc[4];
  MwStrSlice nsl = mw_str_view(vm, cls->name, sc);
  uint8_t mbuf[96];
  size_t nlen = (nsl.len < 80u) ? (size_t)nsl.len : 80u;
  memcpy(mbuf, nsl.ptr, nlen);
  memcpy(mbuf + nlen, " metaclass", 10u);

  MwRootScope rs = mw_roots_enter(vm);
  MwValue mname = MW_VAL_NULL;
  if (!mw_make_string(vm, mbuf, nlen + 10u, &mname)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rmname = mw_root_push(&rs, mname);
  MwValue class_cls = ext_class_at(vm, MW_CLS_CLASS);
  uint16_t meta_cid = 0xFFFFu;
  MwValue meta_val = MW_VAL_NULL;
  if (!mw_new_class(vm, mw_root_get(&rs, rmname), class_cls, 0u, 0u, false, &meta_cid, &meta_val)) {
    mw_roots_leave(&rs);
    return false;
  }
  /* Wire meta->metaclass = Class and cls->metaclass = meta. */
  MwValue class_cls_fresh = ext_class_at(vm, MW_CLS_CLASS);
  ((MwObjClass *)mw_as_ram_ptr(vm, meta_val))->metaclass = class_cls_fresh;
  ((MwObjClass *)mw_as_ram_ptr(vm, ext_class_at(vm, cid)))->metaclass = meta_val;

  if (out_meta_cid != NULL) { *out_meta_cid = meta_cid; }
  mw_roots_leave(&rs);
  return true;
}

static bool ext_bind_sym(MwVM *vm, uint16_t cid, uint16_t sym, uint8_t arity, uint32_t prim_idx) {
  MwMethodEntry me;
  me.symbol = sym;
  me.type = (uint8_t)MW_METHOD_PRIMITIVE;
  me.arity = arity;
  me.payload = prim_idx;
  return mw_class_bind_method(vm, ext_class_at(vm, cid), me);
}

static bool ext_bind_named(MwVM *vm, uint16_t cid, const char *sig, uint8_t arity,
                           uint32_t prim_idx) {
  uint16_t sym = 0u;
  if (!mw_intern_symbol(vm, (const uint8_t *)sig, strlen(sig), &sym)) {
    return false;
  }
  return ext_bind_sym(vm, cid, sym, arity, prim_idx);
}

/* Bind both a fixed MW_SYM_* ID and its interned string symbol so dispatch works
 * whether the compiler emits the fixed ID or interns the signature dynamically. */
static bool ext_bind_both(MwVM *vm, uint16_t cid, uint16_t fixed_sym, const char *sig,
                          uint8_t arity, uint32_t prim_idx) {
  return ext_bind_sym(vm, cid, fixed_sym, arity, prim_idx) &&
         ext_bind_named(vm, cid, sig, arity, prim_idx);
}

#if MW_OPT_RANDOM || MW_OPT_META
static bool ext_register_single_class_module(MwVM *vm, const char *mod_cstr,
                                             const char *cls_cstr, uint16_t cls_cid) {
  if (!mw_is_ram_obj(vm->modules)) {
    return true;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwValue mod_name = MW_VAL_NULL;
  if (!mw_make_cstring(vm, mod_cstr, &mod_name)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rmn = mw_root_push(&rs, mod_name);

  MwValue mod_v = MW_VAL_NULL;
  if (!mw_new_module(vm, mw_root_get(&rs, rmn), &mod_v)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rmod = mw_root_push(&rs, mod_v);

  MwValue var_name = MW_VAL_NULL;
  if (!mw_make_cstring(vm, cls_cstr, &var_name)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rvn = mw_root_push(&rs, var_name);

  uint32_t voff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + (uint32_t)sizeof(MwValue));
  if (voff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjArray *varr = (MwObjArray *)(vm->heap_base + voff);
  varr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, 1u);
  mw_arr_vals(varr)[0] = ext_class_at(vm, cls_cid);
  MwRoot rvars = mw_root_push(&rs, mw_ram_val(voff));

  uint32_t noff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + (uint32_t)sizeof(MwValue));
  if (noff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjArray *narr = (MwObjArray *)(vm->heap_base + noff);
  narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, 1u);
  mw_arr_vals(narr)[0] = mw_root_get(&rs, rvn);

  MwObjModule *mod = (MwObjModule *)mw_as_ram_ptr(vm, mw_root_get(&rs, rmod));
  mod->variables = mw_root_get(&rs, rvars);
  mod->var_names = mw_ram_val(noff);
  mod->var_count = 1u;

  bool ok = mw_map_set(vm, vm->modules, mw_root_get(&rs, rmn), mw_root_get(&rs, rmod));
  mw_roots_leave(&rs);
  return ok;
}
#endif

bool mw_core_ext_bind_all(MwVM *vm, uint32_t base) {
  /* 1. Ensure every core class has its Wren 0.4 metaclass wired to Class. */
  uint16_t meta_obj = 0u, meta_num = 0u, meta_str = 0u;
  uint16_t meta_list = 0u, meta_map = 0u, meta_fn = 0u, meta_sys = 0u, meta_bb = 0u;
  if (!ext_ensure_metaclass(vm, MW_CLS_CLASS,    NULL)       ||
      !ext_ensure_metaclass(vm, MW_CLS_OBJECT,   &meta_obj)  ||
      !ext_ensure_metaclass(vm, MW_CLS_BOOL,     NULL)       ||
      !ext_ensure_metaclass(vm, MW_CLS_NULL,     NULL)       ||
      !ext_ensure_metaclass(vm, MW_CLS_NUM,      &meta_num)  ||
      !ext_ensure_metaclass(vm, MW_CLS_SEQUENCE, NULL)       ||
      !ext_ensure_metaclass(vm, MW_CLS_STRING,   &meta_str)  ||
      !ext_ensure_metaclass(vm, MW_CLS_LIST,     &meta_list) ||
      !ext_ensure_metaclass(vm, MW_CLS_MAP,      &meta_map)  ||
      !ext_ensure_metaclass(vm, MW_CLS_RANGE,    NULL)       ||
      !ext_ensure_metaclass(vm, MW_CLS_FN,       &meta_fn)   ||
      !ext_ensure_metaclass(vm, MW_CLS_FIBER,    NULL)       ||
      !ext_ensure_metaclass(vm, MW_CLS_SYSTEM,   &meta_sys)) {
    return false;
  }
#if MW_OPT_BYTEBUFFER
  if (!ext_ensure_metaclass(vm, MW_CLS_BYTEBUF, &meta_bb)) {
    return false;
  }
#endif
  MW_UNUSED(meta_bb);

  /* 2. Object, Class, Bool, Null, Fn */
  if (!ext_bind_named(vm, meta_obj,      "same(_,_)", 2u, base + EP_OBJ_SAME) ||
      !ext_bind_sym  (vm, MW_CLS_OBJECT, MW_SYM_TO_STRING, 0u, base + EP_OBJ_TO_STRING) ||
      !ext_bind_named(vm, MW_CLS_OBJECT, "type",           0u, base + EP_OBJ_TYPE) ||
      !ext_bind_sym  (vm, MW_CLS_OBJECT, MW_SYM_EQ,        1u, base + EP_OBJ_EQ) ||
      !ext_bind_sym  (vm, MW_CLS_OBJECT, MW_SYM_NEQ,       1u, base + EP_OBJ_NEQ) ||
      !ext_bind_sym  (vm, MW_CLS_OBJECT, MW_SYM_NOT,       0u, base + EP_OBJ_NOT) ||
      !ext_bind_both (vm, MW_CLS_OBJECT, MW_SYM_IS, "is(_)", 1u, base + EP_OBJ_IS) ||
      !ext_bind_named(vm, MW_CLS_CLASS,  "name",       0u, base + EP_CLASS_NAME) ||
      !ext_bind_named(vm, MW_CLS_CLASS,  "supertype",  0u, base + EP_CLASS_SUPERTYPE) ||
      !ext_bind_sym  (vm, MW_CLS_CLASS,  MW_SYM_TO_STRING, 0u, base + EP_CLASS_TO_STRING) ||
      !ext_bind_named(vm, MW_CLS_CLASS,  "attributes", 0u, base + EP_CLASS_ATTRIBUTES) ||
      !ext_bind_sym  (vm, MW_CLS_BOOL,   MW_SYM_TO_STRING, 0u, base + EP_BOOL_TO_STRING) ||
      !ext_bind_sym  (vm, MW_CLS_BOOL,   MW_SYM_NOT,       0u, base + EP_BOOL_NOT) ||
      !ext_bind_sym  (vm, MW_CLS_NULL,   MW_SYM_TO_STRING, 0u, base + EP_NULL_TO_STRING) ||
      !ext_bind_sym  (vm, MW_CLS_NULL,   MW_SYM_NOT,       0u, base + EP_NULL_NOT) ||
      !ext_bind_named(vm, meta_fn,       "new(_)",         1u, base + EP_FN_NEW) ||
      !ext_bind_named(vm, MW_CLS_FN,     "arity",          0u, base + EP_FN_ARITY) ||
      !ext_bind_sym  (vm, MW_CLS_FN,     MW_SYM_TO_STRING, 0u, base + EP_FN_TO_STRING)) {
    return false;
  }

  /* 3. Num (static + instance) */
  if (!ext_bind_named(vm, meta_num,   "pi",             0u, base + EP_NUM_PI) ||
      !ext_bind_named(vm, meta_num,   "tau",            0u, base + EP_NUM_TAU) ||
      !ext_bind_named(vm, meta_num,   "nan",            0u, base + EP_NUM_NAN) ||
      !ext_bind_named(vm, meta_num,   "infinity",       0u, base + EP_NUM_INFINITY) ||
      !ext_bind_named(vm, meta_num,   "largest",        0u, base + EP_NUM_LARGEST) ||
      !ext_bind_named(vm, meta_num,   "smallest",       0u, base + EP_NUM_SMALLEST) ||
      !ext_bind_named(vm, meta_num,   "maxSafeInteger", 0u, base + EP_NUM_MAX_SAFE) ||
      !ext_bind_named(vm, meta_num,   "minSafeInteger", 0u, base + EP_NUM_MIN_SAFE) ||
      !ext_bind_named(vm, meta_num,   "fromString(_)",  1u, base + EP_NUM_FROM_STRING) ||
#if MW_OPT_NUM_MATH
      !ext_bind_named(vm, MW_CLS_NUM, "acos",           0u, base + EP_NUM_ACOS) ||
      !ext_bind_named(vm, MW_CLS_NUM, "asin",           0u, base + EP_NUM_ASIN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "atan",           0u, base + EP_NUM_ATAN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "atan(_)",        1u, base + EP_NUM_ATAN2) ||
      !ext_bind_named(vm, MW_CLS_NUM, "cbrt",           0u, base + EP_NUM_CBRT) ||
      !ext_bind_named(vm, MW_CLS_NUM, "cos",            0u, base + EP_NUM_COS) ||
      !ext_bind_named(vm, MW_CLS_NUM, "sin",            0u, base + EP_NUM_SIN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "tan",            0u, base + EP_NUM_TAN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "log",            0u, base + EP_NUM_LOG) ||
      !ext_bind_named(vm, MW_CLS_NUM, "log2",           0u, base + EP_NUM_LOG2) ||
      !ext_bind_named(vm, MW_CLS_NUM, "exp",            0u, base + EP_NUM_EXP) ||
      !ext_bind_named(vm, MW_CLS_NUM, "pow(_)",         1u, base + EP_NUM_POW) ||
#endif
      !ext_bind_named(vm, MW_CLS_NUM, "sign",           0u, base + EP_NUM_SIGN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "fraction",       0u, base + EP_NUM_FRACTION) ||
      !ext_bind_named(vm, MW_CLS_NUM, "min(_)",         1u, base + EP_NUM_MIN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "max(_)",         1u, base + EP_NUM_MAX) ||
      !ext_bind_named(vm, MW_CLS_NUM, "clamp(_,_)",     2u, base + EP_NUM_CLAMP) ||
      !ext_bind_named(vm, MW_CLS_NUM, "isNan",          0u, base + EP_NUM_IS_NAN) ||
      !ext_bind_named(vm, MW_CLS_NUM, "isInfinity",     0u, base + EP_NUM_IS_INF) ||
      !ext_bind_named(vm, MW_CLS_NUM, "isInteger",      0u, base + EP_NUM_IS_INT) ||
      !ext_bind_named(vm, MW_CLS_NUM, "abs",            0u, base + EP_NUM_ABS) ||
      !ext_bind_named(vm, MW_CLS_NUM, "floor",          0u, base + EP_NUM_FLOOR) ||
      !ext_bind_named(vm, MW_CLS_NUM, "ceil",           0u, base + EP_NUM_CEIL) ||
      !ext_bind_named(vm, MW_CLS_NUM, "round",          0u, base + EP_NUM_ROUND) ||
      !ext_bind_named(vm, MW_CLS_NUM, "truncate",       0u, base + EP_NUM_TRUNC) ||
      !ext_bind_named(vm, MW_CLS_NUM, "sqrt",           0u, base + EP_NUM_SQRT) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_TO_STRING, 0u, base + EP_NUM_TO_STRING) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_BIT_NOT,    "~",     0u, base + EP_NUM_BIT_NOT) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_BIT_AND,    "&(_)",  1u, base + EP_NUM_BIT_AND) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_BIT_OR,     "|(_)",  1u, base + EP_NUM_BIT_OR) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_BIT_XOR,    "^(_)",  1u, base + EP_NUM_BIT_XOR) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_BIT_SHL,    "<<(_)", 1u, base + EP_NUM_BIT_SHL) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_BIT_SHR,    ">>(_)", 1u, base + EP_NUM_BIT_SHR) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_SUB,        1u, base + EP_NUM_SUB) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_ADD,        1u, base + EP_NUM_PLUS) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_MUL,        1u, base + EP_NUM_MUL) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_DIV,        1u, base + EP_NUM_DIV) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_MOD,        1u, base + EP_NUM_MOD) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_LT,         1u, base + EP_NUM_LT) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_LE,         1u, base + EP_NUM_LE) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_GT,         1u, base + EP_NUM_GT) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_GE,         1u, base + EP_NUM_GE) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_EQ,         1u, base + EP_NUM_EQ) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_NEQ,        1u, base + EP_NUM_NEQ) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_RANGE_INCL, "..(_)",  1u, base + EP_NUM_DOTDOT) ||
      !ext_bind_both (vm, MW_CLS_NUM, MW_SYM_RANGE_EXCL, "...(_)", 1u, base + EP_NUM_DOTDOTDOT) ||
      !ext_bind_sym  (vm, MW_CLS_NUM, MW_SYM_NEG,        0u, base + EP_NUM_NEGATE)) {
    return false;
  }

  /* 4. String (static + instance) */
  if (!ext_bind_named(vm, meta_str,      "fromCodePoint(_)", 1u, base + EP_STR_FROM_CP) ||
      !ext_bind_named(vm, meta_str,      "fromByte(_)",      1u, base + EP_STR_FROM_BYTE) ||
      !ext_bind_named(vm, MW_CLS_STRING, "byteAt_(_)",       1u, base + EP_STR_BYTE_AT) ||
      !ext_bind_named(vm, MW_CLS_STRING, "byteCount_",       0u, base + EP_STR_BYTE_COUNT) ||
      !ext_bind_named(vm, MW_CLS_STRING, "byteCount",        0u, base + EP_STR_BYTE_COUNT) ||
      !ext_bind_sym  (vm, MW_CLS_STRING, MW_SYM_COUNT,       0u, base + EP_STR_COUNT) ||
      !ext_bind_named(vm, MW_CLS_STRING, "codePointAt_(_)",  1u, base + EP_STR_CP_AT) ||
      !ext_bind_named(vm, MW_CLS_STRING, "contains(_)",      1u, base + EP_STR_CONTAINS) ||
      !ext_bind_named(vm, MW_CLS_STRING, "endsWith(_)",      1u, base + EP_STR_ENDS_WITH) ||
      !ext_bind_named(vm, MW_CLS_STRING, "indexOf(_)",       1u, base + EP_STR_INDEX_OF1) ||
      !ext_bind_named(vm, MW_CLS_STRING, "indexOf(_,_)",     2u, base + EP_STR_INDEX_OF2) ||
      !ext_bind_both (vm, MW_CLS_STRING, MW_SYM_ITERATE,        "iterate(_)",       1u, base + EP_STR_ITERATE) ||
      !ext_bind_named(vm, MW_CLS_STRING, "iterateByte_(_)",  1u, base + EP_STR_ITERATE_BYTE) ||
      !ext_bind_both (vm, MW_CLS_STRING, MW_SYM_ITERATOR_VALUE, "iteratorValue(_)", 1u, base + EP_STR_ITER_VALUE) ||
      !ext_bind_named(vm, MW_CLS_STRING, "startsWith(_)",    1u, base + EP_STR_STARTS_WITH) ||
      !ext_bind_sym  (vm, MW_CLS_STRING, MW_SYM_ADD,         1u, base + EP_STR_PLUS) ||
      !ext_bind_both (vm, MW_CLS_STRING, MW_SYM_SUBSCRIPT_GET, "[_]", 1u, base + EP_STR_SUBSCRIPT) ||
      !ext_bind_sym  (vm, MW_CLS_STRING, MW_SYM_MUL,         1u, base + EP_STR_MUL) ||
      !ext_bind_named(vm, MW_CLS_STRING, "replace(_,_)",     2u, base + EP_STR_REPLACE) ||
      !ext_bind_named(vm, MW_CLS_STRING, "split(_)",         1u, base + EP_STR_SPLIT) ||
      !ext_bind_named(vm, MW_CLS_STRING, "trim()",           0u, base + EP_STR_TRIM0) ||
      !ext_bind_named(vm, MW_CLS_STRING, "trim(_)",          1u, base + EP_STR_TRIM1) ||
      !ext_bind_named(vm, MW_CLS_STRING, "trimStart()",      0u, base + EP_STR_TRIM_START0) ||
      !ext_bind_named(vm, MW_CLS_STRING, "trimStart(_)",     1u, base + EP_STR_TRIM_START1) ||
      !ext_bind_named(vm, MW_CLS_STRING, "trimEnd()",        0u, base + EP_STR_TRIM_END0) ||
      !ext_bind_named(vm, MW_CLS_STRING, "trimEnd(_)",       1u, base + EP_STR_TRIM_END1) ||
      !ext_bind_sym  (vm, MW_CLS_STRING, MW_SYM_TO_STRING,   0u, base + EP_STR_TO_STRING)) {
    return false;
  }

  /* 5. List (static + instance) */
  if (!ext_bind_named(vm, meta_list,   "new()",           0u, base + EP_LIST_NEW) ||
      !ext_bind_named(vm, meta_list,   "filled(_,_)",     2u, base + EP_LIST_FILLED) ||
      !ext_bind_sym  (vm, MW_CLS_LIST, MW_SYM_ADD_ITEM,   1u, base + EP_LIST_ADD) ||
      !ext_bind_named(vm, MW_CLS_LIST, "addCore_(_)",     1u, base + EP_LIST_ADD_CORE) ||
      !ext_bind_named(vm, MW_CLS_LIST, "clear()",         0u, base + EP_LIST_CLEAR) ||
      !ext_bind_sym  (vm, MW_CLS_LIST, MW_SYM_COUNT,      0u, base + EP_LIST_COUNT) ||
      !ext_bind_named(vm, MW_CLS_LIST, "isEmpty",         0u, base + EP_LIST_IS_EMPTY) ||
      !ext_bind_named(vm, MW_CLS_LIST, "insert(_,_)",     2u, base + EP_LIST_INSERT) ||
      !ext_bind_both (vm, MW_CLS_LIST, MW_SYM_ITERATE,        "iterate(_)",       1u, base + EP_LIST_ITERATE) ||
      !ext_bind_both (vm, MW_CLS_LIST, MW_SYM_ITERATOR_VALUE, "iteratorValue(_)", 1u, base + EP_LIST_ITER_VALUE) ||
      !ext_bind_named(vm, MW_CLS_LIST, "removeAt(_)",     1u, base + EP_LIST_REMOVE_AT) ||
      !ext_bind_named(vm, MW_CLS_LIST, "remove(_)",       1u, base + EP_LIST_REMOVE) ||
      !ext_bind_named(vm, MW_CLS_LIST, "indexOf(_)",      1u, base + EP_LIST_INDEX_OF) ||
      !ext_bind_named(vm, MW_CLS_LIST, "swap(_,_)",       2u, base + EP_LIST_SWAP) ||
      !ext_bind_both (vm, MW_CLS_LIST, MW_SYM_SUBSCRIPT_GET, "[_]",     1u, base + EP_LIST_SUBSCRIPT) ||
      !ext_bind_both (vm, MW_CLS_LIST, MW_SYM_SUBSCRIPT_SET, "[_]=(_)", 2u, base + EP_LIST_SUBSCRIPT_SET) ||
      !ext_bind_sym  (vm, MW_CLS_LIST, MW_SYM_ADD,        1u, base + EP_LIST_PLUS) ||
      !ext_bind_sym  (vm, MW_CLS_LIST, MW_SYM_MUL,        1u, base + EP_LIST_MUL) ||
      !ext_bind_sym  (vm, MW_CLS_LIST, MW_SYM_TO_STRING,  0u, base + EP_LIST_TO_STRING)) {
    return false;
  }

  /* 6. Map (static + instance) */
  if (!ext_bind_named(vm, meta_map,   "new()",                 0u, base + EP_MAP_NEW) ||
      !ext_bind_both (vm, MW_CLS_MAP, MW_SYM_SUBSCRIPT_GET, "[_]",     1u, base + EP_MAP_SUBSCRIPT) ||
      !ext_bind_both (vm, MW_CLS_MAP, MW_SYM_SUBSCRIPT_SET, "[_]=(_)", 2u, base + EP_MAP_SUBSCRIPT_SET) ||
      !ext_bind_named(vm, MW_CLS_MAP, "addCore_(_,_)",         2u, base + EP_MAP_ADD_CORE) ||
      !ext_bind_named(vm, MW_CLS_MAP, "clear()",               0u, base + EP_MAP_CLEAR) ||
      !ext_bind_named(vm, MW_CLS_MAP, "containsKey(_)",        1u, base + EP_MAP_CONTAINS_KEY) ||
      !ext_bind_sym  (vm, MW_CLS_MAP, MW_SYM_COUNT,            0u, base + EP_MAP_COUNT) ||
      !ext_bind_named(vm, MW_CLS_MAP, "isEmpty",               0u, base + EP_MAP_IS_EMPTY) ||
      !ext_bind_named(vm, MW_CLS_MAP, "remove(_)",             1u, base + EP_MAP_REMOVE) ||
      !ext_bind_both (vm, MW_CLS_MAP, MW_SYM_ITERATE, "iterate(_)", 1u, base + EP_MAP_ITERATE) ||
      !ext_bind_named(vm, MW_CLS_MAP, "keyIteratorValue_(_)",  1u, base + EP_MAP_KEY_ITER_VAL) ||
      !ext_bind_named(vm, MW_CLS_MAP, "valueIteratorValue_(_)", 1u, base + EP_MAP_VAL_ITER_VAL) ||
      !ext_bind_sym  (vm, MW_CLS_MAP, MW_SYM_TO_STRING,        0u, base + EP_MAP_TO_STRING)) {
    return false;
  }

  /* 7. Range */
  if (!ext_bind_named(vm, MW_CLS_RANGE, "from",        0u, base + EP_RANGE_FROM) ||
      !ext_bind_named(vm, MW_CLS_RANGE, "to",          0u, base + EP_RANGE_TO) ||
      !ext_bind_named(vm, MW_CLS_RANGE, "min",         0u, base + EP_RANGE_MIN) ||
      !ext_bind_named(vm, MW_CLS_RANGE, "max",         0u, base + EP_RANGE_MAX) ||
      !ext_bind_named(vm, MW_CLS_RANGE, "isInclusive", 0u, base + EP_RANGE_IS_INCL) ||
      !ext_bind_both (vm, MW_CLS_RANGE, MW_SYM_ITERATE,        "iterate(_)",       1u, base + EP_RANGE_ITERATE) ||
      !ext_bind_both (vm, MW_CLS_RANGE, MW_SYM_ITERATOR_VALUE, "iteratorValue(_)", 1u, base + EP_RANGE_ITER_VALUE) ||
      !ext_bind_sym  (vm, MW_CLS_RANGE, MW_SYM_TO_STRING,      0u, base + EP_RANGE_TO_STRING) ||
      !ext_bind_named(vm, MW_CLS_RANGE, "contains(_)",         1u, base + EP_RANGE_CONTAINS)) {
    return false;
  }

  /* 8. System (bound on System metaclass) */
  if (!ext_bind_named(vm, meta_sys, "clock",          0u, base + EP_SYS_CLOCK) ||
      !ext_bind_named(vm, meta_sys, "gc()",           0u, base + EP_SYS_GC) ||
      !ext_bind_named(vm, meta_sys, "print()",        0u, base + EP_SYS_PRINT0) ||
      !ext_bind_sym  (vm, meta_sys, MW_SYM_PRINT,     1u, base + EP_SYS_PRINT1) ||
      !ext_bind_named(vm, meta_sys, "printAll(_)",    1u, base + EP_SYS_PRINT_ALL) ||
      !ext_bind_named(vm, meta_sys, "write(_)",       1u, base + EP_SYS_WRITE) ||
      !ext_bind_named(vm, meta_sys, "writeAll(_)",    1u, base + EP_SYS_WRITE_ALL) ||
      !ext_bind_named(vm, meta_sys, "writeString_(_)", 1u, base + EP_SYS_WRITE_STR)) {
    return false;
  }

#if MW_OPT_RANDOM
  /* 9. Random foreign class + metaclass + "random" module */
  {
    MwRootScope rs = mw_roots_enter(vm);
    MwValue rname = MW_VAL_NULL;
    if (!mw_make_cstring(vm, "Random", &rname)) {
      mw_roots_leave(&rs);
      return false;
    }
    MwRoot rrname = mw_root_push(&rs, rname);
    uint16_t rand_cid = 0xFFFFu;
    MwValue rand_cls = MW_VAL_NULL;
    if (!mw_new_class(vm, mw_root_get(&rs, rrname), ext_class_at(vm, MW_CLS_OBJECT),
                      0u, 0u, true, &rand_cid, &rand_cls)) {
      mw_roots_leave(&rs);
      return false;
    }
    mw_roots_leave(&rs);

    uint16_t meta_rand = 0u;
    if (!ext_ensure_metaclass(vm, rand_cid, &meta_rand) ||
        !ext_bind_named(vm, meta_rand, "new()",       0u, base + EP_RAND_NEW0) ||
        !ext_bind_named(vm, meta_rand, "new(_)",      1u, base + EP_RAND_NEW1) ||
        !ext_bind_named(vm, rand_cid,  "float()",     0u, base + EP_RAND_FLOAT0) ||
        !ext_bind_named(vm, rand_cid,  "float(_)",    1u, base + EP_RAND_FLOAT1) ||
        !ext_bind_named(vm, rand_cid,  "float(_,_)",  2u, base + EP_RAND_FLOAT2) ||
        !ext_bind_named(vm, rand_cid,  "int()",       0u, base + EP_RAND_INT0) ||
        !ext_bind_named(vm, rand_cid,  "int(_)",      1u, base + EP_RAND_INT1) ||
        !ext_bind_named(vm, rand_cid,  "int(_,_)",    2u, base + EP_RAND_INT2) ||
        !ext_register_single_class_module(vm, "random", "Random", rand_cid)) {
      return false;
    }
  }
#endif

#if MW_OPT_BYTEBUFFER
  /* 10. ByteBuffer Wren API (zero-copy DMA & endian-explicit I/O) */
  if (!ext_bind_named(vm, meta_bb,       "new(_)",         1u, base + EP_BB_NEW) ||
      !ext_bind_sym  (vm, MW_CLS_BYTEBUF, MW_SYM_COUNT,    0u, base + EP_BB_COUNT) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "isEmpty",       0u, base + EP_BB_IS_EMPTY) ||
      !ext_bind_both (vm, MW_CLS_BYTEBUF, MW_SYM_SUBSCRIPT_GET, "[_]",     1u, base + EP_BB_READ_U8) ||
      !ext_bind_both (vm, MW_CLS_BYTEBUF, MW_SYM_SUBSCRIPT_SET, "[_]=(_)", 2u, base + EP_BB_WRITE_U8) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readI8(_)",     1u, base + EP_BB_READ_I8) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readU8(_)",     1u, base + EP_BB_READ_U8) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readI16LE(_)",  1u, base + EP_BB_READ_I16LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readI16BE(_)",  1u, base + EP_BB_READ_I16BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readU16LE(_)",  1u, base + EP_BB_READ_U16LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readU16BE(_)",  1u, base + EP_BB_READ_U16BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readI32LE(_)",  1u, base + EP_BB_READ_I32LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readI32BE(_)",  1u, base + EP_BB_READ_I32BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readU32LE(_)",  1u, base + EP_BB_READ_U32LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readU32BE(_)",  1u, base + EP_BB_READ_U32BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readF32LE(_)",  1u, base + EP_BB_READ_F32LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "readF32BE(_)",  1u, base + EP_BB_READ_F32BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeI8(_,_)",  2u, base + EP_BB_WRITE_I8) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeU8(_,_)",  2u, base + EP_BB_WRITE_U8) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeI16LE(_,_)", 2u, base + EP_BB_WRITE_I16LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeI16BE(_,_)", 2u, base + EP_BB_WRITE_I16BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeU16LE(_,_)", 2u, base + EP_BB_WRITE_U16LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeU16BE(_,_)", 2u, base + EP_BB_WRITE_U16BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeI32LE(_,_)", 2u, base + EP_BB_WRITE_I32LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeI32BE(_,_)", 2u, base + EP_BB_WRITE_I32BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeU32LE(_,_)", 2u, base + EP_BB_WRITE_U32LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeU32BE(_,_)", 2u, base + EP_BB_WRITE_U32BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeF32LE(_,_)", 2u, base + EP_BB_WRITE_F32LE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "writeF32BE(_,_)", 2u, base + EP_BB_WRITE_F32BE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "slice(_,_)",    2u, base + EP_BB_SLICE) ||
      !ext_bind_named(vm, MW_CLS_BYTEBUF, "fill(_)",       1u, base + EP_BB_FILL) ||
      !ext_bind_both (vm, MW_CLS_BYTEBUF, MW_SYM_ITERATE,        "iterate(_)",       1u, base + EP_BB_ITERATE) ||
      !ext_bind_both (vm, MW_CLS_BYTEBUF, MW_SYM_ITERATOR_VALUE, "iteratorValue(_)", 1u, base + EP_BB_READ_U8) ||
      !ext_bind_sym  (vm, MW_CLS_BYTEBUF, MW_SYM_TO_STRING,      0u, base + EP_BB_TO_STRING)) {
    return false;
  }
#endif

#if MW_OPT_META
  /* 11. Optional Wren Meta module (`import "meta" for Meta`) */
  {
    MwRootScope rs = mw_roots_enter(vm);
    MwValue mname = MW_VAL_NULL;
    if (!mw_make_cstring(vm, "Meta", &mname)) {
      mw_roots_leave(&rs);
      return false;
    }
    MwRoot rmname = mw_root_push(&rs, mname);
    uint16_t meta_cid = 0xFFFFu;
    MwValue meta_cls = MW_VAL_NULL;
    if (!mw_new_class(vm, mw_root_get(&rs, rmname), ext_class_at(vm, MW_CLS_OBJECT),
                      0u, 0u, false, &meta_cid, &meta_cls)) {
      mw_roots_leave(&rs);
      return false;
    }
    mw_roots_leave(&rs);

    uint16_t meta_meta = 0u;
    if (!ext_ensure_metaclass(vm, meta_cid, &meta_meta) ||
        !ext_bind_named(vm, meta_meta, "compile(_)",            1u, base + EP_META_COMPILE) ||
        !ext_bind_named(vm, meta_meta, "compileExpression(_)",  1u, base + EP_META_COMPILE_EXPR) ||
        !ext_bind_named(vm, meta_meta, "eval(_)",               1u, base + EP_META_EVAL) ||
        !ext_bind_named(vm, meta_meta, "getModuleVariables(_)", 1u, base + EP_META_GET_MOD_VARS) ||
        !ext_register_single_class_module(vm, "meta", "Meta", meta_cid)) {
      return false;
    }
  }
#endif

  return true;
}

/* Pure-Wren core HOFs are now pre-compiled into src/core/mw_core_rom.inc (Flash XIP .mwb),
 * eliminating ~5.7 KB of duplicate source text and enabling full Sequence/List/Map/String/
 * System/Random HOFs even with MW_OPT_COMPILER=0 and small SRAM arenas. */
uint32_t mw_core_ext_wren_chunk_count(void) {
  return 0u;
}

const char *mw_core_ext_wren_chunk(uint32_t index) {
  MW_UNUSED(index);
  return NULL;
}

const char *mw_core_ext_wren_source(void) {
  return "";
}
