#ifndef MW_VALUE_H
#define MW_VALUE_H

#include "mw_common.h"

/* ===========================================================================
 * Dual-Mode Value Representation (MW_VALUE_BITS == 32 or 64)
 * =========================================================================== */

#if MW_VALUE_BITS == 32

typedef uint32_t MwValue;

MW_STATIC_ASSERT(sizeof(MwValue) == 4u, mw_value_is_4_bytes);

/* Fixed immediate constants (tag ...110 except null=0) */
#define MW_VAL_NULL      ((MwValue)0x00000000u)
#define MW_VAL_FALSE     ((MwValue)0x00000006u)
#define MW_VAL_TRUE      ((MwValue)0x0000000Eu)
#define MW_VAL_UNDEFINED ((MwValue)0x00000016u)

/* Inline 0..3-byte immediate strings (bytes 31..8 hold raw bytes; low byte = 0x26 + len*8) */
#define MW_VAL_EMPTY_STR ((MwValue)0x00000026u)

/* Signed 31-bit integer bounds: [-2^30, 2^30 - 1] */
#define MW_INT31_MIN ((int32_t)(-1073741824))
#define MW_INT31_MAX ((int32_t)(1073741823))

/* Minimum valid RAM heap byte offset (0..7 reserved so falsy mask (v & ~6u) == 0u is exact) */
#define MW_HEAP_MIN_OFF 8u

/* --- Predicates --- */
static inline bool mw_is_null(MwValue v) { return v == MW_VAL_NULL; }
static inline bool mw_is_undefined(MwValue v) { return v == MW_VAL_UNDEFINED; }
static inline bool mw_is_bool(MwValue v) { return (v & ~8u) == MW_VAL_FALSE; }
static inline bool mw_is_true(MwValue v) { return v == MW_VAL_TRUE; }
static inline bool mw_is_false(MwValue v) { return v == MW_VAL_FALSE; }

/* 1-instruction branchless falsy test: matches ONLY null (0x00) and false (0x06) */
static inline bool mw_is_falsy(MwValue v) { return (v & ~6u) == 0u; }

static inline bool mw_is_int31(MwValue v) { return (v & 1u) != 0u; }
static inline bool mw_is_ram_obj(MwValue v) { return v != 0u && (v & 3u) == 0u; }
static inline bool mw_is_rom_obj(MwValue v) { return (v & 7u) == 2u; }
static inline bool mw_is_obj(MwValue v) { return mw_is_ram_obj(v) || mw_is_rom_obj(v); }
static inline bool mw_is_imm(MwValue v) { return (v & 7u) == 6u; }

static inline MwValue mw_bool_val(bool b) {
  return (MwValue)(MW_VAL_FALSE | ((uint32_t)(b ? 1u : 0u) << 3u));
}

static inline bool mw_as_bool(MwValue v) {
  MW_ASSERT(mw_is_bool(v));
  return v == MW_VAL_TRUE;
}

/* --- Inline 0..3-byte immediate strings --- */
static inline bool mw_is_inline_str(MwValue v) {
#if MW_OPT_INLINE_STR
  return (v & 0xE7u) == 0x26u;
#else
  MW_UNUSED(v);
  return false;
#endif
}

static inline uint32_t mw_inline_str_len(MwValue v) {
  MW_ASSERT(mw_is_inline_str(v));
  return (v >> 3u) & 3u;
}

static inline MwValue mw_make_inline_str1(uint8_t b0) {
  return (MwValue)(0x2Eu | ((uint32_t)b0 << 8u));
}

static inline MwValue mw_make_inline_str2(uint8_t b0, uint8_t b1) {
  return (MwValue)(0x36u | ((uint32_t)b0 << 8u) | ((uint32_t)b1 << 16u));
}

static inline MwValue mw_make_inline_str3(uint8_t b0, uint8_t b1, uint8_t b2) {
  return (MwValue)(0x3Eu | ((uint32_t)b0 << 8u) | ((uint32_t)b1 << 16u) | ((uint32_t)b2 << 24u));
}

static inline MwValue mw_make_inline_str(const uint8_t *bytes, size_t len) {
  MW_ASSERT(len <= 3u);
  if (len == 0u) { return MW_VAL_EMPTY_STR; }
  if (len == 1u) { return mw_make_inline_str1(bytes[0]); }
  if (len == 2u) { return mw_make_inline_str2(bytes[0], bytes[1]); }
  return mw_make_inline_str3(bytes[0], bytes[1], bytes[2]);
}

static inline uint32_t mw_inline_str_unpack(MwValue v, uint8_t out[4]) {
  uint32_t len = mw_inline_str_len(v);
  out[0] = (uint8_t)((v >> 8u) & 0xFFu);
  out[1] = (uint8_t)((v >> 16u) & 0xFFu);
  out[2] = (uint8_t)((v >> 24u) & 0xFFu);
  out[len] = 0u;
  return len;
}

/* --- Signed 31-bit integers (zero-UB encode/decode & zero-shift ops) --- */
static inline bool mw_fits_int31(int32_t n) {
  return n >= MW_INT31_MIN && n <= MW_INT31_MAX;
}

static inline MwValue mw_int31_val(int32_t n) {
  MW_ASSERT(mw_fits_int31(n));
  return (MwValue)(((uint32_t)n << 1u) | 1u);
}

static inline int32_t mw_as_int31(MwValue v) {
  MW_ASSERT(mw_is_int31(v));
  uint32_t u = (v >> 1u) | (v & 0x80000000u);
  int32_t out;
  memcpy(&out, &u, sizeof(out));
  return out;
}

/* Zero-shift checked int31 addition: returns true if result fits in int31 */
static inline bool mw_int31_add_checked(MwValue a, MwValue b, MwValue *out) {
  MW_ASSERT(mw_is_int31(a) && mw_is_int31(b));
  uint32_t a0 = a - 1u;
  uint32_t r = a0 + b;
  if (MW_UNLIKELY((((~(a0 ^ b)) & (a0 ^ r)) >> 31u) != 0u)) {
    return false;
  }
  *out = r;
  return true;
}

/* Zero-shift checked int31 subtraction: returns true if result fits in int31 */
static inline bool mw_int31_sub_checked(MwValue a, MwValue b, MwValue *out) {
  MW_ASSERT(mw_is_int31(a) && mw_is_int31(b));
  uint32_t b0 = b - 1u;
  uint32_t r = a - b0;
  if (MW_UNLIKELY((((a ^ b0) & (a ^ r)) >> 31u) != 0u)) {
    return false;
  }
  *out = r;
  return true;
}

/* Fast int31 multiplication (M0+ 32-bit fast guard + 64-bit exact fallback) */
static inline bool mw_int31_mul_checked(MwValue a, MwValue b, MwValue *out) {
  MW_ASSERT(mw_is_int31(a) && mw_is_int31(b));
  int32_t x = mw_as_int31(a);
  int32_t y = mw_as_int31(b);
  /* Catch -0.0 case (0 * negative or negative * 0 must produce -0.0 in Wren!) */
  if (MW_UNLIKELY((x == 0 && y < 0) || (y == 0 && x < 0))) {
    return false;
  }
#if defined(__ARM_ARCH_6M__) || defined(__ARM_ARCH_8M_BASE__) || \
    (defined(__riscv) && defined(__riscv_xlen) && (__riscv_xlen == 32)) || \
    defined(__XTENSA__)
  /* 32-bit fast guard avoids 64-bit __muldi3 / mulh pair on M0+, RV32, and Xtensa */
  if (MW_LIKELY((((uint32_t)(x + 16384) | (uint32_t)(y + 16384)) < 32768u))) {
    *out = mw_int31_val(x * y);
    return true;
  }
#endif
  int64_t p = (int64_t)x * (int64_t)y;
  if (MW_UNLIKELY(p < (int64_t)MW_INT31_MIN || p > (int64_t)MW_INT31_MAX)) {
    return false;
  }
  *out = mw_int31_val((int32_t)p);
  return true;
}

/* 1-instruction int31 negation: returns false for 0 (-0.0) and INT31_MIN (+2^30) */
static inline bool mw_int31_neg_checked(MwValue a, MwValue *out) {
  MW_ASSERT(mw_is_int31(a));
  if (MW_UNLIKELY((a & 0x7FFFFFFEu) == 0u)) {
    return false;
  }
  *out = 2u - a;
  return true;
}

/* Order-preserving tagged int31 comparisons (zero untagging!) */
static inline bool mw_int31_lt(MwValue a, MwValue b) {
  MW_ASSERT(mw_is_int31(a) && mw_is_int31(b));
  int32_t sa, sb;
  memcpy(&sa, &a, sizeof(sa));
  memcpy(&sb, &b, sizeof(sb));
  return sa < sb;
}

static inline bool mw_int31_le(MwValue a, MwValue b) {
  MW_ASSERT(mw_is_int31(a) && mw_is_int31(b));
  int32_t sa, sb;
  memcpy(&sa, &a, sizeof(sa));
  memcpy(&sb, &b, sizeof(sb));
  return sa <= sb;
}

/* --- RAM & ROM Arena Offsets --- */
static inline MwValue mw_ram_val(uint32_t byte_off) {
  MW_ASSERT(byte_off >= MW_HEAP_MIN_OFF && (byte_off & 3u) == 0u);
  return (MwValue)byte_off;
}

static inline uint32_t mw_as_ram_off(MwValue v) {
  MW_ASSERT(mw_is_ram_obj(v));
  return (uint32_t)v;
}

/* ROM XIP encoding: [rom_id:5 (bits 31..27) | word_off:24 (bits 26..3) | 010 (bits 2..0)]
 * Supports 32 mounted segments (0..31), each up to 64 MiB (4B-aligned byte offsets).
 */
static inline MwValue mw_rom_val(uint8_t rom_id, uint32_t byte_off) {
  MW_ASSERT(rom_id < 32u);
  MW_ASSERT(byte_off >= 4u && (byte_off & 3u) == 0u && byte_off < (64u * 1024u * 1024u));
  return (MwValue)(((uint32_t)rom_id << 27u) | ((byte_off << 1u) & 0x07FFFFF8u) | 2u);
}

static inline uint8_t mw_rom_seg(MwValue v) {
  MW_ASSERT(mw_is_rom_obj(v));
  return (uint8_t)(v >> 27u);
}

static inline uint32_t mw_rom_off(MwValue v) {
  MW_ASSERT(mw_is_rom_obj(v));
  return (v >> 1u) & 0x03FFFFFCu;
}

static inline MwValue mw_rom_stamp(MwValue v, uint8_t rom_id) {
  if (mw_is_rom_obj(v)) {
    return (MwValue)(v | ((uint32_t)rom_id << 27u));
  }
  return v;
}

#else /* MW_VALUE_BITS == 64 */

typedef uint64_t MwValue;

MW_STATIC_ASSERT(sizeof(MwValue) == 8u, mw_value_is_8_bytes);

#define MW_SIGN_BIT      ((uint64_t)0x8000000000000000ULL)
#define MW_QNAN          ((uint64_t)0x7FFC000000000000ULL)
#define MW_CANONICAL_NAN ((uint64_t)0x7FF8000000000000ULL)
#define MW_ROM_BIT       ((uint64_t)1ULL << 49u)
#define MW_OBJ_PREFIX    (MW_SIGN_BIT | MW_QNAN)

#define MW_VAL_NULL      (MW_QNAN | 1ULL)
#define MW_VAL_FALSE     (MW_QNAN | 2ULL)
#define MW_VAL_TRUE      (MW_QNAN | 3ULL)
#define MW_VAL_UNDEFINED (MW_QNAN | 4ULL)

#define MW_INT31_MIN ((int32_t)(-1073741824))
#define MW_INT31_MAX ((int32_t)(1073741823))

/* Minimum valid RAM heap byte offset (8B aligned in 64-bit mode) */
#define MW_HEAP_MIN_OFF 8u

static inline bool mw_is_null(MwValue v) { return v == MW_VAL_NULL; }
static inline bool mw_is_undefined(MwValue v) { return v == MW_VAL_UNDEFINED; }
static inline bool mw_is_bool(MwValue v) { return v == MW_VAL_FALSE || v == MW_VAL_TRUE; }
static inline bool mw_is_true(MwValue v) { return v == MW_VAL_TRUE; }
static inline bool mw_is_false(MwValue v) { return v == MW_VAL_FALSE; }
static inline bool mw_is_falsy(MwValue v) { return v == MW_VAL_NULL || v == MW_VAL_FALSE; }

static inline bool mw_is_double(MwValue v) { return (v & MW_QNAN) != MW_QNAN; }
static inline bool mw_is_int31(MwValue v) { MW_UNUSED(v); return false; }
static inline bool mw_is_inline_str(MwValue v) { MW_UNUSED(v); return false; }

static inline bool mw_is_obj(MwValue v) { return (v & MW_OBJ_PREFIX) == MW_OBJ_PREFIX; }
static inline bool mw_is_ram_obj(MwValue v) {
  return mw_is_obj(v) && ((v & MW_ROM_BIT) == 0ULL);
}
static inline bool mw_is_rom_obj(MwValue v) {
  return mw_is_obj(v) && ((v & MW_ROM_BIT) != 0ULL);
}

static inline MwValue mw_bool_val(bool b) { return b ? MW_VAL_TRUE : MW_VAL_FALSE; }
static inline bool mw_as_bool(MwValue v) {
  MW_ASSERT(mw_is_bool(v));
  return v == MW_VAL_TRUE;
}

static inline MwValue mw_double_val(double d) {
  uint64_t bits;
  memcpy(&bits, &d, sizeof(bits));
  /* Canonicalize any NaN so negative/signaling NaN payloads can never forge object tags */
  if (MW_UNLIKELY((bits & 0x7FF0000000000000ULL) == 0x7FF0000000000000ULL &&
                  (bits & 0x000FFFFFFFFFFFFFULL) != 0ULL)) {
    return MW_CANONICAL_NAN;
  }
  return bits;
}

static inline double mw_as_double(MwValue v) {
  MW_ASSERT(mw_is_double(v));
  double d;
  memcpy(&d, &v, sizeof(d));
  return d;
}

static inline MwValue mw_ram_val(uint32_t byte_off) {
  MW_ASSERT(byte_off >= MW_HEAP_MIN_OFF && (byte_off & 7u) == 0u);
  return MW_OBJ_PREFIX | (uint64_t)byte_off;
}

static inline uint32_t mw_as_ram_off(MwValue v) {
  MW_ASSERT(mw_is_ram_obj(v));
  return (uint32_t)(v & 0x0000FFFFFFFFFFFFULL);
}

static inline MwValue mw_rom_val(uint8_t rom_id, uint32_t byte_off) {
  MW_ASSERT(rom_id < 32u);
  MW_ASSERT(byte_off >= 4u && (byte_off & 3u) == 0u && byte_off < (64u * 1024u * 1024u));
  return MW_OBJ_PREFIX | MW_ROM_BIT | ((uint64_t)rom_id << 44u) | (uint64_t)byte_off;
}

static inline uint8_t mw_rom_seg(MwValue v) {
  MW_ASSERT(mw_is_rom_obj(v));
  return (uint8_t)((v >> 44u) & 0x1Fu);
}

static inline uint32_t mw_rom_off(MwValue v) {
  MW_ASSERT(mw_is_rom_obj(v));
  return (uint32_t)(v & 0x00000FFFFFFFFFFFULL);
}

static inline MwValue mw_rom_stamp(MwValue v, uint8_t rom_id) {
  if (mw_is_rom_obj(v)) {
    return v | ((uint64_t)rom_id << 44u);
  }
  return v;
}

#endif /* MW_VALUE_BITS */

/* ===========================================================================
 * Register Slot Union (4 bytes in 32-bit mode, 8 bytes in 64-bit mode)
 * Holds EITHER a tagged MwValue (in Ref partition) OR raw unboxed data (in Raw partition).
 * =========================================================================== */
typedef union {
  MwValue  val;
  int32_t  i32;
  uint32_t u32;
  float    f32;
#if MW_VALUE_BITS == 64
  double   f64;
  int64_t  i64;
#endif
} MwReg;

MW_STATIC_ASSERT(sizeof(MwReg) == sizeof(MwValue), mw_reg_matches_value_width);

/* ===========================================================================
 * ROM Segment 0 Fixed Built-in Singleton Offsets
 * Built into static const .rodata in src/core/mw_rom0.c (0 bytes SRAM).
 * =========================================================================== */
#define MW_ROM0_OFF_NEG_ZERO 8u
#define MW_ROM0_OFF_NAN      24u
#define MW_ROM0_OFF_POS_INF  40u
#define MW_ROM0_OFF_NEG_INF  56u
#define MW_ROM0_OFF_STR_OOM  72u

#if MW_VALUE_BITS == 32
#define MW_ROM_NEG_ZERO (mw_rom_val(0u, MW_ROM0_OFF_NEG_ZERO))
#define MW_ROM_NAN      (mw_rom_val(0u, MW_ROM0_OFF_NAN))
#define MW_ROM_POS_INF  (mw_rom_val(0u, MW_ROM0_OFF_POS_INF))
#define MW_ROM_NEG_INF  (mw_rom_val(0u, MW_ROM0_OFF_NEG_INF))
#else
static inline MwValue mw_val_neg_zero_64(void) { return 0x8000000000000000ULL; }
static inline MwValue mw_val_pos_inf_64(void)  { return 0x7FF0000000000000ULL; }
static inline MwValue mw_val_neg_inf_64(void)  { return 0xFFF0000000000000ULL; }
#define MW_ROM_NEG_ZERO (mw_val_neg_zero_64())
#define MW_ROM_NAN      (MW_CANONICAL_NAN)
#define MW_ROM_POS_INF  (mw_val_pos_inf_64())
#define MW_ROM_NEG_INF  (mw_val_neg_inf_64())
#endif

#define MW_ROM_STR_OOM (mw_rom_val(0u, MW_ROM0_OFF_STR_OOM))

#endif /* MW_VALUE_H */
