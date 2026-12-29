#include "mwren.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static uint8_t g_fuzz_arena[65536];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > 16384u) {
    return 0;
  }
  /* Copy into 4-byte aligned buffer so unaligned fuzzer inputs test alignment rejection too */
  static uint32_t aligned_buf[4096];
  MwConfig cfg;
  mw_config_init(&cfg);
  MwVM *vm = mw_vm_init_static(g_fuzz_arena, sizeof(g_fuzz_arena), &cfg);
  if (vm == NULL) {
    return 0;
  }
  mw_set_instruction_limit(vm, 20000u);
  /* Test raw unaligned input */
  (void)mw_load_bytecode(vm, data, size, 0u);
  /* Test aligned copy */
  if (size <= sizeof(aligned_buf)) {
    memcpy(aligned_buf, data, size);
    (void)mw_load_bytecode(vm, (const uint8_t *)aligned_buf, size, 0u);
  }
  mw_vm_free(vm);
  return 0;
}

#ifdef MW_FUZZ_STANDALONE
#include <stdio.h>
int main(void) {
  uint8_t noise[256];
  for (uint32_t s = 0u; s < 256u; s++) {
    for (uint32_t i = 0u; i < sizeof(noise); i++) {
      noise[i] = (uint8_t)((s * 131u + i * 37u) & 0xFFu);
    }
    if ((s & 3u) == 0u) {
      noise[0] = 'M'; noise[1] = 'W'; noise[2] = 'B'; noise[3] = 0u;
    }
    LLVMFuzzerTestOneInput(noise, (size_t)(s + 1u));
  }
  printf("fuzz_mwb_loader standalone smoke: OK\n");
  return 0;
}
#endif
