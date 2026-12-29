#include "compiler/mw_compiler.h"
#include "vm/mw_mwb.h"
#include "mw_test.h"

#include <stdlib.h>

#if defined(__unix__) || defined(__APPLE__)
#include <sys/mman.h>
#define MW_HAVE_MMAP 1
#else
#define MW_HAVE_MMAP 0
#endif

#if MW_OPT_COMPILER

static char g_xip_out[512];
static size_t g_xip_len = 0u;

static void xip_write(MwVM *vm, const char *text, size_t len) {
  MW_UNUSED(vm);
  if (g_xip_len + len < sizeof(g_xip_out)) {
    memcpy(g_xip_out + g_xip_len, text, len);
    g_xip_len += len;
    g_xip_out[g_xip_len] = '\0';
  }
}

static void test_mwb_xip_prot_read_execution(void) {
  /* Compile a rich program (classes + inheritance + closures + #!strict typed math) into .mwb */
  const char *src =
      "class Accum {\n"
      "  construct new(start) { _v = start }\n"
      "  add(x) { _v = _v + x }\n"
      "  val { _v }\n"
      "}\n"
      "class Math {\n"
      "  static sumTo(n: Int) -> Int {\n"
      "    var acc: Int = 0\n"
      "    for (i: Int in 0...n) { acc = acc + i }\n"
      "    return acc\n"
      "  }\n"
      "}\n"
      "var a = Accum.new(10)\n"
      "a.add(32)\n"
      "var inc = Fn.new { |x| x + 1 }\n"
      "System.print(a.val)\n"
      "System.print(inc.call(99))\n"
      "System.print(Math.sumTo(100))\n";

  static uint8_t compile_arena[131072];
  MwVM *cvm = mw_vm_init_static(compile_arena, sizeof(compile_arena), NULL);
  MW_CHECK(cvm != NULL);

  MwValue root_fn = MW_VAL_NULL;
  MW_CHECK_EQ_U32(mw_compile_source(cvm, "xip_test", src, strlen(src), &root_fn), MW_RESULT_OK);

  static uint8_t mwb_buf[32768];
  size_t mwb_len = 0u;
  MW_CHECK_EQ_U32(mw_mwb_emit(cvm, root_fn, mwb_buf, sizeof(mwb_buf), &mwb_len), MW_RESULT_OK);
  MW_CHECK(mwb_len >= MW_MWB_DATA_MIN_OFF && (mwb_len & 3u) == 0u);
  MW_CHECK_EQ_U32(mw_mwb_verify(mwb_buf, mwb_len), MW_RESULT_OK);
  mw_vm_free(cvm);

  /* Execute directly from hardware-enforced PROT_READ memory (any Flash write -> SIGSEGV!) */
  const void *ro_ptr = mwb_buf;
#if MW_HAVE_MMAP
  size_t map_len = (mwb_len + 4095u) & ~(size_t)4095u;
  void *mapped = mmap(NULL, map_len, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
  MW_CHECK(mapped != MAP_FAILED);
  memcpy(mapped, mwb_buf, mwb_len);
  MW_CHECK(mprotect(mapped, map_len, PROT_READ) == 0);
  ro_ptr = mapped;
#endif

  static uint8_t run_arena[65536];
  MwConfig cfg;
  mw_config_init(&cfg);
  cfg.write_fn = xip_write;
  g_xip_len = 0u;
  g_xip_out[0] = '\0';

  MwVM *rvm = mw_vm_init_static(run_arena, sizeof(run_arena), &cfg);
  MW_CHECK(rvm != NULL);
  MW_CHECK_EQ_U32(mw_load_bytecode(rvm, (const uint8_t *)ro_ptr, mwb_len, 0u), MW_RESULT_OK);
  MW_CHECK(strcmp(g_xip_out, "42\n100\n4950\n") == 0);
  mw_vm_free(rvm);

#if MW_HAVE_MMAP
  munmap(mapped, map_len);
#endif
}

static void test_mwb_verifier_rejects_malicious_images(void) {
  static uint8_t arena[131072];
  MwVM *vm = mw_vm_init_static(arena, sizeof(arena), NULL);
  MW_CHECK(vm != NULL);

  const char *src = "#!strict\nvar x: Int = 1 + 2\nSystem.print(x)\n";
  MwValue root_fn = MW_VAL_NULL;
  MW_CHECK_EQ_U32(mw_compile_source(vm, "v", src, strlen(src), &root_fn), MW_RESULT_OK);

  static uint8_t good[16384];
  static uint8_t bad[16384];
  size_t len = 0u;
  MW_CHECK_EQ_U32(mw_mwb_emit(vm, root_fn, good, sizeof(good), &len), MW_RESULT_OK);
  MW_CHECK_EQ_U32(mw_mwb_verify(good, len), MW_RESULT_OK);

  /* 1. NULL / truncated / unaligned */
  MW_CHECK_EQ_U32(mw_mwb_verify(NULL, len), MW_RESULT_INVALID_BYTECODE);
  MW_CHECK_EQ_U32(mw_mwb_verify(good, 16u), MW_RESULT_INVALID_BYTECODE);
  MW_CHECK_EQ_U32(mw_mwb_verify(good, len - 1u), MW_RESULT_INVALID_BYTECODE);
  MW_CHECK_EQ_U32(mw_mwb_verify(good + 1u, len - 4u), MW_RESULT_INVALID_BYTECODE);

  /* 2. Corrupted magic */
  memcpy(bad, good, len);
  bad[0] = 'X';
  MW_CHECK_EQ_U32(mw_mwb_verify(bad, len), MW_RESULT_INVALID_BYTECODE);

  /* 3. Single-bit CRC32 tamper */
  memcpy(bad, good, len);
  bad[len - 4u] ^= 0x01u;
  MW_CHECK_EQ_U32(mw_mwb_verify(bad, len), MW_RESULT_INVALID_BYTECODE);

  /* 4. Out-of-bounds jump target (with recomputed valid CRC32!) */
  memcpy(bad, good, len);
  MwMwbHeader hdr;
  memcpy(&hdr, bad, sizeof(hdr));
  const MwObjFn *fn = (const MwObjFn *)(bad + hdr.entry_fn_off);
  uint32_t code_off = mw_rom_off(fn->code) + (uint32_t)sizeof(MwObjRawBytes);
  /* Inject `JMP +9999` as first instruction */
  mw_write_u32_le(bad + code_off, mw_enc_se(MW_OP_JMP, 9999));
  hdr.crc32 = mw_crc32(bad + 16u, len - 16u);
  memcpy(bad, &hdr, sizeof(hdr));
  MW_CHECK_EQ_U32(mw_mwb_verify(bad, len), MW_RESULT_INVALID_BYTECODE);

  /* 5. Inverted-Partition Raw/Ref violation (LOAD_I32_IMM into a REF register!) */
  memcpy(bad, good, len);
  uint8_t ref_reg = fn->num_raw_regs;
  mw_write_u32_le(bad + code_off, mw_enc_asd(MW_OP_LOAD_I32_IMM, ref_reg, 42));
  hdr.crc32 = mw_crc32(bad + 16u, len - 16u);
  memcpy(bad, &hdr, sizeof(hdr));
  MW_CHECK_EQ_U32(mw_mwb_verify(bad, len), MW_RESULT_INVALID_BYTECODE);

  /* 6. Invalid opcode (>= MW_OP_COUNT) */
  memcpy(bad, good, len);
  mw_write_u32_le(bad + code_off, 0x000000FFu);
  hdr.crc32 = mw_crc32(bad + 16u, len - 16u);
  memcpy(bad, &hdr, sizeof(hdr));
  MW_CHECK_EQ_U32(mw_mwb_verify(bad, len), MW_RESULT_INVALID_BYTECODE);

  mw_vm_free(vm);
}

int main(void) {
  printf("Running test_mwb_verifier (BITS=%d, FLOAT64=%d, STRESS_GC=%d)...\n",
         MW_VALUE_BITS, MW_OPT_FLOAT64, MW_STRESS_GC);
  MW_RUN_TEST(test_mwb_xip_prot_read_execution);
  MW_RUN_TEST(test_mwb_verifier_rejects_malicious_images);
  printf("test_mwb_verifier: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}

#else
static void test_vm_only_verifier(void) {
  /* Even when MW_OPT_COMPILER=0, mw_mwb_verify must reject bad buffers cleanly! */
  uint8_t garbage[128];
  memset(garbage, 0xAA, sizeof(garbage));
  MW_CHECK_EQ_U32(mw_mwb_verify(garbage, sizeof(garbage)), MW_RESULT_INVALID_BYTECODE);
}

int main(void) {
  MW_RUN_TEST(test_vm_only_verifier);
  printf("test_mwb_verifier (VM-only): %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
#endif
