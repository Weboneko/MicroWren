#ifndef MW_OPT_H
#define MW_OPT_H

#include "vm/mw_mwb.h"
#include <stdio.h>

/* Layer-2 Host Optimizing Compiler Statistics */
typedef struct {
  uint32_t fns_optimized;
  uint32_t insns_before;
  uint32_t insns_after;
  uint32_t const_folded;
  uint32_t fma_fused;
  uint32_t cmp_jmp_fused;
  uint32_t imm_fused;
  uint32_t mov_elided;
} MwOptStats;

/* Run whole-program optimization passes (-O0..-O3) over a compiled MwObjFn tree in-place. */
void mw_opt_program(MwVM *vm, MwValue root_fn, int opt_level, MwOptStats *out_stats);

/* Disassemble a .mwb image to `out` (112-opcode human-readable dump). */
void mw_mwb_disasm(const void *mwb_buf, size_t len, FILE *out);

#endif /* MW_OPT_H */
