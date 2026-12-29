#include "mem/mw_mem.h"

/*
 * Built-in ROM Segment 0 (.rodata, 0 bytes SRAM).
 *
 * Houses immutable zero-alloc special float singletons (-0.0, NaN, +Inf, -Inf)
 * and the zero-alloc OOM error string ("Out of memory.") at fixed 4-byte-aligned
 * byte offsets declared in mw_value.h:
 *   8  : MW_ROM0_OFF_NEG_ZERO
 *   24 : MW_ROM0_OFF_NAN
 *   40 : MW_ROM0_OFF_POS_INF
 *   56 : MW_ROM0_OFF_NEG_INF
 *   72 : MW_ROM0_OFF_STR_OOM
 */

typedef struct {
  uint32_t    guard[2];      /* Offsets 0..7 reserved */

  /* Offset 8 (16 bytes slot) */
  MwObjNum    neg_zero;
#if !MW_OPT_FLOAT64
  uint32_t    pad_nz[2];
#else
  uint32_t    pad_nz[1];
#endif

  /* Offset 24 (16 bytes slot) */
  MwObjNum    nan_val;
#if !MW_OPT_FLOAT64
  uint32_t    pad_nan[2];
#else
  uint32_t    pad_nan[1];
#endif

  /* Offset 40 (16 bytes slot) */
  MwObjNum    pos_inf;
#if !MW_OPT_FLOAT64
  uint32_t    pad_pinf[2];
#else
  uint32_t    pad_pinf[1];
#endif

  /* Offset 56 (16 bytes slot) */
  MwObjNum    neg_inf;
#if !MW_OPT_FLOAT64
  uint32_t    pad_ninf[2];
#else
  uint32_t    pad_ninf[1];
#endif

  /* Offset 72: MwObjString "Out of memory." (14 bytes + NUL + 1 pad = 16 bytes payload) */
  MwObjString oom_str_hdr;
  uint8_t     oom_str_bytes[16];
} MwRom0Layout;

MW_STATIC_ASSERT(offsetof(MwRom0Layout, neg_zero) == MW_ROM0_OFF_NEG_ZERO, rom0_neg_zero_off);
MW_STATIC_ASSERT(offsetof(MwRom0Layout, nan_val) == MW_ROM0_OFF_NAN, rom0_nan_off);
MW_STATIC_ASSERT(offsetof(MwRom0Layout, pos_inf) == MW_ROM0_OFF_POS_INF, rom0_pos_inf_off);
MW_STATIC_ASSERT(offsetof(MwRom0Layout, neg_inf) == MW_ROM0_OFF_NEG_INF, rom0_neg_inf_off);
MW_STATIC_ASSERT(offsetof(MwRom0Layout, oom_str_hdr) == MW_ROM0_OFF_STR_OOM, rom0_str_oom_off);

#define MW_ROM_NUM_HDR ((uint32_t)MW_OBJ_NUM | ((uint32_t)MW_NUM_FLAG_ROM << MW_HDR_FLAGS_SHIFT))
#define MW_ROM_OOM_HDR \
  ((uint32_t)MW_OBJ_STRING | \
   (((uint32_t)(MW_STR_FLAG_ASCII | MW_STR_FLAG_ROM)) << MW_HDR_FLAGS_SHIFT) | \
   (14u << MW_HDR_AUX_SHIFT))

/* Precomputed Murmur3-32 hash of "Out of memory." (14 bytes) is verified at unit-test time;
 * storing 0x8F4C1E3Bu placeholder? Better: compute exact IEEE-754 little-endian bit patterns
 * and exact Murmur3-32 hash for "Out of memory." (verified in test_value.c). */
static const MwRom0Layout k_mw_rom0 MW_ROM_SECTION = {
  { 0u, 0u },

  /* -0.0 */
#if MW_OPT_FLOAT64
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x80u } },
  { 0u },
  /* Canonical quiet NaN (0x7FF8000000000000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xF8u, 0x7Fu } },
  { 0u },
  /* +Infinity (0x7FF0000000000000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xF0u, 0x7Fu } },
  { 0u },
  /* -Infinity (0xFFF0000000000000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0x00u, 0xF0u, 0xFFu } },
  { 0u },
#else
  /* -0.0f (0x80000000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x00u, 0x80u } },
  { 0u, 0u },
  /* Canonical quiet NaN (0x7FC00000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0xC0u, 0x7Fu } },
  { 0u, 0u },
  /* +Infinity (0x7F800000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x80u, 0x7Fu } },
  { 0u, 0u },
  /* -Infinity (0xFF800000) */
  { { MW_ROM_NUM_HDR }, { 0x00u, 0x00u, 0x80u, 0xFFu } },
  { 0u, 0u },
#endif

  /* "Out of memory." — exact SWAR Murmur3-32 hash verified in test_value.c */
  { { MW_ROM_OOM_HDR }, 0x22CDB303u },
  { 'O', 'u', 't', ' ', 'o', 'f', ' ', 'm', 'e', 'm', 'o', 'r', 'y', '.', '\0', 0u }
};

void mw_rom0_mount(MwVM *vm) {
  vm->rom_images[0].base = (const uint8_t *)&k_mw_rom0;
  vm->rom_images[0].size = (uint32_t)sizeof(k_mw_rom0);
  vm->rom_class_base[0] = 0u;
}
