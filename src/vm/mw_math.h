#ifndef MW_MATH_H
#define MW_MATH_H

#include "vm/mw_common.h"

#include <float.h>
#include <math.h>

/* ===========================================================================
 * Freestanding Math Surface & snprintf/strtod-Free Formatting/Parsing
 * Zero <stdio.h>, zero <stdlib.h>, zero double-promotion in float32 mode.
 * =========================================================================== */

#if MW_OPT_FLOAT64
#define MW_FLOAT_MAX      DBL_MAX
#define MW_FLOAT_MIN      DBL_MIN
#define MW_FLOAT_MAX_SAFE 9007199254740991.0
#define MW_FLOAT_MIN_SAFE (-9007199254740991.0)
#define MW_FLOAT_PI       3.14159265358979323846
#define MW_FLOAT_TAU      6.28318530717958647692
#define MW_FMT_PREC       14
static inline MwFloat mw_fabs(MwFloat x)  { return fabs(x); }
static inline MwFloat mw_sqrt(MwFloat x)  { return sqrt(x); }
static inline MwFloat mw_floor(MwFloat x) { return floor(x); }
static inline MwFloat mw_ceil(MwFloat x)  { return ceil(x); }
static inline MwFloat mw_round(MwFloat x) { return round(x); }
static inline MwFloat mw_trunc(MwFloat x) { return trunc(x); }
static inline MwFloat mw_fmod(MwFloat a, MwFloat b) { return fmod(a, b); }
#if MW_OPT_NUM_MATH
static inline MwFloat mw_sin(MwFloat x)   { return sin(x); }
static inline MwFloat mw_cos(MwFloat x)   { return cos(x); }
static inline MwFloat mw_tan(MwFloat x)   { return tan(x); }
static inline MwFloat mw_asin(MwFloat x)  { return asin(x); }
static inline MwFloat mw_acos(MwFloat x)  { return acos(x); }
static inline MwFloat mw_atan(MwFloat x)  { return atan(x); }
static inline MwFloat mw_atan2(MwFloat y, MwFloat x) { return atan2(y, x); }
static inline MwFloat mw_cbrt(MwFloat x)  { return cbrt(x); }
static inline MwFloat mw_exp(MwFloat x)   { return exp(x); }
static inline MwFloat mw_log(MwFloat x)   { return log(x); }
static inline MwFloat mw_log2(MwFloat x)  { return log2(x); }
static inline MwFloat mw_pow(MwFloat a, MwFloat b) { return pow(a, b); }
#endif
#else
#define MW_FLOAT_MAX      FLT_MAX
#define MW_FLOAT_MIN      FLT_MIN
#define MW_FLOAT_MAX_SAFE 16777215.0f
#define MW_FLOAT_MIN_SAFE (-16777215.0f)
#define MW_FLOAT_PI       3.14159265358979323846f
#define MW_FLOAT_TAU      6.28318530717958647692f
#define MW_FMT_PREC       7
static inline MwFloat mw_fabs(MwFloat x)  { return fabsf(x); }
static inline MwFloat mw_sqrt(MwFloat x)  { return sqrtf(x); }
static inline MwFloat mw_floor(MwFloat x) { return floorf(x); }
static inline MwFloat mw_ceil(MwFloat x)  { return ceilf(x); }
static inline MwFloat mw_round(MwFloat x) { return roundf(x); }
static inline MwFloat mw_trunc(MwFloat x) { return truncf(x); }
static inline MwFloat mw_fmod(MwFloat a, MwFloat b) { return fmodf(a, b); }
#if MW_OPT_NUM_MATH
static inline MwFloat mw_sin(MwFloat x)   { return sinf(x); }
static inline MwFloat mw_cos(MwFloat x)   { return cosf(x); }
static inline MwFloat mw_tan(MwFloat x)   { return tanf(x); }
static inline MwFloat mw_asin(MwFloat x)  { return asinf(x); }
static inline MwFloat mw_acos(MwFloat x)  { return acosf(x); }
static inline MwFloat mw_atan(MwFloat x)  { return atanf(x); }
static inline MwFloat mw_atan2(MwFloat y, MwFloat x) { return atan2f(y, x); }
static inline MwFloat mw_cbrt(MwFloat x)  { return cbrtf(x); }
static inline MwFloat mw_exp(MwFloat x)   { return expf(x); }
static inline MwFloat mw_log(MwFloat x)   { return logf(x); }
static inline MwFloat mw_log2(MwFloat x)  { return log2f(x); }
static inline MwFloat mw_pow(MwFloat a, MwFloat b) { return powf(a, b); }
#endif
#endif

/* snprintf-free formatters (returns byte length excluding trailing NUL) */
size_t mw_u32_to_str(uint32_t v, char buf[16]);
size_t mw_i32_to_str(int32_t v, char buf[16]);
size_t mw_u64_to_str(uint64_t v, char buf[24]);
size_t mw_float_to_str(MwFloat d, char buf[32]);

/* strtod-free parser (handles decimal, scientific, optional whitespace; rejects trailing junk).
 * Returns true if valid number parsed; sets *out_overflow if magnitude exceeds MwFloat range. */
bool mw_str_to_num(const uint8_t *s, size_t len, MwFloat *out, bool *out_overflow);

/* Hex integer parser (0x... without prefix) for lexer & Num parsing */
bool mw_hex_to_u64(const uint8_t *s, size_t len, uint64_t *out, bool *out_overflow);

#endif /* MW_MATH_H */
