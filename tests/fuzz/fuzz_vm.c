#include "mwren.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static uint8_t g_fuzz_arena[65536];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size < 4u || size > 4096u) {
    return 0;
  }
  MwConfig cfg;
  mw_config_init(&cfg);
  MwVM *vm = mw_vm_init_static(g_fuzz_arena, sizeof(g_fuzz_arena), &cfg);
  if (vm == NULL) {
    return 0;
  }
  mw_set_instruction_limit(vm, 10000u);
#if MW_OPT_COMPILER
  /* Drive VM with small mutated expressions & loop budgets */
  (void)mw_interpret(vm, "fuzz_vm", (const char *)data, size);
#else
  (void)data;
#endif
  mw_vm_free(vm);
  return 0;
}

#ifdef MW_FUZZ_STANDALONE
#include <stdio.h>
int main(void) {
  const char *prog = "while (true) {}";
  LLVMFuzzerTestOneInput((const uint8_t *)prog, strlen(prog));
  printf("fuzz_vm standalone smoke (budget preemption): OK\n");
  return 0;
}
#endif
