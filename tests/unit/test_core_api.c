#include "core/mw_core.h"
#include "mw_test.h"

#include <math.h>

static void test_freestanding_fmt_and_parse(void) {
  char buf[32];

  MW_CHECK_EQ_U32((uint32_t)mw_i32_to_str(0, buf), 1u);
  MW_CHECK(strcmp(buf, "0") == 0);
  MW_CHECK_EQ_U32((uint32_t)mw_i32_to_str(-42, buf), 3u);
  MW_CHECK(strcmp(buf, "-42") == 0);
  MW_CHECK(mw_i32_to_str(INT32_MIN, buf) == 11u && strcmp(buf, "-2147483648") == 0);

  MW_CHECK(mw_float_to_str(MW_F(0.0), buf) == 1u && strcmp(buf, "0") == 0);
  MW_CHECK(mw_float_to_str(-MW_F(0.0), buf) == 2u && strcmp(buf, "-0") == 0);
  MW_CHECK(mw_float_to_str((MwFloat)NAN, buf) == 3u && strcmp(buf, "nan") == 0);
  MW_CHECK(mw_float_to_str((MwFloat)INFINITY, buf) == 8u && strcmp(buf, "infinity") == 0);
  MW_CHECK(mw_float_to_str(-(MwFloat)INFINITY, buf) == 9u && strcmp(buf, "-infinity") == 0);
  (void)mw_float_to_str(MW_F(3.5), buf);
  MW_CHECK(strcmp(buf, "3.5") == 0);
  (void)mw_float_to_str(MW_F(-123.25), buf);
  MW_CHECK(strcmp(buf, "-123.25") == 0);
  (void)mw_float_to_str(MW_F(0.00001), buf);
  MW_CHECK(strcmp(buf, "1e-05") == 0);

  /* strtod-free parser */
  MwFloat parsed = MW_F(0.0);
  bool ovf = false;
  MW_CHECK(mw_str_to_num((const uint8_t *)"  -123.5  ", 10u, &parsed, &ovf) && !ovf);
  MW_CHECK(mw_fabs(parsed - MW_F(-123.5)) < MW_F(1e-5));
  MW_CHECK(mw_str_to_num((const uint8_t *)"0xdeadbeef", 10u, &parsed, &ovf) && !ovf);
  MW_CHECK(mw_str_to_num((const uint8_t *)"2.5e3", 5u, &parsed, &ovf) && !ovf);
  MW_CHECK(mw_fabs(parsed - MW_F(2500.0)) < MW_F(1e-3));
  MW_CHECK(!mw_str_to_num((const uint8_t *)"12abc", 5u, &parsed, &ovf));
  MW_CHECK(!mw_str_to_num((const uint8_t *)"1e500", 5u, &parsed, &ovf) && ovf);
}

static void test_utf8_and_o1_stack_find(void) {
  /* Pure ASCII + mixed UTF-8 (2B e-acute + 3B euro + 4B emoji) */
  const uint8_t mix[] = {
    'h', 'e', 'l', 'l', 'o', ' ',
    0xC3u, 0xA9u,                    /* U+00E9 */
    0xE2u, 0x82u, 0xACu,             /* U+20AC */
    0xF0u, 0x9Fu, 0x98u, 0x80u,      /* U+1F600 */
    '!'
  };
  MW_CHECK_EQ_U32(mw_utf8_count(mix, (uint32_t)sizeof(mix), false), 10u);
  MW_CHECK_EQ_U32(mw_utf8_count((const uint8_t *)"abcdefgh", 8u, true), 8u);

  uint8_t enc[4];
  MW_CHECK_EQ_U32(mw_utf8_encode(0x1F600u, enc), 4u);
  uint32_t step = 0u;
  MW_CHECK_EQ_I32(mw_utf8_decode(enc, 4u, &step), 0x1F600);
  MW_CHECK_EQ_U32(step, 4u);

  MW_CHECK_EQ_I32(mw_bytes_find((const uint8_t *)"abc_def_ghi", 11u, (const uint8_t *)"def", 3u, 0u), 4);
  MW_CHECK_EQ_I32(mw_bytes_find((const uint8_t *)"abc_def_ghi", 11u, (const uint8_t *)"xyz", 3u, 0u), -1);
  MW_CHECK_EQ_I32(mw_bytes_find((const uint8_t *)"aaaaab", 6u, (const uint8_t *)"aab", 3u, 0u), 3);
}

#if MW_OPT_BYTEBUFFER
static void test_bytebuffer_endian_slice_and_dma_detach(void) {
  uint8_t arena[32768];
  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), NULL);
  MW_CHECK(vm != NULL);
  MW_CHECK(mw_ensure_slots(vm, 4));

  /* 1. Owned ByteBuffer: write LE & BE u16/i16/u32/f32 at unaligned offsets */
  uint8_t *p = mw_set_slot_new_bytebuffer(vm, 0, 16u);
  MW_CHECK(p != NULL);
  MwHandle *h_owned = mw_get_slot_handle(vm, 0);
  MW_CHECK(h_owned != NULL);

  MW_CHECK(mw_bb_write_int(vm, h_owned->value, 1u, 2u, false, 0x1234u));
  MW_CHECK(mw_bb_write_int(vm, h_owned->value, 3u, 2u, true, 0xFFE0u)); /* -32 signed */
  MW_CHECK(mw_bb_write_int(vm, h_owned->value, 5u, 4u, true, 0xDEADBEEFu));
  MW_CHECK(mw_bb_write_f32(vm, h_owned->value, 9u, false, 3.25f));

  int32_t s16 = 0;
  uint32_t u16 = 0u, u32 = 0u;
  float f32 = 0.0f;
  MW_CHECK(mw_bb_read_int(vm, h_owned->value, 1u, 2u, false, false, NULL, &u16));
  MW_CHECK_EQ_U32(u16, 0x1234u);
  MW_CHECK(mw_bb_read_int(vm, h_owned->value, 3u, 2u, true, true, &s16, NULL));
  MW_CHECK_EQ_I32(s16, -32);
  MW_CHECK(mw_bb_read_int(vm, h_owned->value, 5u, 4u, false, true, NULL, &u32));
  MW_CHECK_EQ_U32(u32, 0xDEADBEEFu);
  MW_CHECK(mw_bb_read_f32(vm, h_owned->value, 9u, false, &f32));
  MW_CHECK(fabsf(f32 - 3.25f) < 1e-6f);

  /* Zero-copy slice */
  MwValue slice = MW_VAL_NULL;
  MW_CHECK(mw_bb_slice(vm, h_owned->value, 5u, 4u, &slice));
  MW_CHECK(mw_bb_read_int(vm, slice, 0u, 4u, false, true, NULL, &u32));
  MW_CHECK_EQ_U32(u32, 0xDEADBEEFu);

  /* 2. Zero-copy DMA ping-pong view + UAF-safe detach */
  uint8_t dma_a[8] = { 0x11u, 0x22u, 0x33u, 0x44u, 0u, 0u, 0u, 0u };
  uint8_t dma_b[8] = { 0xAAu, 0xBBu, 0xCCu, 0xDDu, 0u, 0u, 0u, 0u };
  MW_CHECK(mw_set_slot_bytebuffer_view(vm, 1, dma_a, sizeof(dma_a), MW_VIEW_RW));
  MwHandle *h_dma = mw_get_slot_handle(vm, 1);
  MW_CHECK(h_dma != NULL);
  MW_CHECK(mw_bb_read_int(vm, h_dma->value, 0u, 4u, false, true, NULL, &u32));
  MW_CHECK_EQ_U32(u32, 0x11223344u);

  /* 3-cycle ping-pong DMA swap (0 heap allocs!) */
  MW_CHECK(mw_update_bytebuffer_view(vm, h_dma, dma_b, sizeof(dma_b)));
  MW_CHECK(mw_bb_read_int(vm, h_dma->value, 0u, 4u, false, true, NULL, &u32));
  MW_CHECK_EQ_U32(u32, 0xAABBCCDDu);

  /* Detach: subsequent reads/writes MUST fail cleanly (zero UAF!) */
  mw_detach_bytebuffer_view(vm, h_dma);
  MW_CHECK(!mw_bb_read_int(vm, h_dma->value, 0u, 1u, false, false, NULL, &u32));
  MW_CHECK(mw_get_slot_bytebuffer(vm, 1, NULL) == NULL);

  mw_release_handle(vm, h_owned);
  mw_release_handle(vm, h_dma);
  mw_collect_garbage(vm);
  MW_CHECK(mw_heap_verify(vm));
  mw_vm_free(vm);
}
#endif /* MW_OPT_BYTEBUFFER */

static void test_well512_and_multi_vm_isolation(void) {
  MwWell512 r1, r2;
  mw_well512_seed(&r1, 12345u);
  mw_well512_seed(&r2, 12345u);
  for (int i = 0; i < 32; i++) {
    MW_CHECK_EQ_U32(mw_well512_next(&r1), mw_well512_next(&r2));
  }

  /* Two simultaneous independent VMs on static arenas (verifies zero mutable globals!) */
  uint8_t arena1[16384];
  uint8_t arena2[16384];
  MwConfig cfg1, cfg2;
  mw_config_init(&cfg1);
  mw_config_init(&cfg2);
  cfg1.max_handles = 8u;
  cfg2.max_handles = 8u;

  MwVM *vm1 = mw_vm_init_static(arena1, sizeof(arena1), &cfg1);
  MwVM *vm2 = mw_vm_init_static(arena2, sizeof(arena2), &cfg2);
  MW_CHECK(vm1 != NULL && vm2 != NULL);

  MW_CHECK(mw_ensure_slots(vm1, 4) && mw_ensure_slots(vm2, 4));
  MW_CHECK(mw_set_slot_string(vm1, 0, "vm_one_isolated"));
  MW_CHECK(mw_set_slot_u32(vm1, 1, 0xDEADBEEFu));
  MW_CHECK(mw_set_slot_string(vm2, 0, "vm_two_isolated"));
  MW_CHECK(mw_set_slot_int(vm2, 1, -123456));

  mw_collect_garbage(vm1);
  mw_collect_garbage(vm2);

  size_t l1 = 0u, l2 = 0u;
  MW_CHECK(strcmp(mw_get_slot_bytes(vm1, 0, &l1), "vm_one_isolated") == 0 && l1 == 15u);
  MW_CHECK_EQ_U32(mw_get_slot_u32(vm1, 1), 0xDEADBEEFu);
  MW_CHECK(strcmp(mw_get_slot_bytes(vm2, 0, &l2), "vm_two_isolated") == 0 && l2 == 15u);
  MW_CHECK_EQ_I32(mw_get_slot_int(vm2, 1), -123456);

  /* Verify 0..3-byte inline strings work cleanly in mw_get_slot_bytes() */
  MW_CHECK(mw_set_slot_string(vm1, 2, "a"));
  MW_CHECK(mw_set_slot_string(vm1, 3, "xyz"));
  size_t la = 99u, lxyz = 99u;
  MW_CHECK(strcmp(mw_get_slot_bytes(vm1, 2, &la), "a") == 0 && la == 1u);
  MW_CHECK(strcmp(mw_get_slot_bytes(vm1, 3, &lxyz), "xyz") == 0 && lxyz == 3u);

  MW_CHECK(mw_heap_verify(vm1) && mw_heap_verify(vm2));
  mw_vm_free(vm1);
  mw_vm_free(vm2);
}

int main(void) {
  printf("Running test_core_api (BITS=%d, FLOAT64=%d, STRESS_GC=%d)...\n",
         MW_VALUE_BITS, MW_OPT_FLOAT64, MW_STRESS_GC);
  MW_RUN_TEST(test_freestanding_fmt_and_parse);
  MW_RUN_TEST(test_utf8_and_o1_stack_find);
#if MW_OPT_BYTEBUFFER
  MW_RUN_TEST(test_bytebuffer_endian_slice_and_dma_detach);
#endif
  MW_RUN_TEST(test_well512_and_multi_vm_isolation);
  printf("test_core_api: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
