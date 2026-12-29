#include "mem/mw_mem.h"

/* Computes metadata bytes (bitmap + block_offset table) required for a heap of H bytes. */
static size_t mw_gc_meta_bytes(size_t heap_bytes, bool *out_wide, uint32_t *out_blocks) {
  size_t num_blocks = (heap_bytes + 127u) / 128u;
  if (num_blocks == 0u) {
    num_blocks = 1u;
  }
  bool wide = (heap_bytes > 262144u);
  size_t bitmap_sz = num_blocks * sizeof(uint32_t);
  size_t block_sz = wide ? (num_blocks * sizeof(uint32_t)) : (num_blocks * sizeof(uint16_t));
  if (out_wide != NULL) {
    *out_wide = wide;
  }
  if (out_blocks != NULL) {
    *out_blocks = (uint32_t)num_blocks;
  }
  return mw_align_size(bitmap_sz, 8u) + mw_align_size(block_sz, 8u);
}

size_t mw_arena_min_size(uint32_t max_handles, uint32_t min_heap_bytes) {
  size_t fixed = mw_align_size(sizeof(MwVM), 8u);
  fixed += mw_align_size((size_t)max_handles * sizeof(MwHandle), 8u);
  fixed += mw_align_size((size_t)MW_MLC_SIZE * sizeof(MwMlcEntry), 8u);
  /* Account for up to 7 bytes of caller pointer alignment slack */
  fixed += 8u;

  size_t heap_min = (size_t)min_heap_bytes + MW_HEAP_MIN_OFF + 16u;
  heap_min = mw_align_size(heap_min, 8u);
  size_t gc_meta = mw_gc_meta_bytes(heap_min, NULL, NULL);
  return fixed + gc_meta + heap_min;
}

MwVM *mw_arena_init_vm(void *arena, size_t arena_size, const MwConfig *config,
                       uint32_t max_handles) {
  if (arena == NULL) {
    return NULL;
  }

  /* Align start pointer to 8-byte boundary */
  uintptr_t raw_addr = (uintptr_t)arena;
  uintptr_t aligned_addr = (raw_addr + 7u) & ~(uintptr_t)7u;
  size_t lead_pad = (size_t)(aligned_addr - raw_addr);
  if (lead_pad >= arena_size) {
    return NULL;
  }

  uint8_t *cursor = (uint8_t *)aligned_addr;
  size_t avail = (arena_size - lead_pad) & ~(size_t)7u;

  size_t vm_sz = mw_align_size(sizeof(MwVM), 8u);
  size_t handles_sz = mw_align_size((size_t)max_handles * sizeof(MwHandle), 8u);
  size_t mlc_sz = mw_align_size((size_t)MW_MLC_SIZE * sizeof(MwMlcEntry), 8u);
  size_t fixed_sz = vm_sz + handles_sz + mlc_sz;

  /* Require at least enough space for metadata + minimal usable heap */
  if (avail < fixed_sz + 64u) {
    return NULL;
  }

  size_t rem = avail - fixed_sz;
  /* Compute largest heap size H (8B-aligned) such that gc_meta(H) + H <= rem */
  size_t heap_sz = (rem * 64u) / 68u;
  heap_sz &= ~(size_t)7u;
  if (heap_sz > (size_t)(UINT32_MAX - 4096u)) {
    heap_sz = (size_t)(UINT32_MAX - 4096u) & ~(size_t)7u;
  }

  bool wide_blocks = false;
  uint32_t num_blocks = 0u;
  size_t meta_sz = mw_gc_meta_bytes(heap_sz, &wide_blocks, &num_blocks);
  while (heap_sz > 0u && (meta_sz + heap_sz > rem)) {
    heap_sz = (heap_sz >= 128u) ? (heap_sz - 128u) : 0u;
    meta_sz = mw_gc_meta_bytes(heap_sz, &wide_blocks, &num_blocks);
  }

  /* Grow heap_sz by 8B increments if slack remains */
  while (heap_sz + 8u <= (size_t)(UINT32_MAX - 4096u)) {
    bool next_wide = false;
    uint32_t next_blocks = 0u;
    size_t next_meta = mw_gc_meta_bytes(heap_sz + 8u, &next_wide, &next_blocks);
    if (next_meta + heap_sz + 8u > rem) {
      break;
    }
    heap_sz += 8u;
    meta_sz = next_meta;
    wide_blocks = next_wide;
    num_blocks = next_blocks;
  }

  /* Need at least MW_HEAP_MIN_OFF + 16 bytes (including 8B stress headroom) */
  if (heap_sz < MW_HEAP_MIN_OFF + 24u) {
    return NULL;
  }

  /* Zero entire fixed metadata region */
  memset(cursor, 0, fixed_sz + meta_sz);

  MwVM *vm = (MwVM *)cursor;
  cursor += vm_sz;

  vm->handles = (max_handles > 0u) ? (MwHandle *)cursor : NULL;
  vm->max_handles = max_handles;
  cursor += handles_sz;

  vm->mlc = (MwMlcEntry *)cursor;
  cursor += mlc_sz;

  /* Partition GC metadata */
  size_t bitmap_sz = mw_align_size((size_t)num_blocks * sizeof(uint32_t), 8u);
  size_t block_sz = mw_align_size(
      (size_t)num_blocks * (wide_blocks ? sizeof(uint32_t) : sizeof(uint16_t)), 8u);

  vm->heap.live_bitmap = (uint32_t *)cursor;
  cursor += bitmap_sz;

  if (wide_blocks) {
    vm->heap.block_off32 = (uint32_t *)cursor;
    vm->heap.block_off16 = NULL;
  } else {
    vm->heap.block_off16 = (uint16_t *)cursor;
    vm->heap.block_off32 = NULL;
  }
  cursor += block_sz;

  vm->heap.num_blocks = num_blocks;
  vm->heap.wide_blocks = wide_blocks;

  /* Movable heap starts right after metadata */
  vm->heap.base = cursor;
  vm->heap.start = MW_HEAP_MIN_OFF;
  vm->heap.top = MW_HEAP_MIN_OFF;
  vm->heap.limit = (uint32_t)heap_sz;
  vm->heap.first_dead_off = MW_HEAP_MIN_OFF;
  vm->heap.arena_bytes = (uint32_t)arena_size;
  vm->heap.heap_peak = MW_HEAP_MIN_OFF;

  /* Zero 8-byte null sentinel guard at heap offset [0..7] */
  memset(vm->heap.base, 0, MW_HEAP_MIN_OFF);

  /* Mirror hot heap_base pointer in MwVM first 128 bytes */
  vm->heap_base = vm->heap.base;
  vm->budget = INT32_MAX;

  /* Initialize core MwValue roots to MW_VAL_NULL (important in 64-bit NaN-boxing!) */
  vm->fiber = MW_VAL_NULL;
  vm->modules = MW_VAL_NULL;
  vm->active_module = MW_VAL_NULL;
  vm->core_module = MW_VAL_NULL;
  vm->method_names = MW_VAL_NULL;
  vm->class_table = MW_VAL_NULL;
  vm->foreign_methods = MW_VAL_NULL;
  vm->foreign_allocs = MW_VAL_NULL;
  vm->foreign_finalizers = MW_VAL_NULL;
  vm->rom_modules = MW_VAL_NULL;
  vm->rom_sym_remap = MW_VAL_NULL;
#if !MW_OPT_FIBERS
  vm->exec.regs = MW_VAL_NULL;
  vm->exec.frames = MW_VAL_NULL;
  vm->exec.open_upvalues = MW_VAL_NULL;
  vm->exec.error = MW_VAL_NULL;
#endif
  for (uint32_t i = 0u; i < MW_MAX_TEMP_ROOTS; i++) {
    vm->temp_roots[i] = MW_VAL_NULL;
  }

  /* Initialize non-moving handle free list */
  if (max_handles > 0u) {
    vm->free_handle_head = 0u;
    for (uint32_t i = 0u; i < max_handles; i++) {
      vm->handles[i].value = MW_VAL_UNDEFINED;
      vm->handles[i].next_free = (i + 1u < max_handles) ? (i + 1u) : UINT32_MAX;
    }
  } else {
    vm->free_handle_head = UINT32_MAX;
  }

  if (config != NULL) {
    vm->config = *config;
  } else {
    mw_config_init(&vm->config);
  }

  /* Mount built-in ROM Segment 0 singletons */
  mw_rom0_mount(vm);

  return vm;
}

void mw_arena_destroy_vm(MwVM *vm) {
  if (vm == NULL) {
    return;
  }
  /* Run per-class & test finalizers on all live foreign objects before teardown */
  if (vm->test_finalize_fn != NULL || mw_is_ram_obj(vm->foreign_finalizers)) {
    const uint8_t *ftbl = NULL;
    uint32_t ftbl_cap = 0u;
    if (mw_is_ram_obj(vm->foreign_finalizers)) {
      const MwObjRawBytes *frb = (const MwObjRawBytes *)mw_as_obj(vm, vm->foreign_finalizers);
      ftbl = mw_raw_data_const(frb);
      ftbl_cap = mw_hdr_aux24(frb->hdr) / (uint32_t)sizeof(MwForeignFinalizerFn);
    }
    uint32_t off = vm->heap.start;
    while (off < vm->heap.top) {
      MwObj *obj = (MwObj *)(vm->heap.base + off);
      uint32_t sz = mw_obj_size(obj);
      if (mw_hdr_type(obj->hdr) == MW_OBJ_FOREIGN) {
        MwObjForeign *f = (MwObjForeign *)obj;
        uint16_t fcid = mw_foreign_class_id(f);
        MwForeignFinalizerFn fin = NULL;
        if (ftbl != NULL && fcid < ftbl_cap) {
          memcpy(&fin, ftbl + (size_t)fcid * sizeof(MwForeignFinalizerFn),
                 sizeof(MwForeignFinalizerFn));
        }
        if (fin != NULL) {
          fin(mw_foreign_data(f), (size_t)f->size, vm->config.user_data);
        } else if (vm->test_finalize_fn != NULL) {
          vm->test_finalize_fn(mw_foreign_data(f), (size_t)f->size, vm->config.user_data);
        }
      }
      off += sz;
    }
  }
  if (vm->owned_arena != NULL && vm->config.realloc_fn != NULL) {
    MwReallocFn fn = vm->config.realloc_fn;
    void *ud = vm->config.user_data;
    void *mem = vm->owned_arena;
    fn(mem, 0u, ud);
  }
}

MW_NOINLINE uint32_t mw_alloc_slow(MwVM *vm, uint32_t size_aligned) {
  MwHeap *h = &vm->heap;
  MW_ASSERT((size_aligned & (MW_HEAP_ALIGN - 1u)) == 0u);
  MW_ASSERT(size_aligned >= MW_HEAP_ALIGN);

#if MW_OPT_OOM_INJECT
  if (h->oom_countdown > 0) {
    h->oom_countdown--;
    if (h->oom_countdown == 0) {
      h->oom_flag = true;
      return 0u;
    }
  }
#endif

#if MW_STRESS_GC
  /* Reserve 8 bytes headroom so alternating start=8 <-> 16 never overflows limit */
  uint32_t eff_limit = (h->start == MW_HEAP_MIN_OFF) ? (h->limit - 8u) : h->limit;
  if (!h->gc_inhibit) {
    mw_gc_collect(vm);
    eff_limit = (h->start == MW_HEAP_MIN_OFF) ? (h->limit - 8u) : h->limit;
  }
  if (size_aligned > eff_limit - h->start) {
    h->oom_flag = true;
    return 0u;
  }
  if (h->top <= eff_limit && size_aligned <= eff_limit - h->top) {
    uint32_t off = h->top;
    h->top += size_aligned;
    if (h->top > h->heap_peak) {
      h->heap_peak = h->top;
    }
    return off;
  }
  h->oom_flag = true;
  return 0u;
#else
  if (size_aligned > h->limit - h->start) {
    h->oom_flag = true;
    return 0u;
  }

  /* Fast retry in case caller came directly to slow path (e.g. OOM_INJECT active) */
  if (h->top <= h->limit && size_aligned <= h->limit - h->top) {
    uint32_t off = h->top;
    h->top += size_aligned;
    if (h->top > h->heap_peak) {
      h->heap_peak = h->top;
    }
    return off;
  }

  /* Trigger full Compressor sliding mark-compact GC */
  if (!h->gc_inhibit) {
    mw_gc_collect(vm);
  }

  if (h->top <= h->limit && size_aligned <= h->limit - h->top) {
    uint32_t off = h->top;
    h->top += size_aligned;
    if (h->top > h->heap_peak) {
      h->heap_peak = h->top;
    }
    return off;
  }

  h->oom_flag = true;
  return 0u;
#endif
}

MwHandle *mw_handle_alloc(MwVM *vm, MwValue val) {
  if (vm->free_handle_head == UINT32_MAX) {
    return NULL;
  }
  uint32_t idx = vm->free_handle_head;
  MwHandle *h = &vm->handles[idx];
  vm->free_handle_head = h->next_free;
  h->value = val;
  h->next_free = UINT32_MAX;
  return h;
}

void mw_handle_free(MwVM *vm, MwHandle *handle) {
  if (handle == NULL) {
    return;
  }
  MW_ASSERT(handle >= vm->handles && handle < vm->handles + vm->max_handles);
  uint32_t idx = (uint32_t)(handle - vm->handles);
  handle->value = MW_VAL_UNDEFINED;
  handle->next_free = vm->free_handle_head;
  vm->free_handle_head = idx;
}

void mw_heap_get_stats(const MwVM *vm, MwHeapStats *out) {
  if (out == NULL) {
    return;
  }
  const MwHeap *h = &vm->heap;
  out->arena_bytes = h->arena_bytes;
  out->heap_capacity = h->limit - h->start;
  out->heap_used = h->top - h->start;
  out->heap_peak = (h->heap_peak > h->start) ? (h->heap_peak - h->start) : 0u;
  out->gc_count = h->gc_count;
  out->gc_bytes_reclaimed = h->gc_bytes_reclaimed;
  out->gc_prefix_skips = h->gc_prefix_skips;
  out->gc_overflow_scans = h->gc_overflow_scans;
}
