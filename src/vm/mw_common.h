#ifndef MW_COMMON_H
#define MW_COMMON_H

#include <limits.h>
#include <stdbool.h>
#include <stddef.h>
#include <stdint.h>
#include <string.h>

#include "mwren_config.h"

/* ---------------------------------------------------------------------------
 * Portable C99 compiler hints & assertions (freestanding, zero stdio/stdlib)
 * --------------------------------------------------------------------------- */
#if defined(__GNUC__) || defined(__clang__)
#define MW_LIKELY(x)   __builtin_expect(!!(x), 1)
#define MW_UNLIKELY(x) __builtin_expect(!!(x), 0)
#define MW_NOINLINE    __attribute__((noinline))
#define MW_UNREACHABLE() __builtin_unreachable()
#else
#define MW_LIKELY(x)   (x)
#define MW_UNLIKELY(x) (x)
#define MW_NOINLINE
#define MW_UNREACHABLE() do { } while (0)
#endif

#define MW_UNUSED(x) ((void)(x))

/* C99 compile-time static assertion */
#define MW_STATIC_ASSERT_CONCAT_(a, b) a##b
#define MW_STATIC_ASSERT_CONCAT(a, b)  MW_STATIC_ASSERT_CONCAT_(a, b)
#define MW_STATIC_ASSERT(cond, name) \
  typedef char MW_STATIC_ASSERT_CONCAT(mw_sa_##name##_, __LINE__)[(cond) ? 1 : -1]

#if MW_OPT_ASSERT
static inline void mw_assert_trap_(void) {
#if defined(__GNUC__) || defined(__clang__)
  __builtin_trap();
#else
  volatile int *p = NULL;
  *p = 0;
#endif
}
#define MW_ASSERT(cond) \
  do { \
    if (MW_UNLIKELY(!(cond))) { \
      mw_assert_trap_(); \
    } \
  } while (0)
#else
#define MW_ASSERT(cond) do { (void)sizeof(cond); } while (0)
#endif

/* ---------------------------------------------------------------------------
 * Floating-point backing type (strict zero double-promotion in float32 mode)
 * --------------------------------------------------------------------------- */
#if MW_OPT_FLOAT64
typedef double MwFloat;
#define MW_F(x) (x)
#else
typedef float MwFloat;
#define MW_F(x) (x##f)
#endif

/* ---------------------------------------------------------------------------
 * Alignment helpers
 * --------------------------------------------------------------------------- */
static inline uint32_t mw_align4(uint32_t n) {
  return (n + 3u) & ~3u;
}

static inline uint32_t mw_align8(uint32_t n) {
  return (n + 7u) & ~7u;
}

static inline size_t mw_align_size(size_t n, size_t align) {
  return (n + (align - 1u)) & ~(align - 1u);
}

#if MW_VALUE_BITS == 64
#define MW_HEAP_ALIGN 8u
static inline uint32_t mw_align_heap(uint32_t n) { return mw_align8(n); }
#else
#define MW_HEAP_ALIGN 4u
static inline uint32_t mw_align_heap(uint32_t n) { return mw_align4(n); }
#endif

/* ---------------------------------------------------------------------------
 * Bit-manipulation primitives (strict C99, zero UB, ARM/Xtensa/RISC-V tuned!)
 *
 * Avoids out-of-line libgcc __popcountsi2 / __ctzsi2 calls in GC Pass 3 on
 * ARM Cortex-M0+/M4/M7/M33, Xtensa LX6/LX7 (ESP32/S3), and RV32 without Zbb.
 * --------------------------------------------------------------------------- */
static inline uint32_t mw_popcount32(uint32_t x) {
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__POPCNT__) || defined(__aarch64__) || defined(__ARM_NEON) || \
     (defined(__riscv_zbb) && __riscv_zbb))
  return (uint32_t)__builtin_popcount(x);
#else
  /* 5-op inline SWAR popcount: ~7-9 cycles on ARMv7E-M, Xtensa & RV32IM (0 calls!) */
  x = x - ((x >> 1u) & 0x55555555u);
  x = (x & 0x33333333u) + ((x >> 2u) & 0x33333333u);
  return (((x + (x >> 4u)) & 0x0F0F0F0Fu) * 0x01010101u) >> 24u;
#endif
}

/* Precondition: x != 0 */
static inline uint32_t mw_ctz32(uint32_t x) {
  MW_ASSERT(x != 0u);
#if (defined(__GNUC__) || defined(__clang__)) && \
    (defined(__aarch64__) || defined(__ARM_ARCH_7M__) || defined(__ARM_ARCH_7EM__) || \
     defined(__ARM_ARCH_8M_MAIN__) || defined(__x86_64__) || defined(__BMI__) || \
     (defined(__riscv_zbb) && __riscv_zbb))
  /* Hardware RBIT+CLZ (Cortex-M3/M4/M7/M33), RBIT+CLZ (ARM64), ctz (RV32 Zbb), tzcnt/bsf */
  return (uint32_t)__builtin_ctz(x);
#elif (defined(__GNUC__) || defined(__clang__)) && defined(__XTENSA__)
  /* Xtensa LX6/LX7 single-cycle NSAU (count leading zeros): ctz(x) = 31 - clz(x & -x) */
  uint32_t lsb = x & (0u - x);
  return 31u - (uint32_t)__builtin_clz(lsb);
#else
  /* Branchless 3-instruction De Bruijn multiply (Cortex-M0+ & RV32IMAC without Zbb) */
  static const uint8_t k_debruijn32[32] = {
    0u,  1u, 28u,  2u, 29u, 14u, 24u,  3u,
    30u, 22u, 20u, 15u, 25u, 17u,  4u,  8u,
    31u, 27u, 13u, 23u, 21u, 19u, 16u,  7u,
    26u, 12u, 18u,  6u, 11u,  5u, 10u,  9u
  };
  return (uint32_t)k_debruijn32[((x & (0u - x)) * 0x077CB531u) >> 27u];
#endif
}

static inline uint32_t mw_rotl32(uint32_t x, uint32_t r) {
  return (x << r) | (x >> (32u - r));
}

static inline uint32_t mw_read_u32_le(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  uint32_t v;
  memcpy(&v, p, sizeof(v));
  return v;
#else
  return ((uint32_t)p[0]) |
         ((uint32_t)p[1] << 8u) |
         ((uint32_t)p[2] << 16u) |
         ((uint32_t)p[3] << 24u);
#endif
}

static inline void mw_write_u32_le(uint8_t *p, uint32_t v) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  memcpy(p, &v, sizeof(v));
#else
  p[0] = (uint8_t)(v & 0xFFu);
  p[1] = (uint8_t)((v >> 8u) & 0xFFu);
  p[2] = (uint8_t)((v >> 16u) & 0xFFu);
  p[3] = (uint8_t)((v >> 24u) & 0xFFu);
#endif
}

static inline uint16_t mw_read_u16_le(const uint8_t *p) {
#if defined(__BYTE_ORDER__) && (__BYTE_ORDER__ == __ORDER_LITTLE_ENDIAN__)
  uint16_t v;
  memcpy(&v, p, sizeof(v));
  return v;
#else
  return (uint16_t)(((uint32_t)p[0]) | ((uint32_t)p[1] << 8u));
#endif
}

/* ---------------------------------------------------------------------------
 * SWAR 4-byte Endian-Deterministic Murmur3-32 + Fused ASCII Detection
 * --------------------------------------------------------------------------- */
static inline uint32_t mw_fmix32(uint32_t h) {
  h ^= h >> 16u;
  h *= 0x85EBCA6Bu;
  h ^= h >> 13u;
  h *= 0xC2B2AE35u;
  h ^= h >> 16u;
  return h;
}

static inline uint32_t mw_hash_bytes_ascii(const uint8_t *data, size_t len, bool *out_is_ascii) {
  const uint32_t c1 = 0xCC9E2D51u;
  const uint32_t c2 = 0x1B873593u;
  uint32_t h = 0x9747B28Cu ^ (uint32_t)len;
  uint32_t ascii_or = 0u;
  size_t i = 0u;

  for (; i + 4u <= len; i += 4u) {
    uint32_t k = mw_read_u32_le(data + i);
    ascii_or |= k;
    k *= c1;
    k = mw_rotl32(k, 15u);
    k *= c2;
    h ^= k;
    h = mw_rotl32(h, 13u);
    h = h * 5u + 0xE6546B64u;
  }

  size_t rem = len & 3u;
  if (rem != 0u) {
    uint32_t tail = (uint32_t)data[i];
    if (rem >= 2u) {
      tail |= (uint32_t)data[i + 1u] << 8u;
    }
    if (rem == 3u) {
      tail |= (uint32_t)data[i + 2u] << 16u;
    }
    ascii_or |= tail;
    tail *= c1;
    tail = mw_rotl32(tail, 15u);
    tail *= c2;
    h ^= tail;
  }

  if (out_is_ascii != NULL) {
    *out_is_ascii = ((ascii_or & 0x80808080u) == 0u);
  }
  return mw_fmix32(h ^ (uint32_t)len);
}

/* ---------------------------------------------------------------------------
 * Compact IEEE 802.3 CRC32 (nibble-table: 64 bytes .rodata)
 * --------------------------------------------------------------------------- */
static inline uint32_t mw_crc32_update(uint32_t crc, const uint8_t *data, size_t len) {
  static const uint32_t k_tbl[16] = {
    0x00000000u, 0x1DB71064u, 0x3B6E20C8u, 0x26D930ACu,
    0x76DC4190u, 0x6B6B51F4u, 0x4DB26158u, 0x5005713Cu,
    0xEDB88320u, 0xF00F9344u, 0xD6D6A3E8u, 0xCB61B38Cu,
    0x9B64C2B0u, 0x86D3D2D4u, 0xA00AE278u, 0xBDBDF21Cu
  };
  crc = ~crc;
  for (size_t i = 0u; i < len; i++) {
    uint32_t b = data[i];
    crc = (crc >> 4u) ^ k_tbl[(crc ^ b) & 0x0Fu];
    crc = (crc >> 4u) ^ k_tbl[(crc ^ (b >> 4u)) & 0x0Fu];
  }
  return ~crc;
}

static inline uint32_t mw_crc32(const uint8_t *data, size_t len) {
  return mw_crc32_update(0u, data, len);
}

#endif /* MW_COMMON_H */
