#ifndef MW_MEM_H
#define MW_MEM_H

#include "vm/mw_obj.h"
#include "mwren.h"

/* ===========================================================================
 * Static Arena Heap, Compressor Sliding Mark-Compact GC, Roots & Handles
 * =========================================================================== */

/* Mounted read-only Flash/ROM segment descriptor */
typedef struct {
  const uint8_t *base;
  uint32_t       size;
} MwRomSegment;

/* Fixed non-moving foreign handle slot */
struct MwHandle {
  MwValue  value;     /* MW_VAL_UNDEFINED when free */
  uint32_t next_free; /* Index of next free handle (UINT32_MAX = end) */
};

/* Heap statistics snapshot */
typedef struct {
  uint32_t arena_bytes;
  uint32_t heap_capacity;
  uint32_t heap_used;
  uint32_t heap_peak;
  uint32_t gc_count;
  uint32_t gc_bytes_reclaimed;
  uint32_t gc_prefix_skips;
  uint32_t gc_overflow_scans;
} MwHeapStats;

/* Compressor Sliding Mark-Compact Heap State */
typedef struct {
  uint8_t  *base;            /* Movable heap base address (offset 0 = null sentinel) */
  uint32_t  start;           /* First object offset (MW_HEAP_MIN_OFF; alternates 8/16 in STRESS_GC) */
  uint32_t  top;             /* Current bump-pointer byte offset */
  uint32_t  limit;           /* End byte offset of movable heap (<= UINT32_MAX - 4096) */
  uint32_t  first_dead_off;  /* Dense-prefix skip boundary set in Pass 2 */

  uint32_t *live_bitmap;     /* 1 bit per 4-byte word (size = total_words / 32) */
  uint16_t *block_off16;     /* 128-byte block live-word prefix sums (arenas <= 256 KB) */
  uint32_t *block_off32;     /* 128-byte block live-word prefix sums (arenas > 256 KB) */
  uint32_t  num_blocks;      /* Number of 128-byte blocks covering [0, limit) */
  bool      wide_blocks;     /* true when using block_off32 */

  /* Fixed bounded-RAM GC gray stack (overflow falls back to header GRAY bit scan) */
  uint32_t  gray_stack[MW_GC_GRAY_STACK_SIZE];
  uint32_t  gray_top;
  bool      mark_overflow;
  bool      gc_inhibit;      /* Prevents reentrant GC inside sensitive init/finalizers */
  bool      oom_flag;        /* Sticky OOM signal */
  uint32_t  gc_epoch;        /* Monotonic counter incremented on every GC cycle */

#if MW_OPT_OOM_INJECT
  int32_t   oom_countdown;   /* >0: decrements per alloc, fails when reaching 0; <=0: disabled */
#endif

  /* Telemetry */
  uint32_t  arena_bytes;
  uint32_t  heap_peak;
  uint32_t  gc_count;
  uint32_t  gc_bytes_reclaimed;
  uint32_t  gc_prefix_skips;
  uint32_t  gc_overflow_scans;
} MwHeap;

/* ===========================================================================
 * Core VM Struct (First 128 bytes hold hot fields for ARMv6-M Thumb & RV32C!)
 * =========================================================================== */
typedef void (*MwForeignFinalizeFn)(void *data, size_t size, void *user_data);

struct MwVM {
  /* --- Hot 128-byte zone (offsets 0..124 reachable via 16-bit LDR/c.lw) --- */
  uint8_t        *heap_base;      /* Mirror of heap.base for 1-load deref */
  const uint32_t *cur_pc;         /* Saved PC across re-entry */
  MwReg          *cur_regs;       /* Saved base register window */
  const MwValue  *cur_kpool;      /* Saved constant pool */
  int32_t         budget;         /* Remaining instruction budget (INT32_MAX = unlimited) */
  uint32_t        budget_limit;   /* Configured limit (0 = unlimited) */
  MwValue         fiber;          /* Active MwObjFiber (when MW_OPT_FIBERS=1) */
  MwValue         modules;        /* MwObjMap of loaded modules */
  MwValue         active_module;  /* Cached active MwObjModule for 1-load GET/SET_MODULE */
  MwValue         core_module;    /* Core Wren HOF module (Sequence, MapEntry, etc.) */
  MwValue         method_names;   /* MW_OBJ_ARRAY(VAL) of symbol strings */
  uint32_t        method_count;   /* Active global method symbol count */
  uint32_t        temp_root_top;  /* Active count in temp_roots[] */
  MwMlcEntry     *mlc;            /* Pointer to 512B/256B direct-mapped Method Lookup Cache */
  bool            core_bootstrap; /* True only while mw_core_init binds core Wren HOFs */

  /* --- Execution state when MW_OPT_FIBERS == 0 --- */
#if !MW_OPT_FIBERS
  MwExecState     exec;
#endif

  /* --- Heap & GC --- */
  MwHeap          heap;

  /* --- Temporary Root Stack (updated in-place by Compressor GC) --- */
  MwValue         temp_roots[MW_MAX_TEMP_ROOTS];

  /* --- Non-moving Foreign Handle Pool --- */
  MwHandle       *handles;
  uint32_t        max_handles;
  uint32_t        free_handle_head;

  /* --- Class Table (indexed by 16-bit class_id; updated in GC Pass 3 Epilogue) --- */
  MwValue         class_table;    /* MW_OBJ_ARRAY(VAL) of RAM/ROM MwObjClass */
  uint16_t        class_count;

  /* --- Foreign Finalizer & Method Tables (arena-backed MW_OBJ_RAW_BYTES, zero malloc!) --- */
  MwForeignFinalizeFn test_finalize_fn;  /* Optional VM-level finalizer hook for unit tests/host */
  MwValue             foreign_methods;   /* MW_OBJ_RAW_BYTES of MwForeignMethodFn[] */
  uint32_t            foreign_method_count;
  MwValue             foreign_allocs;    /* MW_OBJ_RAW_BYTES of MwForeignMethodFn[] indexed by cid */
  MwValue             foreign_finalizers;/* MW_OBJ_RAW_BYTES of MwForeignFinalizerFn[] indexed by cid */

  /* --- Const Runtime Tables (per-VM, zero mutable global state!) --- */
  const void         *prim_table;
  uint32_t            prim_count;
  const void         *fastcall_table;
  uint32_t            fastcall_count;

  /* --- Mounted ROM / Flash XIP Segments (Seg 0 = built-in core singletons) --- */
  MwRomSegment    rom_images[MW_MAX_ROM_IMAGES];
  uint16_t        rom_class_base[MW_MAX_ROM_IMAGES];
  MwValue         rom_modules;     /* Lazy MW_OBJ_ARRAY(VAL) of MwObjModule per mounted seg */
  MwValue         rom_sym_remap;   /* Lazy MW_OBJ_ARRAY(VAL) of uint16_t[] sym remap per seg */
  bool            has_sym_remap;   /* Fast-path guard: false when no seg remaps */

  /* --- Configuration & Backing Ownership --- */
  MwConfig        config;
  void           *owned_arena;    /* Non-NULL only when allocated via config.realloc_fn */
  size_t          owned_arena_sz;

  /* --- Per-slot NUL-terminated unpack scratch for 32-bit inline 0..3B strings --- */
  char            api_str_buf[8][4];
};

/* Hot VM loop fields MUST stay within 124 B for 16-bit Thumb LDR & RISC-V RVC c.lw! */
MW_STATIC_ASSERT(offsetof(MwVM, mlc) <= 120u, mw_vm_hot_fields_fit_thumb_rvc_124b);

static inline MwValue mw_rom_mod_at(const MwVM *vm, uint8_t seg) {
  if (seg == 0u || !mw_is_ram_obj(vm->rom_modules)) {
    return MW_VAL_NULL;
  }
  const MwObjArray *arr = (const MwObjArray *)(vm->heap_base + mw_as_ram_off(vm->rom_modules));
  if (seg >= mw_arr_cap(arr)) {
    return MW_VAL_NULL;
  }
  return ((const MwValue *)(arr + 1))[seg];
}

static inline MwValue mw_rom_remap_at(const MwVM *vm, uint8_t seg) {
  if (seg == 0u || !mw_is_ram_obj(vm->rom_sym_remap)) {
    return MW_VAL_NULL;
  }
  const MwObjArray *arr = (const MwObjArray *)(vm->heap_base + mw_as_ram_off(vm->rom_sym_remap));
  if (seg >= mw_arr_cap(arr)) {
    return MW_VAL_NULL;
  }
  return ((const MwValue *)(arr + 1))[seg];
}

/* ===========================================================================
 * Object Dereference Helpers (RAM + ROM Unified)
 * =========================================================================== */
static inline MwObj *mw_as_ram_ptr(const MwVM *vm, MwValue v) {
  MW_ASSERT(mw_is_ram_obj(v));
  uint32_t off = mw_as_ram_off(v);
  MW_ASSERT(off >= vm->heap.start && off < vm->heap.top);
  return (MwObj *)(vm->heap_base + off);
}

static inline const MwObj *mw_as_rom_ptr(const MwVM *vm, MwValue v) {
  MW_ASSERT(mw_is_rom_obj(v));
  uint8_t seg = mw_rom_seg(v);
  uint32_t off = mw_rom_off(v);
  MW_ASSERT(seg < MW_MAX_ROM_IMAGES && vm->rom_images[seg].base != NULL);
  MW_ASSERT(off < vm->rom_images[seg].size);
  return (const MwObj *)(vm->rom_images[seg].base + off);
}

static inline const MwObj *mw_as_obj(const MwVM *vm, MwValue v) {
  if (mw_is_ram_obj(v)) {
    return mw_as_ram_ptr(vm, v);
  }
  return mw_as_rom_ptr(vm, v);
}

/* ===========================================================================
 * Scoped Temporary Root Stack (RAII-style C99, OOM-safe balanced pop)
 * =========================================================================== */
typedef struct {
  MwVM    *vm;
  uint32_t saved_top;
} MwRootScope;

typedef struct {
  uint32_t slot;
} MwRoot;

static inline MwRootScope mw_roots_enter(MwVM *vm) {
  MwRootScope scope;
  scope.vm = vm;
  scope.saved_top = vm->temp_root_top;
  return scope;
}

static inline MwRoot mw_root_push(MwRootScope *scope, MwValue val) {
  MwVM *vm = scope->vm;
  MW_ASSERT(vm->temp_root_top < MW_MAX_TEMP_ROOTS);
  MwRoot r;
  r.slot = vm->temp_root_top++;
  vm->temp_roots[r.slot] = val;
  return r;
}

static inline MwValue mw_root_get(const MwRootScope *scope, MwRoot r) {
  MW_ASSERT(r.slot < scope->vm->temp_root_top);
  return scope->vm->temp_roots[r.slot];
}

static inline void mw_root_set(MwRootScope *scope, MwRoot r, MwValue val) {
  MW_ASSERT(r.slot < scope->vm->temp_root_top);
  scope->vm->temp_roots[r.slot] = val;
}

static inline void mw_roots_leave(MwRootScope *scope) {
  MW_ASSERT(scope->vm->temp_root_top >= scope->saved_top);
  scope->vm->temp_root_top = scope->saved_top;
}

/* ===========================================================================
 * Allocation & GC API
 * =========================================================================== */
#if MW_STRESS_GC || MW_OPT_OOM_INJECT
#define MW_CAN_FAST_ALLOC 0
#else
#define MW_CAN_FAST_ALLOC 1
#endif

/* Compute minimum static arena size needed for given handle count & min heap bytes. */
size_t mw_arena_min_size(uint32_t max_handles, uint32_t min_heap_bytes);

/* Initialize a MwVM completely inside caller-provided static RAM (zero malloc). */
MwVM *mw_arena_init_vm(void *arena, size_t arena_size, const MwConfig *config,
                       uint32_t max_handles);

/* Tear down VM (runs foreign finalizers on live foreign objects). */
void mw_arena_destroy_vm(MwVM *vm);

/* Slow-path allocator (runs Compressor GC if needed; returns 0 on OOM). */
MW_NOINLINE uint32_t mw_alloc_slow(MwVM *vm, uint32_t size_aligned);

/* Fast inline bump allocator (returns 0 on OOM; bypassed in STRESS_GC / OOM_INJECT). */
static inline uint32_t mw_alloc_raw(MwVM *vm, uint32_t size_bytes) {
  uint32_t aligned = mw_align_heap(size_bytes);
  MW_ASSERT(aligned >= MW_HEAP_ALIGN);
#if MW_CAN_FAST_ALLOC
  uint32_t top = vm->heap.top;
  uint32_t next = top + aligned;
  if (MW_LIKELY(next <= vm->heap.limit && next > top)) {
    vm->heap.top = next;
    if (next > vm->heap.heap_peak) {
      vm->heap.heap_peak = next;
    }
    return top;
  }
#endif
  return mw_alloc_slow(vm, aligned);
}

/* Trigger a full 4-pass Compressor sliding mark-compact GC cycle. */
void mw_gc_collect(MwVM *vm);

/* Non-moving handle pool operations. */
MwHandle *mw_handle_alloc(MwVM *vm, MwValue val);
void      mw_handle_free(MwVM *vm, MwHandle *handle);

/* Snapshot heap/GC metrics. */
void mw_heap_get_stats(const MwVM *vm, MwHeapStats *out);

/* Built-in ROM Segment 0 descriptor (immutable .rodata singletons). */
void mw_rom0_mount(MwVM *vm);

/* Debug / test heap integrity verifier (returns true iff all invariants hold). */
bool mw_heap_verify(const MwVM *vm);

#if MW_OPT_OOM_INJECT
static inline void mw_oom_inject_arm(MwVM *vm, int32_t countdown) {
  vm->heap.oom_countdown = countdown;
}
static inline void mw_oom_inject_disarm(MwVM *vm) {
  vm->heap.oom_countdown = 0;
}
#endif

#endif /* MW_MEM_H */
