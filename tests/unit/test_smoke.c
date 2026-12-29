#include "mwren.h"

#include <stdio.h>
#include <string.h>

static int check(int cond, const char *expr, int line) {
  if (!cond) {
    fprintf(stderr, "FAIL [line %d]: %s\n", line, expr);
    return 1;
  }
  return 0;
}

#define CHECK(expr)                  \
  do {                               \
    if (check((expr), #expr, __LINE__)) { \
      return 1;                      \
    }                                \
  } while (0)

int main(void) {
  CHECK(mw_version_number() == MW_VERSION_NUMBER);
  CHECK(strcmp(mw_version_string(), MW_VERSION_STRING) == 0);

  MwConfig cfg;
  mw_config_init(&cfg);
  CHECK(cfg.realloc_fn == NULL);
  CHECK(cfg.write_fn == NULL);
  CHECK(cfg.error_fn == NULL);
  CHECK(cfg.initial_heap_size == 16u * 1024u);
  CHECK(cfg.max_heap_size == 0u);
  CHECK(cfg.user_data == NULL);

  mw_config_init(NULL);

  printf("mwren %s smoke test passed (MW_VALUE_BITS=%d, FLOAT64=%d, COMPILER=%d, FIBERS=%d)\n",
         mw_version_string(), MW_VALUE_BITS, MW_OPT_FLOAT64, MW_OPT_COMPILER, MW_OPT_FIBERS);
  return 0;
}
