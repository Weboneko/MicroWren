#include "vm/mw_mwb.h"

#if MW_OPT_COMPILER

/* ===========================================================================
 * .mwb Flash XIP Binary Emitter (Zero <stdio.h>, Zero <stdlib.h>)
 *
 * Serializes a compiled MwObjFn tree into a 4-byte-aligned relocatable .mwb
 * binary image with IEEE 802.3 CRC32 and interned symbol table.
 * =========================================================================== */

#define MW_EMIT_MAX_FNS 256u

typedef struct {
  MwVM    *vm;
  uint8_t *buf;
  size_t   cap;
  size_t   pos;
  bool     overflow;

  MwValue  fns[MW_EMIT_MAX_FNS];
  uint32_t fn_rom_offs[MW_EMIT_MAX_FNS];
  uint32_t fn_count;
} MwMwbEmitter;

static uint32_t emit_alloc_aligned(MwMwbEmitter *e, size_t nbytes) {
  const size_t align_mask = sizeof(MwValue) - 1u;
  size_t aligned_pos = (e->pos + align_mask) & ~align_mask;
  size_t aligned_sz = (nbytes + align_mask) & ~align_mask;
  if (aligned_pos + aligned_sz > e->cap) {
    e->overflow = true;
    return 0u;
  }
  if (aligned_pos > e->pos) {
    memset(e->buf + e->pos, 0, aligned_pos - e->pos);
  }
  memset(e->buf + aligned_pos, 0, aligned_sz);
  e->pos = aligned_pos + aligned_sz;
  return (uint32_t)aligned_pos;
}

static int32_t register_fn(MwMwbEmitter *e, MwValue fn_val) {
  for (uint32_t i = 0u; i < e->fn_count; i++) {
    if (e->fns[i] == fn_val) {
      return (int32_t)i;
    }
  }
  if (e->fn_count >= MW_EMIT_MAX_FNS) {
    e->overflow = true;
    return -1;
  }
  uint32_t idx = e->fn_count++;
  e->fns[idx] = fn_val;
  e->fn_rom_offs[idx] = 0u;
  return (int32_t)idx;
}

static void collect_fns_bfs(MwMwbEmitter *e, MwValue root_fn) {
  if (register_fn(e, root_fn) < 0) {
    return;
  }
  for (uint32_t i = 0u; i < e->fn_count; i++) {
    const MwObjFn *fn = (const MwObjFn *)mw_as_obj(e->vm, e->fns[i]);
    if (!mw_is_obj(fn->constants)) {
      continue;
    }
    const MwObjArray *karr = (const MwObjArray *)mw_as_obj(e->vm, fn->constants);
    uint32_t kc = mw_arr_cap(karr);
    const MwValue *kv = (const MwValue *)(karr + 1);
    for (uint32_t k = 0u; k < kc; k++) {
      if (mw_is_obj(kv[k]) && mw_hdr_type(mw_as_obj(e->vm, kv[k])->hdr) == MW_OBJ_FN) {
        (void)register_fn(e, kv[k]);
      }
    }
  }
}

static MwValue emit_const_value(MwMwbEmitter *e, MwValue v) {
  if (!mw_is_obj(v)) {
    return v; /* Immediates: null, bool, int31, inline 0..3B strings, double */
  }
  if (mw_is_rom_obj(v)) {
    return v; /* Seg 0 singletons (-0.0, NaN, +/-Inf, OOM) */
  }
  const MwObj *o = mw_as_obj(e->vm, v);
  MwObjType t = mw_hdr_type(o->hdr);

  if (t == MW_OBJ_FN) {
    for (uint32_t i = 0u; i < e->fn_count; i++) {
      if (e->fns[i] == v) {
        return mw_rom_val(0u, e->fn_rom_offs[i]);
      }
    }
    e->overflow = true;
    return MW_VAL_NULL;
  }
  if (t == MW_OBJ_CLASS) {
    uint16_t cid = mw_class_id((const MwObjClass *)o);
    return mw_rom_core_class_ref(cid);
  }
  if (t == MW_OBJ_STRING) {
    const MwObjString *s = (const MwObjString *)o;
    uint32_t slen = mw_str_len(s);
    size_t sz = sizeof(MwObjString) + (size_t)slen + 1u;
    uint32_t off = emit_alloc_aligned(e, sz);
    if (e->overflow) { return MW_VAL_NULL; }
    MwObjString *dst = (MwObjString *)(e->buf + off);
    uint32_t fl = (mw_hdr_flags(s->hdr) & MW_STR_FLAG_ASCII) | MW_STR_FLAG_ROM;
    dst->hdr.word = mw_hdr_make(MW_OBJ_STRING, fl, slen);
    dst->hash = s->hash;
    memcpy(mw_str_bytes_mut(dst), mw_str_bytes(s), (size_t)slen + 1u);
    return mw_rom_val(0u, off);
  }
  if (t == MW_OBJ_NUM) {
    const MwObjNum *n = (const MwObjNum *)o;
    uint32_t off = emit_alloc_aligned(e, sizeof(MwObjNum));
    if (e->overflow) { return MW_VAL_NULL; }
    MwObjNum *dst = (MwObjNum *)(e->buf + off);
    dst->hdr.word = mw_hdr_make(MW_OBJ_NUM, mw_hdr_flags(n->hdr), 0u);
    memcpy(dst->payload, n->payload, sizeof(n->payload));
    return mw_rom_val(0u, off);
  }
  if (t == MW_OBJ_RAW_BYTES) {
    const MwObjRawBytes *rb = (const MwObjRawBytes *)o;
    uint32_t blen = mw_hdr_aux24(rb->hdr);
    size_t sz = sizeof(MwObjRawBytes) + (size_t)blen;
    uint32_t off = emit_alloc_aligned(e, sz);
    if (e->overflow) { return MW_VAL_NULL; }
    MwObjRawBytes *dst = (MwObjRawBytes *)(e->buf + off);
    dst->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_ROM_INLINE, blen);
    if (blen > 0u) {
      memcpy(mw_raw_data(dst), mw_raw_data_const(rb), blen);
    }
    return mw_rom_val(0u, off);
  }
  return MW_VAL_NULL;
}

MwResult mw_mwb_emit(MwVM *vm, MwValue root_fn, uint8_t *out_buf, size_t out_cap,
                     size_t *out_len) {
  if (vm == NULL || out_buf == NULL || out_len == NULL || out_cap < MW_MWB_DATA_MIN_OFF ||
      !mw_is_obj(root_fn) || mw_hdr_type(mw_as_obj(vm, root_fn)->hdr) != MW_OBJ_FN) {
    return MW_RESULT_COMPILE_ERROR;
  }

  MwMwbEmitter e;
  memset(&e, 0, sizeof(e));
  e.vm = vm;
  e.buf = out_buf;
  e.cap = out_cap;

  collect_fns_bfs(&e, root_fn);
  if (e.overflow || e.fn_count == 0u) {
    return MW_RESULT_OUT_OF_MEMORY;
  }

  /* Layout:
   *   [0 .. 71]         : MwMwbHeader
   *   [72 .. fn_tbl_end]: uint32_t fn_offs[fn_count]
   *   [>= 128 ..]       : MwObjFn structs + code + constants + strings
   *   [sym_table_off ..]: Symbol table
   */
  uint32_t fn_table_off = (uint32_t)sizeof(MwMwbHeader);
  e.pos = (size_t)fn_table_off + (size_t)e.fn_count * 4u;
  if (e.pos < MW_MWB_DATA_MIN_OFF) {
    e.pos = MW_MWB_DATA_MIN_OFF;
  }
  if (e.pos > e.cap) {
    return MW_RESULT_OUT_OF_MEMORY;
  }
  memset(e.buf, 0, e.pos);

  /* Pre-reserve MwObjFn slots so cyclic/forward child function references resolve cleanly */
  for (uint32_t i = 0u; i < e.fn_count; i++) {
    e.fn_rom_offs[i] = emit_alloc_aligned(&e, sizeof(MwObjFn));
    if (e.overflow) {
      return MW_RESULT_OUT_OF_MEMORY;
    }
    mw_write_u32_le(e.buf + fn_table_off + i * 4u, e.fn_rom_offs[i]);
  }

  /* Emit each function's code, constant pool, and MwObjFn body */
  for (uint32_t i = 0u; i < e.fn_count; i++) {
    const MwObjFn *src = (const MwObjFn *)mw_as_obj(vm, e.fns[i]);

    /* 1. Code bytes */
    const MwObjRawBytes *src_code = (const MwObjRawBytes *)mw_as_obj(vm, src->code);
    uint32_t code_bytes = mw_hdr_aux24(src_code->hdr);
    uint32_t code_off = emit_alloc_aligned(&e, sizeof(MwObjRawBytes) + (size_t)code_bytes);
    if (e.overflow) { return MW_RESULT_OUT_OF_MEMORY; }
    MwObjRawBytes *dst_code = (MwObjRawBytes *)(e.buf + code_off);
    dst_code->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_ROM_INLINE, code_bytes);
    memcpy(mw_raw_data(dst_code), mw_raw_data_const(src_code), code_bytes);

    /* 2. Constant pool */
    MwValue kpool_rom = MW_VAL_NULL;
    if (mw_is_obj(src->constants)) {
      const MwObjArray *sk = (const MwObjArray *)mw_as_obj(vm, src->constants);
      uint32_t kc = mw_arr_cap(sk);
      const MwValue *sv = (const MwValue *)(sk + 1);
      uint32_t k_off = emit_alloc_aligned(&e, sizeof(MwObjArray) + (size_t)kc * sizeof(MwValue));
      if (e.overflow) { return MW_RESULT_OUT_OF_MEMORY; }
      MwObjArray *dk = (MwObjArray *)(e.buf + k_off);
      dk->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, kc);
      for (uint32_t k = 0u; k < kc; k++) {
        MwValue cv = emit_const_value(&e, sv[k]);
        if (e.overflow) { return MW_RESULT_OUT_OF_MEMORY; }
        /* Re-get dk pointer safely (e.buf doesn't move) */
        mw_arr_vals((MwObjArray *)(e.buf + k_off))[k] = cv;
      }
      kpool_rom = mw_rom_val(0u, k_off);
    }

    /* 3. Optional debug metadata (debug_name & RLE debug_lines) */
    MwValue dbg_name_rom = MW_VAL_NULL;
    MwValue dbg_lines_rom = MW_VAL_NULL;
#if MW_OPT_DEBUG_NAMES
    if (!mw_is_null(src->debug_name)) {
      dbg_name_rom = emit_const_value(&e, src->debug_name);
      if (e.overflow) { return MW_RESULT_OUT_OF_MEMORY; }
    }
    if (!mw_is_null(src->debug_lines)) {
      dbg_lines_rom = emit_const_value(&e, src->debug_lines);
      if (e.overflow) { return MW_RESULT_OUT_OF_MEMORY; }
    }
#endif

    /* 4. Fill MwObjFn header & fields at pre-reserved slot */
    MwObjFn *dst_fn = (MwObjFn *)(e.buf + e.fn_rom_offs[i]);
    dst_fn->hdr.word = mw_hdr_make(MW_OBJ_FN, MW_FN_FLAG_ROM, 0u);
    dst_fn->code = mw_rom_val(0u, code_off);
    dst_fn->constants = kpool_rom;
    dst_fn->module = MW_VAL_NULL;
    dst_fn->debug_name = dbg_name_rom;
    dst_fn->debug_lines = dbg_lines_rom;
    dst_fn->arity = src->arity;
    dst_fn->num_upvalues = src->num_upvalues;
    dst_fn->num_raw_regs = src->num_raw_regs;
    dst_fn->max_regs = src->max_regs;
    dst_fn->entry_unchecked = src->entry_unchecked;
    dst_fn->sig_id = src->sig_id;
  }

  /* Emit ALL interned dynamic symbols (0-indexed in vm->method_names -> MW_SYM_CORE_BASE + s) */
  uint32_t sym_table_off = (uint32_t)((e.pos + 3u) & ~(size_t)3u);
  e.pos = sym_table_off;
  uint32_t sym_count = 0u;
  if (mw_is_obj(vm->method_names) && vm->method_count > 0u) {
    const MwObjArray *marr = (const MwObjArray *)mw_as_obj(vm, vm->method_names);
    const MwValue *mvals = (const MwValue *)(marr + 1);
    uint8_t scratch[4];
    for (uint32_t s = 0u; s < vm->method_count; s++) {
      MwStrSlice sl = mw_str_view(vm, mvals[s], scratch);
      if (e.pos + 2u + (size_t)sl.len > e.cap) {
        return MW_RESULT_OUT_OF_MEMORY;
      }
      e.buf[e.pos++] = (uint8_t)(sl.len & 0xFFu);
      e.buf[e.pos++] = (uint8_t)((sl.len >> 8u) & 0xFFu);
      if (sl.len > 0u) {
        memcpy(e.buf + e.pos, sl.ptr, sl.len);
        e.pos += sl.len;
      }
      sym_count++;
    }
  }

  /* Pad final image length to sizeof(MwValue) boundary (4B in 32-bit, 8B in 64-bit) */
  size_t total_size = (e.pos + (sizeof(MwValue) - 1u)) & ~(sizeof(MwValue) - 1u);
  if (total_size > e.cap) {
    return MW_RESULT_OUT_OF_MEMORY;
  }
  while (e.pos < total_size) {
    e.buf[e.pos++] = 0u;
  }

  /* Capture exact module variable count from root function's module */
  uint32_t mod_var_count = 0u;
  {
    const MwObjFn *rfn = (const MwObjFn *)mw_as_obj(vm, root_fn);
    if (mw_is_obj(rfn->module)) {
      const MwObjModule *rm = (const MwObjModule *)mw_as_obj(vm, rfn->module);
      mod_var_count = rm->var_count;
    }
  }

  /* Fill 72-byte header & compute IEEE 802.3 CRC32 over bytes [16 .. total_size) */
  MwMwbHeader hdr;
  memset(&hdr, 0, sizeof(hdr));
  hdr.magic[0] = MW_MWB_MAGIC_0;
  hdr.magic[1] = MW_MWB_MAGIC_1;
  hdr.magic[2] = MW_MWB_MAGIC_2;
  hdr.magic[3] = MW_MWB_MAGIC_3;
  hdr.format_ver = MW_MWB_FORMAT_VER;
  hdr.isa_ver = MW_ISA_VERSION;
  hdr.value_bits = (uint8_t)MW_VALUE_BITS;
  hdr.flags = (MW_OPT_FLOAT64 != 0) ? (uint8_t)MW_MWB_FLAG_FLOAT64 : 0u;
  hdr.total_size = (uint32_t)total_size;
  hdr.entry_fn_off = e.fn_rom_offs[0];
  hdr.fn_table_off = fn_table_off;
  hdr.fn_count = e.fn_count;
  hdr.sym_table_off = sym_table_off;
  hdr.sym_count = sym_count;
  hdr.mod_var_count = mod_var_count;
  memcpy(e.buf, &hdr, sizeof(hdr));

  hdr.crc32 = mw_crc32(e.buf + 16u, total_size - 16u);
  memcpy(e.buf, &hdr, sizeof(hdr));

  *out_len = total_size;
  return MW_RESULT_OK;
}

#else
typedef int mw_mwb_emit_iso_c99_nonempty_tu_;
#endif /* MW_OPT_COMPILER */
