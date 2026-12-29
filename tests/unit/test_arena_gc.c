#include "mem/mw_mem.h"
#include "mw_test.h"

/* Helpers to construct raw heap objects cleanly for Phase 1 GC testing */
static MwValue make_str_obj(MwVM *vm, const char *s) {
  uint32_t len = (uint32_t)strlen(s);
  uint32_t sz = (uint32_t)sizeof(MwObjString) + len + 1u;
  uint32_t off = mw_alloc_raw(vm, sz);
  if (off == 0u) {
    return MW_VAL_NULL;
  }
  MwObjString *str = (MwObjString *)(vm->heap_base + off);
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii((const uint8_t *)s, len, &is_ascii);
  str->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, len);
  str->hash = hash;
  memcpy(mw_str_bytes_mut(str), s, len + 1u);
  return mw_ram_val(off);
}

static MwValue make_val_array(MwVM *vm, uint32_t cap) {
  uint32_t sz = (uint32_t)sizeof(MwObjArray) + cap * (uint32_t)sizeof(MwValue);
  uint32_t off = mw_alloc_raw(vm, sz);
  if (off == 0u) {
    return MW_VAL_NULL;
  }
  MwObjArray *arr = (MwObjArray *)(vm->heap_base + off);
  arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, cap);
  MwValue *vals = mw_arr_vals(arr);
  for (uint32_t i = 0u; i < cap; i++) {
    vals[i] = MW_VAL_NULL;
  }
  return mw_ram_val(off);
}

static MwValue make_raw_bytes(MwVM *vm, uint32_t len) {
  uint32_t sz = (uint32_t)sizeof(MwObjRawBytes) + len;
  uint32_t off = mw_alloc_raw(vm, sz);
  if (off == 0u) {
    return MW_VAL_NULL;
  }
  MwObjRawBytes *rb = (MwObjRawBytes *)(vm->heap_base + off);
  rb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, len);
  memset(mw_raw_data(rb), 0, len);
  return mw_ram_val(off);
}

static void test_static_arena_4kb_and_alignment(void) {
  /* Verify VM boots cleanly in a 4 KB static arena even with misaligned base pointer */
  uint8_t raw_buf[4096 + 8];
  MwVM *vm = mw_arena_init_vm(raw_buf + 3, 4096u, NULL, 8u);
  MW_CHECK(vm != NULL);
  MW_CHECK(mw_heap_verify(vm));

  MwHeapStats st;
  mw_heap_get_stats(vm, &st);
  MW_CHECK(st.heap_capacity >= 1500u);
  MW_CHECK_EQ_U32(st.heap_used, 0u);

  MwRootScope rs = mw_roots_enter(vm);
  MwValue s = make_str_obj(vm, "microWren_on_4KB_SRAM");
  MW_CHECK(mw_is_ram_obj(s));
  MwRoot r = mw_root_push(&rs, s);
  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));

  const MwObjString *after = (const MwObjString *)mw_as_obj(vm, mw_root_get(&rs, r));
  MW_CHECK(strcmp((const char *)mw_str_bytes(after), "microWren_on_4KB_SRAM") == 0);

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_compaction_and_dense_prefix(void) {
  uint8_t arena[16384];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 16u);
  MW_CHECK(vm != NULL);

  MwRootScope rs = mw_roots_enter(vm);

  /* Allocate A (live), B (dead), C (live), D (dead), E (live) */
  MwRoot ra = mw_root_push(&rs, make_str_obj(vm, "AAAA_settled_prefix"));
  (void)make_str_obj(vm, "BBBB_garbage_01234567890123456789");
  MwRoot rc = mw_root_push(&rs, make_str_obj(vm, "CCCC_survives_slide"));
  (void)make_str_obj(vm, "DDDD_garbage_abcdefghijklmnopqrstuvwxyz");
  MwRoot re = mw_root_push(&rs, make_str_obj(vm, "EEEE_survives_slide"));

  /* Also link E from a handle */
  MwHandle *he = mw_handle_alloc(vm, mw_root_get(&rs, re));
  MW_CHECK(he != NULL);

  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));

  MwHeapStats st1;
  mw_heap_get_stats(vm, &st1);
  MW_CHECK(st1.gc_bytes_reclaimed > 0u);

  /* Verify strings intact */
  MW_CHECK(strcmp((const char *)mw_str_bytes((const MwObjString *)mw_as_obj(vm, mw_root_get(&rs, ra))),
                  "AAAA_settled_prefix") == 0);
  MW_CHECK(strcmp((const char *)mw_str_bytes((const MwObjString *)mw_as_obj(vm, mw_root_get(&rs, rc))),
                  "CCCC_survives_slide") == 0);
  MW_CHECK(strcmp((const char *)mw_str_bytes((const MwObjString *)mw_as_obj(vm, he->value)),
                  "EEEE_survives_slide") == 0);
  MW_CHECK(he->value == mw_root_get(&rs, re));

  /* Second GC with ZERO garbage must trigger Dense-Prefix Skip (unless STRESS_GC=1) */
  uint32_t skips_before = vm->heap.gc_prefix_skips;
  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));
#if !MW_STRESS_GC
  MW_CHECK_EQ_U32(vm->heap.gc_prefix_skips, skips_before + 1u);
#else
  MW_UNUSED(skips_before);
#endif

  mw_handle_free(vm, he);
  mw_roots_leave(&rs);

  /* Drop all roots: entire heap reclaims to 0 bytes used! */
  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));
  MwHeapStats st2;
  mw_heap_get_stats(vm, &st2);
  MW_CHECK_EQ_U32(st2.heap_used, 0u);

  mw_arena_destroy_vm(vm);
}

static void test_deep_graph_gray_overflow_and_cycles(void) {
  /* Build a 220-node linked chain (> MW_GC_GRAY_STACK_SIZE=64) + cycle */
  uint8_t arena[65536];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  MwRootScope rs = mw_roots_enter(vm);
  MwRoot head = mw_root_push(&rs, MW_VAL_NULL);
  MwRoot tail = mw_root_push(&rs, MW_VAL_NULL);

  for (uint32_t i = 0u; i < 220u; i++) {
    /* Allocate garbage in between to force compaction moves */
    (void)make_str_obj(vm, "transient_garbage_padding");
    MwValue node = make_val_array(vm, 2u);
    MW_CHECK(mw_is_ram_obj(node));
    MwRoot rnode = mw_root_push(&rs, node);
    MwValue label = make_str_obj(vm, "node_payload");
    MW_CHECK(mw_is_ram_obj(label));

    MwObjArray *arr = (MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, rnode));
    MwValue *vals = mw_arr_vals(arr);
    vals[0] = mw_root_get(&rs, head);
    vals[1] = label;

    if (mw_is_null(mw_root_get(&rs, tail))) {
      mw_root_set(&rs, tail, mw_root_get(&rs, rnode));
    }
    mw_root_set(&rs, head, mw_root_get(&rs, rnode));
    rs.vm->temp_root_top = rnode.slot; /* pop rnode */
  }

  /* Create a cycle: tail[0] = head */
  MwObjArray *tarr = (MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, tail));
  mw_arr_vals(tarr)[0] = mw_root_get(&rs, head);

  /* Also build a wide fan-out tree to guarantee gray stack > 64 simultaneously */
  MwRoot fan = mw_root_push(&rs, make_val_array(vm, 96u));
  for (uint32_t i = 0u; i < 96u; i++) {
    MwValue child = make_val_array(vm, 1u);
    MW_CHECK(mw_is_ram_obj(child));
    MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, fan));
    mw_arr_vals(farr)[i] = child;
  }

  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));
  MW_CHECK(vm->heap.gc_overflow_scans > 0u);

  /* Traverse entire 220-node cycle verifying every payload survived intact */
  MwValue cur = mw_root_get(&rs, head);
  for (uint32_t i = 0u; i < 220u; i++) {
    MW_CHECK(mw_is_ram_obj(cur));
    const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, cur);
    const MwValue *vals = (const MwValue *)(arr + 1);
    const MwObjString *lbl = (const MwObjString *)mw_as_obj(vm, vals[1]);
    MW_CHECK(strcmp((const char *)mw_str_bytes(lbl), "node_payload") == 0);
    cur = vals[0];
  }
  MW_CHECK(cur == mw_root_get(&rs, head));

  /* Drop cyclic graph: verify cycle is completely reclaimed! */
  mw_roots_leave(&rs);
  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));
  MwHeapStats st;
  mw_heap_get_stats(vm, &st);
  MW_CHECK_EQ_U32(st.heap_used, 0u);

  mw_arena_destroy_vm(vm);
}

static void test_pass3_epilogue_mixed_class_40_fields(void) {
  /* Tests the Pass 3 Epilogue Invariant:
   * MwObjClass with 40 fields (>32, using ref_bitmap_ext) allocated BEFORE its MwObjInstance,
   * with dead garbage before the class so BOTH class, ref_bitmap_ext, and instance move! */
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  MwRootScope rs = mw_roots_enter(vm);

  /* Garbage at very bottom so everything slides downward */
  (void)make_str_obj(vm, "garbage_before_class_table_0123456789");

  /* Create class_table with 4 slots */
  vm->class_table = make_val_array(vm, 4u);
  vm->class_count = 4u;

  /* Create ref_bitmap_ext (4 bytes for fields 32..63): set bit 5 -> field 37 is a Ref! */
  MwRoot rext = mw_root_push(&rs, make_raw_bytes(vm, 4u));
  mw_write_u32_le(mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(&rs, rext))),
                  1u << 5u);

  /* Allocate MwObjClass (cid=1, num_fields=40) BEFORE the instance */
  uint32_t coff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjClass));
  MW_CHECK(coff != 0u);
  MwObjClass *cls = (MwObjClass *)(vm->heap_base + coff);
  memset(cls, 0, sizeof(*cls));
  cls->hdr.word = mw_hdr_make(MW_OBJ_CLASS, 0u, (40u << 16u) | 1u);
  cls->metaclass = MW_VAL_NULL;
  cls->superclass = MW_VAL_NULL;
  cls->name = MW_VAL_NULL;
  cls->methods = MW_VAL_NULL;
  cls->attributes = MW_VAL_NULL;
  cls->ref_bitmap = (1u << 2u); /* Field 2 is Ref; all others in 0..31 are RAW! */
  cls->ref_bitmap_ext = mw_root_get(&rs, rext);
  cls->inst_flags = MW_INST_FLAG_MIXED_REFS;

  MwObjArray *ct = (MwObjArray *)mw_as_ram_ptr(vm, vm->class_table);
  mw_arr_vals(ct)[1] = mw_ram_val(coff);

  /* More garbage between class and instance */
  (void)make_str_obj(vm, "more_garbage_between_class_and_instance");

  /* Allocate mixed MwObjInstance (cid=1, 40 fields) */
  uint32_t ioff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjInstance) + 40u * (uint32_t)sizeof(MwReg));
  MW_CHECK(ioff != 0u);
  MwRoot rinst = mw_root_push(&rs, mw_ram_val(ioff));
  MwObjInstance *inst = (MwObjInstance *)mw_as_ram_ptr(vm, mw_root_get(&rs, rinst));
  inst->hdr.word = mw_hdr_make(MW_OBJ_INSTANCE, MW_INST_FLAG_MIXED_REFS, (40u << 16u) | 1u);
  MwReg *fields = mw_inst_fields(inst);
  for (uint32_t i = 0u; i < 40u; i++) {
    /* Fill ALL raw slots with fake RAM-like offsets (0x00000008 + i*4) that would CRASH
     * if GC ever mistook them for MwValue pointers! */
    fields[i].u32 = 8u + i * 4u;
  }
  fields[2].val = MW_VAL_NULL;
  fields[37].val = MW_VAL_NULL;

  MwRoot rs2 = mw_root_push(&rs, make_str_obj(vm, "ref_field_2"));
  MwRoot rs37 = mw_root_push(&rs, make_str_obj(vm, "ref_field_37"));
  inst = (MwObjInstance *)mw_as_ram_ptr(vm, mw_root_get(&rs, rinst));
  mw_inst_fields(inst)[2].val = mw_root_get(&rs, rs2);
  mw_inst_fields(inst)[37].val = mw_root_get(&rs, rs37);

  /* Pop string/ext temp roots so they are ONLY kept alive via instance & class! */
  rs.vm->temp_root_top = rinst.slot + 1u;

  /* Run 3 GCs in a row */
  for (int g = 0; g < 3; g++) {
    mw_gc_collect(vm);
    MW_CHECK(mw_heap_verify(vm));
  }

  /* Verify ref fields 2 & 37 moved & survived, AND every raw field is bit-identical! */
  const MwObjInstance *ia = (const MwObjInstance *)mw_as_obj(vm, mw_root_get(&rs, rinst));
  const MwReg *fa = mw_inst_fields_const(ia);
  MW_CHECK(strcmp((const char *)mw_str_bytes((const MwObjString *)mw_as_obj(vm, fa[2].val)),
                  "ref_field_2") == 0);
  MW_CHECK(strcmp((const char *)mw_str_bytes((const MwObjString *)mw_as_obj(vm, fa[37].val)),
                  "ref_field_37") == 0);
  for (uint32_t i = 0u; i < 40u; i++) {
    if (i != 2u && i != 37u) {
      MW_CHECK_EQ_U32(fa[i].u32, 8u + i * 4u);
    }
  }

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_inverted_partition_fiber_gc(void) {
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  MwRootScope rs = mw_roots_enter(vm);
  (void)make_str_obj(vm, "dead_prefix_for_fiber_test");

  /* Create MwObjFn with Inverted Partition: num_raw_regs = 3, max_regs = 6 */
  uint32_t fnoff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjFn));
  MW_CHECK(fnoff != 0u);
  MwRoot rfn = mw_root_push(&rs, mw_ram_val(fnoff));
  MwObjFn *fn = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rfn));
  memset(fn, 0, sizeof(*fn));
  fn->hdr.word = mw_hdr_make(MW_OBJ_FN, MW_FN_FLAG_TYPED, 0u);
  fn->module = MW_VAL_NULL;
  fn->code = MW_VAL_NULL;
  fn->constants = MW_VAL_NULL;
  fn->debug_name = MW_VAL_NULL;
  fn->debug_lines = MW_VAL_NULL;
  fn->num_raw_regs = 3u;
  fn->max_regs = 6u;

  /* Allocate MwObjClosure wrapping fn BEFORE fiber to stress Pass 3a ordering! */
  uint32_t cl_off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjClosure));
  MW_CHECK(cl_off != 0u);
  MwRoot rcl = mw_root_push(&rs, mw_ram_val(cl_off));
  MwObjClosure *cl = (MwObjClosure *)mw_as_ram_ptr(vm, mw_root_get(&rs, rcl));
  cl->hdr.word = mw_hdr_make(MW_OBJ_CLOSURE, 0u, 0u);
  cl->fn = mw_root_get(&rs, rfn);

  /* Allocate register buffer (MW_OBJ_RAW_BYTES) + CallFrame array */
  MwRoot rregs = mw_root_push(&rs, make_raw_bytes(vm, 16u * (uint32_t)sizeof(MwReg)));
  uint32_t fr_sz = (uint32_t)sizeof(MwObjArray) + 4u * (uint32_t)sizeof(MwCallFrame);
  uint32_t fr_off = mw_alloc_raw(vm, fr_sz);
  MW_CHECK(fr_off != 0u);
  MwRoot rframes = mw_root_push(&rs, mw_ram_val(fr_off));
  MwObjArray *farr = (MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, rframes));
  farr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_CALL_FRAME, 4u);
  memset(mw_arr_frames(farr), 0, 4u * sizeof(MwCallFrame));

  /* Allocate string & Fiber FIRST so no GC occurs while frames/regs are unattached! */
  MwRoot rstr = mw_root_push(&rs, make_str_obj(vm, "live_in_ref_reg_4"));

#if MW_OPT_FIBERS
  uint32_t fib_off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjFiber));
  MW_CHECK(fib_off != 0u);
  MwObjFiber *fib = (MwObjFiber *)(vm->heap_base + fib_off);
  memset(fib, 0, sizeof(*fib));
  fib->hdr.word = mw_hdr_make(MW_OBJ_FIBER, MW_FIBER_STATE_ROOT, 0u);
  fib->caller = MW_VAL_NULL;
  fib->exec.regs = mw_root_get(&rs, rregs);
  fib->exec.frames = mw_root_get(&rs, rframes);
  fib->exec.open_upvalues = MW_VAL_NULL;
  fib->exec.error = MW_VAL_NULL;
  fib->exec.frame_count = 1u;
  vm->fiber = mw_ram_val(fib_off);
#else
  vm->exec.regs = mw_root_get(&rs, rregs);
  vm->exec.frames = mw_root_get(&rs, rframes);
  vm->exec.open_upvalues = MW_VAL_NULL;
  vm->exec.error = MW_VAL_NULL;
  vm->exec.frame_count = 1u;
#endif

  /* Now populate raw regs [0..2], ref regs [3..5], and frame[0].callee (zero allocs!) */
  MwReg *regs = (MwReg *)mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, mw_root_get(&rs, rregs)));
  regs[0].u32 = 0x00000010u; /* Looks like a RAM offset — MUST NOT be touched by GC! */
  regs[1].u32 = 0x00000024u;
  regs[2].u32 = 0xDEADBEEFu;
  regs[3].val = MW_VAL_NULL;
  regs[4].val = mw_root_get(&rs, rstr);
  regs[5].val = MW_VAL_TRUE;

  farr = (MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, rframes));
  MwCallFrame *cf = &mw_arr_frames(farr)[0];
  cf->callee = mw_root_get(&rs, rcl);
  cf->reg_base = 0u;

  /* Drop ALL temp roots: everything is ONLY reachable through the fiber! */
  mw_roots_leave(&rs);

  mw_gc_collect(vm);
  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));

#if MW_OPT_FIBERS
  const MwExecState *ex = &((const MwObjFiber *)mw_as_obj(vm, vm->fiber))->exec;
#else
  const MwExecState *ex = &vm->exec;
#endif
  const MwReg *regs_after =
      (const MwReg *)mw_raw_data_const((const MwObjRawBytes *)mw_as_obj(vm, ex->regs));
  MW_CHECK_EQ_U32(regs_after[0].u32, 0x00000010u);
  MW_CHECK_EQ_U32(regs_after[1].u32, 0x00000024u);
  MW_CHECK_EQ_U32(regs_after[2].u32, 0xDEADBEEFu);
  MW_CHECK(mw_is_null(regs_after[3].val));
  MW_CHECK(strcmp((const char *)mw_str_bytes((const MwObjString *)mw_as_obj(vm, regs_after[4].val)),
                  "live_in_ref_reg_4") == 0);
  MW_CHECK(regs_after[5].val == MW_VAL_TRUE);

  mw_arena_destroy_vm(vm);
}

static uint32_t g_finalized_sum = 0u;
static uint32_t g_finalized_count = 0u;

static void test_finalizer_cb(void *data, size_t size, void *user_data) {
  MW_UNUSED(user_data);
  if (size >= 4u) {
    uint32_t tag = mw_read_u32_le((const uint8_t *)data);
    g_finalized_sum += tag;
  }
  g_finalized_count++;
}

static void test_foreign_finalizers_uaf_free(void) {
  uint8_t arena[16384];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);
  vm->test_finalize_fn = test_finalizer_cb;
  g_finalized_sum = 0u;
  g_finalized_count = 0u;

  MwRootScope rs = mw_roots_enter(vm);

  /* Allocate 2 foreign objects: keep #1 rooted, drop #2 */
  uint32_t f1 = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjForeign) + 8u);
  MW_CHECK(f1 != 0u);
  MwObjForeign *fo1 = (MwObjForeign *)(vm->heap_base + f1);
  fo1->hdr.word = mw_hdr_make(MW_OBJ_FOREIGN, 0u, 0u);
  fo1->size = 8u;
  mw_write_u32_le(mw_foreign_data(fo1), 100u);
  MwRoot r1 = mw_root_push(&rs, mw_ram_val(f1));

  uint32_t f2 = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjForeign) + 8u);
  MW_CHECK(f2 != 0u);
  MwObjForeign *fo2 = (MwObjForeign *)(vm->heap_base + f2);
  fo2->hdr.word = mw_hdr_make(MW_OBJ_FOREIGN, 0u, 0u);
  fo2->size = 8u;
  mw_write_u32_le(mw_foreign_data(fo2), 200u);

  /* Trigger GC: f2 must finalize with tag=200; f1 must NOT finalize */
  mw_gc_collect(vm);
  MW_CHECK(mw_heap_verify(vm));
  MW_CHECK_EQ_U32(g_finalized_count, 1u);
  MW_CHECK_EQ_U32(g_finalized_sum, 200u);
  MW_CHECK(mw_is_ram_obj(mw_root_get(&rs, r1)));

  /* Teardown finalizes live f1 with tag=100 */
  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
  MW_CHECK_EQ_U32(g_finalized_count, 2u);
  MW_CHECK_EQ_U32(g_finalized_sum, 300u);
}

int main(void) {
  printf("Running test_arena_gc (MW_VALUE_BITS=%d, STRESS_GC=%d)...\n",
         MW_VALUE_BITS, MW_STRESS_GC);
  MW_RUN_TEST(test_static_arena_4kb_and_alignment);
  MW_RUN_TEST(test_compaction_and_dense_prefix);
  MW_RUN_TEST(test_deep_graph_gray_overflow_and_cycles);
  MW_RUN_TEST(test_pass3_epilogue_mixed_class_40_fields);
  MW_RUN_TEST(test_inverted_partition_fiber_gc);
  MW_RUN_TEST(test_foreign_finalizers_uaf_free);
  printf("test_arena_gc: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
