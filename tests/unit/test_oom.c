#include "mem/mw_mem.h"
#include "mw_test.h"

static bool build_graph_workload(MwVM *vm, MwValue *out_root) {
  MwRootScope rs = mw_roots_enter(vm);

  /* Allocate array of 8 strings — clean rollback on OOM at any step */
  uint32_t arr_sz = (uint32_t)sizeof(MwObjArray) + 8u * (uint32_t)sizeof(MwValue);
  uint32_t aoff = mw_alloc_raw(vm, arr_sz);
  if (aoff == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  MwObjArray *arr = (MwObjArray *)(vm->heap_base + aoff);
  arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, 8u);
  for (uint32_t i = 0u; i < 8u; i++) {
    mw_arr_vals(arr)[i] = MW_VAL_NULL;
  }
  MwRoot rarr = mw_root_push(&rs, mw_ram_val(aoff));

  for (uint32_t i = 0u; i < 8u; i++) {
    uint32_t soff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjString) + 24u);
    if (soff == 0u) {
      mw_roots_leave(&rs);
      return false;
    }
    MwObjString *s = (MwObjString *)(vm->heap_base + soff);
    s->hdr.word = mw_hdr_make(MW_OBJ_STRING, MW_STR_FLAG_ASCII, 23u);
    s->hash = i;
    memset(mw_str_bytes_mut(s), 'A' + (int)i, 23u);
    mw_str_bytes_mut(s)[23] = '\0';

    arr = (MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, rarr));
    mw_arr_vals(arr)[i] = mw_ram_val(soff);
  }

  *out_root = mw_root_get(&rs, rarr);
  mw_roots_leave(&rs);
  return true;
}

static void test_natural_oom_and_recovery(void) {
  /* Tiny 4 KB arena: fill until OOM, verify clean failure & full recovery after GC */
  uint8_t arena[4096];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot keep = mw_root_push(&rs, MW_VAL_NULL);

  /* Keep pushing arrays into a chain until arena is genuinely full */
  uint32_t count = 0u;
  for (;;) {
    uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + 16u * (uint32_t)sizeof(MwValue));
    if (off == 0u) {
      break;
    }
    MwObjArray *arr = (MwObjArray *)(vm->heap_base + off);
    arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, 16u);
    for (uint32_t i = 0u; i < 16u; i++) {
      mw_arr_vals(arr)[i] = MW_VAL_NULL;
    }
    mw_arr_vals(arr)[0] = mw_root_get(&rs, keep);
    mw_root_set(&rs, keep, mw_ram_val(off));
    count++;
    MW_CHECK(count < 1000u);
  }

  MW_CHECK(count > 0u);
  MW_CHECK(vm->heap.oom_flag);
  MW_CHECK(mw_heap_verify(vm));

  /* Drop chain, clear OOM flag, verify VM recovers 100% cleanly! */
  vm->heap.oom_flag = false;
  mw_roots_leave(&rs);
  MW_CHECK_EQ_U32(vm->temp_root_top, 0u);

  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));

  MwValue recovered = MW_VAL_NULL;
  MW_CHECK(build_graph_workload(vm, &recovered));
  MW_CHECK(mw_is_ram_obj(recovered));
  MW_CHECK(mw_heap_verify(vm));

  mw_arena_destroy_vm(vm);
}

static void test_oversized_alloc_returns_zero(void) {
  uint8_t arena[4096];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 4u);
  MW_CHECK(vm != NULL);

  MW_CHECK_EQ_U32(mw_alloc_raw(vm, 1024u * 1024u), 0u);
  MW_CHECK(vm->heap.oom_flag);
  MW_CHECK(mw_heap_verify(vm));

  mw_arena_destroy_vm(vm);
}

#if MW_OPT_OOM_INJECT
static void test_oom_fault_injection_sweep(void) {
  uint8_t arena[16384];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  /* Sweep countdown 1..15: workload performs 9 allocations, so 1..9 MUST fail cleanly
   * and 10+ MUST succeed! */
  for (int32_t k = 1; k <= 15; k++) {
    vm->heap.oom_flag = false;
    mw_oom_inject_arm(vm, k);

    MwValue res = MW_VAL_NULL;
    bool ok = build_graph_workload(vm, &res);

    mw_oom_inject_disarm(vm);
    MW_CHECK_EQ_U32(vm->temp_root_top, 0u);
    MW_CHECK(mw_heap_verify(vm));

    if (k <= 9) {
      MW_CHECK(!ok);
      MW_CHECK(vm->heap.oom_flag);
    } else {
      MW_CHECK(ok);
      MW_CHECK(mw_is_ram_obj(res));
    }

    /* Post-failure GC and fresh workload must always succeed */
    vm->heap.oom_flag = false;
    mw_gc_collect(vm);
    MW_CHECK(mw_heap_verify(vm));
    MW_CHECK(build_graph_workload(vm, &res));
    MW_CHECK(mw_heap_verify(vm));
  }

  mw_arena_destroy_vm(vm);
}
#endif

int main(void) {
  printf("Running test_oom (MW_VALUE_BITS=%d, STRESS_GC=%d, OOM_INJECT=%d)...\n",
         MW_VALUE_BITS, MW_STRESS_GC, MW_OPT_OOM_INJECT);
  MW_RUN_TEST(test_natural_oom_and_recovery);
  MW_RUN_TEST(test_oversized_alloc_returns_zero);
#if MW_OPT_OOM_INJECT
  MW_RUN_TEST(test_oom_fault_injection_sweep);
#endif
  printf("test_oom: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
