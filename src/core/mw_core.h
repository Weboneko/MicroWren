#ifndef MW_CORE_H
#define MW_CORE_H

#include "vm/mw_math.h"
#include "vm/mw_vm.h"

/* ===========================================================================
 * MicroWren Core Library, UTF-8 / Two-Way String Ops, ByteBuffer & Random
 * =========================================================================== */

/* Bootstrap all core classes & primitive/fastcall tables onto a fresh MwVM.
 * Returns false only on OOM (e.g. arena smaller than minimum boot requirement). */
bool mw_core_init(MwVM *vm);

/* UTF-8 utilities (O(1) ASCII fast-path via MW_STR_ASCII_BIT + SWAR skipper) */
uint32_t mw_utf8_count(const uint8_t *bytes, uint32_t len, bool is_ascii);
int32_t  mw_utf8_decode(const uint8_t *bytes, uint32_t len, uint32_t *out_bytes_read);
uint32_t mw_utf8_encode(uint32_t cp, uint8_t out[4]);

/* O(1)-stack substring search (replaces upstream's 1 KB stack shift[] buffer!)
 * Returns byte index in [start..hay_len], or -1 if not found. */
int32_t mw_bytes_find(const uint8_t *hay, uint32_t hay_len, const uint8_t *needle,
                      uint32_t needle_len, uint32_t start);

/* ByteBuffer endian-explicit alignment-safe helpers (used by ByteBuffer primitives & tests) */
bool mw_bb_read_int(const MwVM *vm, MwValue bb_val, uint32_t offset, uint8_t width,
                    bool is_signed, bool is_be, int32_t *out_i32, uint32_t *out_u32);
bool mw_bb_write_int(MwVM *vm, MwValue bb_val, uint32_t offset, uint8_t width,
                     bool is_be, uint32_t raw_val);
bool mw_bb_read_f32(const MwVM *vm, MwValue bb_val, uint32_t offset, bool is_be, float *out_f32);
bool mw_bb_write_f32(MwVM *vm, MwValue bb_val, uint32_t offset, bool is_be, float val);
bool mw_bb_slice(MwVM *vm, MwValue bb_val, uint32_t offset, uint32_t len, MwValue *out_slice);

/* WELL512a freestanding PRNG (zero <time.h>/<stdlib.h>) */
typedef struct {
  uint32_t state[16];
  uint32_t index;
} MwWell512;

void     mw_well512_seed(MwWell512 *rng, uint32_t seed);
uint32_t mw_well512_next(MwWell512 *rng);

#endif /* MW_CORE_H */
