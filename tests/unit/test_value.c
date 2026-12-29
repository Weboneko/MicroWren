#include "mem/mw_mem.h"
#include "mw_test.h"

#include <math.h>

static void test_common_bit_ops(void) {
  MW_CHECK_EQ_U32(mw_popcount32(0u), 0u);
  MW_CHECK_EQ_U32(mw_popcount32(1u), 1u);
  MW_CHECK_EQ_U32(mw_popcount32(0xFFFFFFFFu), 32u);
  MW_CHECK_EQ_U32(mw_popcount32(0xA5A55A5Au), 16u);

  MW_CHECK_EQ_U32(mw_ctz32(1u), 0u);
  MW_CHECK_EQ_U32(mw_ctz32(2u), 1u);
  MW_CHECK_EQ_U32(mw_ctz32(0x80000000u), 31u);
  MW_CHECK_EQ_U32(mw_ctz32(0x00100000u), 20u);

  /* IEEE 802.3 CRC32 standard check vector: "123456789" -> 0xCBF43926 */
  const uint8_t vec[9] = { '1', '2', '3', '4', '5', '6', '7', '8', '9' };
  MW_CHECK_EQ_U32(mw_crc32(vec, 9u), 0xCBF43926u);
}

static void test_swar_hash_and_ascii(void) {
  bool is_ascii = false;
  uint32_t h0 = mw_hash_bytes_ascii((const uint8_t *)"", 0u, &is_ascii);
  MW_CHECK(is_ascii);
  uint32_t h1 = mw_hash_bytes_ascii((const uint8_t *)"hello", 5u, &is_ascii);
  MW_CHECK(is_ascii);
  uint32_t h2 = mw_hash_bytes_ascii((const uint8_t *)"hello!", 6u, &is_ascii);
  MW_CHECK(is_ascii);
  MW_CHECK(h0 != h1);
  MW_CHECK(h1 != h2);

  /* Non-ASCII in body and in 1/2/3-byte tails */
  const uint8_t utf8_body[] = { 'a', 'b', 'c', 0xC3u, 0xA9u, 'z' };
  (void)mw_hash_bytes_ascii(utf8_body, sizeof(utf8_body), &is_ascii);
  MW_CHECK(!is_ascii);

  const uint8_t utf8_tail1[] = { 'a', 'b', 'c', 'd', 0x80u };
  (void)mw_hash_bytes_ascii(utf8_tail1, sizeof(utf8_tail1), &is_ascii);
  MW_CHECK(!is_ascii);

  const uint8_t utf8_tail2[] = { 'a', 'b', 'c', 'd', 'e', 0xFFu };
  (void)mw_hash_bytes_ascii(utf8_tail2, sizeof(utf8_tail2), &is_ascii);
  MW_CHECK(!is_ascii);

  const uint8_t utf8_tail3[] = { 'a', 'b', 'c', 'd', 'e', 'f', 0xFEu };
  (void)mw_hash_bytes_ascii(utf8_tail3, sizeof(utf8_tail3), &is_ascii);
  MW_CHECK(!is_ascii);
}

static void test_value_tags_disjoint(void) {
  MW_CHECK(mw_is_null(MW_VAL_NULL));
  MW_CHECK(!mw_is_bool(MW_VAL_NULL));
  MW_CHECK(!mw_is_int31(MW_VAL_NULL));
  MW_CHECK(!mw_is_obj(MW_VAL_NULL));
  MW_CHECK(!mw_is_inline_str(MW_VAL_NULL));
  MW_CHECK(mw_is_falsy(MW_VAL_NULL));

  MW_CHECK(mw_is_bool(MW_VAL_FALSE));
  MW_CHECK(mw_is_false(MW_VAL_FALSE));
  MW_CHECK(!mw_as_bool(MW_VAL_FALSE));
  MW_CHECK(mw_is_falsy(MW_VAL_FALSE));
  MW_CHECK(!mw_is_obj(MW_VAL_FALSE));

  MW_CHECK(mw_is_bool(MW_VAL_TRUE));
  MW_CHECK(mw_is_true(MW_VAL_TRUE));
  MW_CHECK(mw_as_bool(MW_VAL_TRUE));
  MW_CHECK(!mw_is_falsy(MW_VAL_TRUE));
  MW_CHECK(!mw_is_obj(MW_VAL_TRUE));

  MW_CHECK(mw_bool_val(false) == MW_VAL_FALSE);
  MW_CHECK(mw_bool_val(true) == MW_VAL_TRUE);

  MW_CHECK(mw_is_undefined(MW_VAL_UNDEFINED));
  MW_CHECK(!mw_is_null(MW_VAL_UNDEFINED));
  MW_CHECK(!mw_is_bool(MW_VAL_UNDEFINED));
  MW_CHECK(!mw_is_obj(MW_VAL_UNDEFINED));

  /* RAM object tags */
  MwValue r8 = mw_ram_val(8u);
  MwValue r4096 = mw_ram_val(4096u);
  MW_CHECK(mw_is_ram_obj(r8) && mw_is_obj(r8) && !mw_is_rom_obj(r8));
  MW_CHECK(!mw_is_falsy(r8));
  MW_CHECK_EQ_U32(mw_as_ram_off(r8), 8u);
  MW_CHECK_EQ_U32(mw_as_ram_off(r4096), 4096u);

  /* ROM object tags across segments 0..31 */
  for (uint8_t seg = 0u; seg < 32u; seg++) {
    uint32_t off = 16u + (uint32_t)seg * 1024u;
    MwValue rv = mw_rom_val(seg, off);
    MW_CHECK(mw_is_rom_obj(rv) && mw_is_obj(rv) && !mw_is_ram_obj(rv));
    MW_CHECK(!mw_is_falsy(rv));
    MW_CHECK_EQ_U32(mw_rom_seg(rv), seg);
    MW_CHECK_EQ_U32(mw_rom_off(rv), off);
  }

  /* Zero-copy ROM stamping */
  MwValue unstamped = mw_rom_val(0u, 256u);
  MwValue stamped = mw_rom_stamp(unstamped, 17u);
  MW_CHECK_EQ_U32(mw_rom_seg(stamped), 17u);
  MW_CHECK_EQ_U32(mw_rom_off(stamped), 256u);
  MW_CHECK(mw_rom_stamp(MW_VAL_NULL, 5u) == MW_VAL_NULL);
  MW_CHECK(mw_rom_stamp(MW_VAL_TRUE, 5u) == MW_VAL_TRUE);
}

#if MW_VALUE_BITS == 32
static void test_int31_boundaries_and_arith(void) {
  const int32_t samples[] = {
    0, 1, -1, 2, -2, 42, -42, 16383, -16384, 32767, -32768,
    MW_INT31_MAX - 1, MW_INT31_MAX, MW_INT31_MIN + 1, MW_INT31_MIN
  };
  for (size_t i = 0u; i < sizeof(samples) / sizeof(samples[0]); i++) {
    MwValue v = mw_int31_val(samples[i]);
    MW_CHECK(mw_is_int31(v));
    MW_CHECK(!mw_is_falsy(v));
    MW_CHECK(!mw_is_obj(v));
    MW_CHECK(!mw_is_inline_str(v));
    MW_CHECK_EQ_I32(mw_as_int31(v), samples[i]);
  }

  /* Add: exact & overflow boundaries */
  MwValue out = 0u;
  MW_CHECK(mw_int31_add_checked(mw_int31_val(100), mw_int31_val(-42), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), 58);
  MW_CHECK(mw_int31_add_checked(mw_int31_val(MW_INT31_MAX), mw_int31_val(0), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), MW_INT31_MAX);
  MW_CHECK(mw_int31_add_checked(mw_int31_val(MW_INT31_MIN), mw_int31_val(0), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), MW_INT31_MIN);
  MW_CHECK(!mw_int31_add_checked(mw_int31_val(MW_INT31_MAX), mw_int31_val(1), &out));
  MW_CHECK(!mw_int31_add_checked(mw_int31_val(MW_INT31_MIN), mw_int31_val(-1), &out));
  MW_CHECK(mw_int31_add_checked(mw_int31_val(MW_INT31_MAX), mw_int31_val(MW_INT31_MIN), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), -1);

  /* Sub: exact & overflow boundaries */
  MW_CHECK(mw_int31_sub_checked(mw_int31_val(10), mw_int31_val(25), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), -15);
  MW_CHECK(mw_int31_sub_checked(mw_int31_val(-1), mw_int31_val(MW_INT31_MIN), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), MW_INT31_MAX);
  MW_CHECK(!mw_int31_sub_checked(mw_int31_val(0), mw_int31_val(MW_INT31_MIN), &out));
  MW_CHECK(!mw_int31_sub_checked(mw_int31_val(MW_INT31_MIN), mw_int31_val(1), &out));

  /* Mul: exact, overflow, and -0.0 trap */
  MW_CHECK(mw_int31_mul_checked(mw_int31_val(1234), mw_int31_val(-567), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), -699678);
  MW_CHECK(mw_int31_mul_checked(mw_int31_val(0), mw_int31_val(5), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), 0);
  MW_CHECK(!mw_int31_mul_checked(mw_int31_val(0), mw_int31_val(-5), &out));
  MW_CHECK(!mw_int31_mul_checked(mw_int31_val(-5), mw_int31_val(0), &out));
  MW_CHECK(!mw_int31_mul_checked(mw_int31_val(40000), mw_int31_val(40000), &out));

  /* Neg: catches BOTH 0 (-0.0) and INT31_MIN (+2^30) */
  MW_CHECK(mw_int31_neg_checked(mw_int31_val(42), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), -42);
  MW_CHECK(mw_int31_neg_checked(mw_int31_val(-MW_INT31_MAX), &out));
  MW_CHECK_EQ_I32(mw_as_int31(out), MW_INT31_MAX);
  MW_CHECK(!mw_int31_neg_checked(mw_int31_val(0), &out));
  MW_CHECK(!mw_int31_neg_checked(mw_int31_val(MW_INT31_MIN), &out));

  /* Comparisons */
  MW_CHECK(mw_int31_lt(mw_int31_val(MW_INT31_MIN), mw_int31_val(MW_INT31_MAX)));
  MW_CHECK(mw_int31_lt(mw_int31_val(-1), mw_int31_val(0)));
  MW_CHECK(!mw_int31_lt(mw_int31_val(0), mw_int31_val(0)));
  MW_CHECK(mw_int31_le(mw_int31_val(0), mw_int31_val(0)));
}

static void test_inline_short_strings(void) {
  uint8_t buf[4];

  MW_CHECK(mw_is_inline_str(MW_VAL_EMPTY_STR));
  MW_CHECK(!mw_is_falsy(MW_VAL_EMPTY_STR));
  MW_CHECK_EQ_U32(mw_inline_str_len(MW_VAL_EMPTY_STR), 0u);
  MW_CHECK_EQ_U32(mw_inline_str_unpack(MW_VAL_EMPTY_STR, buf), 0u);
  MW_CHECK(buf[0] == '\0');

  /* Every single 1-byte raw value 0x00..0xFF including NUL and high bytes */
  for (uint32_t b = 0u; b < 256u; b++) {
    MwValue s1 = mw_make_inline_str1((uint8_t)b);
    MW_CHECK(mw_is_inline_str(s1));
    MW_CHECK(!mw_is_falsy(s1));
    MW_CHECK(!mw_is_bool(s1));
    MW_CHECK(!mw_is_obj(s1));
    MW_CHECK(!mw_is_int31(s1));
    MW_CHECK_EQ_U32(mw_inline_str_unpack(s1, buf), 1u);
    MW_CHECK_EQ_U32(buf[0], b);
    MW_CHECK_EQ_U32(buf[1], 0u);
  }

  /* 2-byte & 3-byte UTF-8 / raw bytes */
  const uint8_t s2b[2] = { 0xC3u, 0xA9u };
  MwValue s2 = mw_make_inline_str(s2b, 2u);
  MW_CHECK(mw_is_inline_str(s2));
  MW_CHECK_EQ_U32(mw_inline_str_unpack(s2, buf), 2u);
  MW_CHECK(memcmp(buf, s2b, 2u) == 0 && buf[2] == 0u);

  const uint8_t s3b[3] = { 0xE2u, 0x82u, 0xACu }; /* Euro sign U+20AC */
  MwValue s3 = mw_make_inline_str(s3b, 3u);
  MW_CHECK(mw_is_inline_str(s3));
  MW_CHECK_EQ_U32(mw_inline_str_unpack(s3, buf), 3u);
  MW_CHECK(memcmp(buf, s3b, 3u) == 0 && buf[3] == 0u);
}
#else
static void test_nan_boxing_64(void) {
  MwValue z = mw_double_val(0.0);
  MwValue nz = mw_double_val(-0.0);
  MW_CHECK(mw_is_double(z) && mw_is_double(nz));
  MW_CHECK(z != nz); /* Preserves -0.0 sign bit */
  MW_CHECK(mw_as_double(z) == mw_as_double(nz));

  /* Negative / signaling NaNs MUST canonicalize and never collide with MW_OBJ_PREFIX */
  uint64_t hostile_nan_bits = 0xFFFC000000001234ULL;
  double hostile_nan;
  memcpy(&hostile_nan, &hostile_nan_bits, sizeof(hostile_nan));
  MwValue safe = mw_double_val(hostile_nan);
  MW_CHECK(mw_is_double(safe));
  MW_CHECK(!mw_is_obj(safe));
  MW_CHECK(safe == MW_CANONICAL_NAN);
}
#endif

static void test_rom0_singletons(void) {
  uint8_t arena[8192];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

#if MW_VALUE_BITS == 32
  const MwObjNum *nz = (const MwObjNum *)mw_as_obj(vm, MW_ROM_NEG_ZERO);
  const MwObjNum *nn = (const MwObjNum *)mw_as_obj(vm, MW_ROM_NAN);
  const MwObjNum *pi = (const MwObjNum *)mw_as_obj(vm, MW_ROM_POS_INF);
  const MwObjNum *ni = (const MwObjNum *)mw_as_obj(vm, MW_ROM_NEG_INF);

  MwFloat f_nz = mw_obj_num_get_float(nz);
  MwFloat f_nn = mw_obj_num_get_float(nn);
  MwFloat f_pi = mw_obj_num_get_float(pi);
  MwFloat f_ni = mw_obj_num_get_float(ni);

  MW_CHECK(f_nz == MW_F(0.0) && signbit(f_nz) != 0);
  MW_CHECK(isnan(f_nn) != 0);
  MW_CHECK(isinf(f_pi) != 0 && f_pi > MW_F(0.0));
  MW_CHECK(isinf(f_ni) != 0 && f_ni < MW_F(0.0));
#else
  MW_CHECK(mw_as_double(MW_ROM_NEG_ZERO) == 0.0 && signbit(mw_as_double(MW_ROM_NEG_ZERO)) != 0);
  MW_CHECK(isnan(mw_as_double(MW_ROM_NAN)) != 0);
  MW_CHECK(isinf(mw_as_double(MW_ROM_POS_INF)) != 0 && mw_as_double(MW_ROM_POS_INF) > 0.0);
  MW_CHECK(isinf(mw_as_double(MW_ROM_NEG_INF)) != 0 && mw_as_double(MW_ROM_NEG_INF) < 0.0);
#endif

  const MwObjString *oom = (const MwObjString *)mw_as_obj(vm, MW_ROM_STR_OOM);
  MW_CHECK_EQ_U32(mw_hdr_type(oom->hdr), MW_OBJ_STRING);
  MW_CHECK_EQ_U32(mw_str_len(oom), 14u);
  MW_CHECK(memcmp(mw_str_bytes(oom), "Out of memory.", 15u) == 0);
  bool oom_ascii = false;
  MW_CHECK_EQ_U32(oom->hash, mw_hash_bytes_ascii((const uint8_t *)"Out of memory.", 14u, &oom_ascii));
  MW_CHECK(oom_ascii);

  mw_arena_destroy_vm(vm);
}

int main(void) {
  printf("Running test_value (MW_VALUE_BITS=%d, FLOAT64=%d)...\n", MW_VALUE_BITS, MW_OPT_FLOAT64);
  MW_RUN_TEST(test_common_bit_ops);
  MW_RUN_TEST(test_swar_hash_and_ascii);
  MW_RUN_TEST(test_value_tags_disjoint);
#if MW_VALUE_BITS == 32
  MW_RUN_TEST(test_int31_boundaries_and_arith);
  MW_RUN_TEST(test_inline_short_strings);
#else
  MW_RUN_TEST(test_nan_boxing_64);
#endif
  MW_RUN_TEST(test_rom0_singletons);
  printf("test_value: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
