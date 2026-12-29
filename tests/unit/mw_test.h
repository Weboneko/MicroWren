#ifndef MW_TEST_H
#define MW_TEST_H

#include <stdio.h>
#include <string.h>

static int mw_test_failures_ = 0;
static int mw_test_checks_ = 0;

#define MW_CHECK(expr)                                                               \
  do {                                                                               \
    mw_test_checks_++;                                                               \
    if (!(expr)) {                                                                   \
      fprintf(stderr, "FAIL [%s:%d]: %s\n", __FILE__, __LINE__, #expr);              \
      mw_test_failures_++;                                                           \
      return;                                                                        \
    }                                                                                \
  } while (0)

#define MW_CHECK_EQ_U32(a, b)                                                        \
  do {                                                                               \
    uint32_t _a = (uint32_t)(a);                                                     \
    uint32_t _b = (uint32_t)(b);                                                     \
    mw_test_checks_++;                                                               \
    if (_a != _b) {                                                                  \
      fprintf(stderr, "FAIL [%s:%d]: %s (0x%08X) != %s (0x%08X)\n",                  \
              __FILE__, __LINE__, #a, _a, #b, _b);                                   \
      mw_test_failures_++;                                                           \
      return;                                                                        \
    }                                                                                \
  } while (0)

#define MW_CHECK_EQ_I32(a, b)                                                        \
  do {                                                                               \
    int32_t _a = (int32_t)(a);                                                       \
    int32_t _b = (int32_t)(b);                                                       \
    mw_test_checks_++;                                                               \
    if (_a != _b) {                                                                  \
      fprintf(stderr, "FAIL [%s:%d]: %s (%d) != %s (%d)\n",                          \
              __FILE__, __LINE__, #a, (int)_a, #b, (int)_b);                         \
      mw_test_failures_++;                                                           \
      return;                                                                        \
    }                                                                                \
  } while (0)

#define MW_RUN_TEST(fn)                                                              \
  do {                                                                               \
    int before_ = mw_test_failures_;                                                 \
    fn();                                                                            \
    if (mw_test_failures_ == before_) {                                              \
      printf("  [PASS] %s\n", #fn);                                                  \
    } else {                                                                         \
      printf("  [FAIL] %s\n", #fn);                                                  \
    }                                                                                \
  } while (0)

#endif /* MW_TEST_H */
