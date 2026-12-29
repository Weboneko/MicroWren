#ifndef MW_OPT_H
#define MW_OPT_H

#include "vm/mw_mwb.h"
#include <stdio.h>

/* Target architecture profile for Layer-2 AOT optimization tuning */
typedef enum {
  MW_TARGET_GENERIC = 0,
  MW_TARGET_ARM,
  MW_TARGET_XTENSA,
  MW_TARGET_RISCV
} MwTargetArch;

/* Layer-2 Host Optimizing Compiler Statistics */
typedef struct {
  uint32_t fns_optimized;
  uint32_t insns_before;
  uint32_t insns_after;
  uint32_t const_folded;
  uint32_t alg_simplified;
  uint32_t fma_fused;
  uint32_t cmp_jmp_fused;
  uint32_t imm_fused;
  uint32_t mov_elided;
  uint32_t copy_propagated;
  uint32_t gvn_elided;
  uint32_t dce_removed;
  uint32_t tail_promoted;
} MwOptStats;

/* Return canonical target profile name ("generic", "arm", "xtensa", "riscv"). */
const char *mw_target_arch_name(MwTargetArch target);

/* Run whole-program optimization passes (-O0..-O3) for target arch over a compiled MwObjFn tree.
 * Returns the (possibly GC-relocated) root_fn MwValue. */
MwValue mw_opt_program_for(MwVM *vm, MwValue root_fn, int opt_level, MwTargetArch target,
                           MwOptStats *out_stats);

/* Run whole-program optimization passes (-O0..-O3) with MW_TARGET_GENERIC. */
void mw_opt_program(MwVM *vm, MwValue root_fn, int opt_level, MwOptStats *out_stats);

/* Disassemble a .mwb image to `out` (112-opcode human-readable dump). */
void mw_mwb_disasm(const void *mwb_buf, size_t len, FILE *out);

#endif /* MW_OPT_H */
