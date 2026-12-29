#ifndef MW_MWB_H
#define MW_MWB_H

#include "vm/mw_vm.h"

/* ===========================================================================
 * MicroWren .mwb Flash XIP Binary Format & O(N) Linear Verifier
 *
 * All multi-byte fields are little-endian and 4-byte aligned so images can be
 * executed directly in place from NOR Flash (MCU) or PROT_READ mmap (host)
 * with ZERO copies of bytecode or constants.
 *
 * Intra-image ROM MwValues use segment 0 with byte offset >= MW_MWB_DATA_MIN_OFF
 * (128). Segment 0 offsets < 128 are reserved exclusively for built-in core
 * singletons (-0.0, NaN, +/-Inf, "Out of memory."). At runtime, mounting at
 * rom_images[seg_id] (1..31) transparently resolves segment 0 offsets >= 128
 * to seg_id without ever writing to Flash!
 * =========================================================================== */

#define MW_MWB_MAGIC_0        ((uint8_t)'M')
#define MW_MWB_MAGIC_1        ((uint8_t)'W')
#define MW_MWB_MAGIC_2        ((uint8_t)'B')
#define MW_MWB_MAGIC_3        ((uint8_t)0u)
#define MW_MWB_FORMAT_VER     1u
#define MW_MWB_DATA_MIN_OFF   128u
#define MW_ROM_SEG_CORE_CLASS 31u

static inline MwValue mw_rom_core_class_ref(uint16_t cid) {
  return mw_rom_val(MW_ROM_SEG_CORE_CLASS, (uint32_t)cid * 4u);
}

enum {
  MW_MWB_FLAG_FLOAT64    = 1u << 0u,
  MW_MWB_FLAG_BIG_ENDIAN = 1u << 1u,
  MW_MWB_FLAG_SOLIDIFIED = 1u << 2u
};

/* 72-byte exact header (followed by pad/tables so object payload starts at >= 128B) */
typedef struct {
  uint8_t  magic[4];       /* 'M','W','B','\0' */
  uint16_t format_ver;     /* MW_MWB_FORMAT_VER */
  uint16_t isa_ver;        /* MW_ISA_VERSION */
  uint8_t  value_bits;     /* 32 or 64 */
  uint8_t  flags;          /* MW_MWB_FLAG_* */
  uint16_t reserved0;
  uint32_t crc32;          /* IEEE 802.3 CRC32 of bytes [16 .. total_size) */
  uint32_t total_size;     /* Total image byte length (multiple of 4) */
  uint32_t entry_fn_off;   /* Byte offset of entry MwObjFn (>= 128) */
  uint32_t fn_table_off;   /* Byte offset of uint32_t fn_offs[fn_count] */
  uint32_t fn_count;       /* Number of MwObjFn objects in image */
  uint32_t sym_table_off;  /* Byte offset of symbol string table */
  uint32_t sym_count;      /* Number of interned symbols (>= MW_SYM_CORE_BASE) */
  uint32_t class_count;    /* Number of solidified classes (optional) */
  uint32_t mod_var_count;  /* Number of module variable slots required at runtime */
  uint32_t reserved[6];    /* Zero-filled to exact 72 bytes */
} MwMwbHeader;

MW_STATIC_ASSERT(sizeof(MwMwbHeader) == 72u, mw_mwb_header_is_72_bytes);

/* Resolve an intra-image ROM MwValue (seg==0 && off>=128) to its mounted segment */
static inline MwValue mw_rom_resolve(MwValue v, uint8_t owner_seg) {
  if (owner_seg != 0u && mw_is_rom_obj(v) && mw_rom_seg(v) == 0u &&
      mw_rom_off(v) >= MW_MWB_DATA_MIN_OFF) {
    return mw_rom_stamp(v, owner_seg);
  }
  return v;
}

/* Linear O(N) safety verifier: proves alignment, CRC32, bounds, jump targets,
 * constant indices, and Inverted-Partition [Raw | Ref] register type safety! */
MwResult mw_mwb_verify(const void *buf, size_t len);
MwResult mw_mwb_verify_flags(const void *buf, size_t len, uint32_t load_flags);

/* Mount a verified .mwb image directly from Flash/PROT_READ memory into vm->rom_images[],
 * returning its executable ROM entry MwObjFn handle in *out_entry_fn. */
MwResult mw_mwb_mount(MwVM *vm, const void *buf, size_t len, MwValue *out_entry_fn);
MwResult mw_mwb_mount_flags(MwVM *vm, const void *buf, size_t len, uint32_t load_flags,
                            MwValue *out_entry_fn);

/* Emit a compiled MwObjFn tree (and its module/symbols) into a 4B-aligned .mwb buffer. */
MwResult mw_mwb_emit(MwVM *vm, MwValue root_fn, uint8_t *out_buf, size_t out_cap,
                     size_t *out_len);

#endif /* MW_MWB_H */
