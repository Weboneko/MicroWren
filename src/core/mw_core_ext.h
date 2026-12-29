#ifndef MW_CORE_EXT_H
#define MW_CORE_EXT_H

#include "core/mw_core.h"

/* ===========================================================================
 * MicroWren Extended Core Library (Full Wren 0.4 Primitives, Random & HOFs)
 *
 * Freestanding strict ISO C99: zero <stdio.h>, zero <stdlib.h>, zero <time.h>,
 * zero mutable globals, 100% moving-GC safe under MW_STRESS_GC=1.
 * =========================================================================== */

/* Return the immutable table of extended core C primitives (plus Fiber prims) and its length. */
const MwPrimitiveFn *mw_core_ext_get_prims(uint32_t *out_count);
uint32_t             mw_core_ext_fiber_prim_base(void);

/* Wire core class metaclasses and bind all extended core primitives (plus
 * Random when MW_OPT_RANDOM=1) starting at `base_prim_idx` in vm->prim_table.
 * Works both with base_prim_idx == 0 (replacing the core table) and with a
 * combined table at base_prim_idx == MW_PRIM_COUNT.
 * Returns false only on OOM. */
bool mw_core_ext_bind_all(MwVM *vm, uint32_t base_prim_idx);

/* Strict-C99 chunked Wren 0.4 Sequence/HOF/helper-class source (each chunk is
 * well under the ISO C99 4095-byte string literal limit). */
uint32_t    mw_core_ext_wren_chunk_count(void);
const char *mw_core_ext_wren_chunk(uint32_t index);

/* Compact combined Wren 0.4 Sequence/HOF source (strictly < 4095 bytes). */
const char *mw_core_ext_wren_source(void);

#endif /* MW_CORE_EXT_H */
