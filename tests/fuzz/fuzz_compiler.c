#include "mwren.h"
#include <stddef.h>
#include <stdint.h>
#include <string.h>

static uint8_t g_fuzz_arena[131072];

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size);

int LLVMFuzzerTestOneInput(const uint8_t *data, size_t size) {
  if (size > 8192u) {
    return 0;
  }
  MwConfig cfg;
  mw_config_init(&cfg);
  MwVM *vm = mw_vm_init_static(g_fuzz_arena, sizeof(g_fuzz_arena), &cfg);
  if (vm == NULL) {
    return 0;
  }
  mw_set_instruction_limit(vm, 50000u);
#if MW_OPT_COMPILER
  (void)mw_interpret(vm, "fuzz", (const char *)data, size);
#else
  (void)data;
#endif
  mw_vm_free(vm);
  return 0;
}

#ifdef MW_FUZZ_STANDALONE
#include <stdio.h>
int main(void) {
  const char *seeds[] = {
    "var x = 1 + 2",
    "#!strict\nvar i: Int = 0\nwhile (i < 100000) { i = i + 1 }",
    "class A { construct new(x) { _x = x } }",
    "var f = Fn.new { |a| a + 1 }\nf.call(5)",
    "{{{((([[[\"",
    "var a = [1, 2, 3]\na[999]"
  };
  for (size_t i = 0u; i < sizeof(seeds) / sizeof(seeds[0]); i++) {
    LLVMFuzzerTestOneInput((const uint8_t *)seeds[i], strlen(seeds[i]));
  }
  printf("fuzz_compiler standalone smoke: OK\n");
  return 0;
}
#endif
