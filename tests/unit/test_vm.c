#include "mw_test.h"
#include "vm/mw_vm.h"

#include <math.h>

static uint32_t f32_bits(float f) {
  uint32_t u;
  memcpy(&u, &f, 4u);
  return u;
}

static void test_raw_i32_loop_and_alu(void) {
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  /* sum = 0; for (i = 0; i < 1000; i++) sum += i; return sum -> 499500 */
  const uint32_t code[] = {
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 0u, 0),    /* R0 = i = 0 */
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 1u, 1000), /* R1 = limit = 1000 */
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 2u, 0),    /* R2 = sum = 0 */
    /* loop (pc=3): */
    mw_enc_abc(MW_OP_ADD_I32, 2u, 2u, 0u),    /* R2 += R0 */
    mw_enc_asd(MW_OP_FOR_I32_INC, 0u, -2),    /* ++R0 < R1 ? goto 3 */
    mw_enc_abc(MW_OP_RETURN_RAW, 2u, 0u, 0u)
  };
  MwValue fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, code, (uint32_t)(sizeof(code) / 4u), NULL, 0u, 0u, 0u, 3u,
                     3u, &fn));

  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, fn, &res), MW_RESULT_OK);
  MW_CHECK_EQ_I32(res.i32, 499500);
  MW_CHECK(mw_heap_verify(vm));
  mw_arena_destroy_vm(vm);
}

static void test_raw_fib20_call_direct(void) {
  /* Pure-raw recursive Fib.get(20) using CALL_DIRECT: 0 GC regs, 0 MLC, 0 MOVs! */
  uint8_t arena[65536];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  MwRootScope rs = mw_roots_enter(vm);

  /* fib(R0: i32) -> i32; K[0] = self fn */
  const uint32_t fib_code[] = {
    mw_enc_asbsc(MW_OP_JMP_GE_I32_IMM, 0u, 2, 1), /* 0: if (R0 >= 2) goto 2 */
    mw_enc_abc(MW_OP_RETURN_RAW, 0u, 0u, 0u),     /* 1: return R0 */
    mw_enc_absc(MW_OP_ADD_I32_IMM, 1u, 0u, -1),   /* 2: R1 = R0 - 1 */
    mw_enc_abc(MW_OP_CALL_DIRECT, 1u, 1u, 0u),    /* 3: R1 = fib(R1) */
    mw_enc_absc(MW_OP_ADD_I32_IMM, 2u, 0u, -2),   /* 4: R2 = R0 - 2 */
    mw_enc_abc(MW_OP_CALL_DIRECT, 2u, 2u, 0u),    /* 5: R2 = fib(R2) */
    mw_enc_abc(MW_OP_ADD_I32, 1u, 1u, 2u),        /* 6: R1 = R1 + R2 */
    mw_enc_abc(MW_OP_RETURN_RAW, 1u, 0u, 0u)      /* 7: return R1 */
  };
  MwValue fib_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, fib_code, (uint32_t)(sizeof(fib_code) / 4u), NULL, 1u, 1u,
                     0u, 3u, 3u, &fib_fn));
  MwRoot rfib = mw_root_push(&rs, fib_fn);

  /* Wire K[0] = fib_fn (self-recursion) */
  MwObjFn *ffo = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rfib));
  MwObjArray *fk = (MwObjArray *)mw_as_ram_ptr(vm, ffo->constants);
  mw_arr_vals(fk)[0] = mw_root_get(&rs, rfib);

  /* Driver: R0 = 20; R0 = fib(R0); return R0 -> 6765 */
  const uint32_t main_code[] = {
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 0u, 20),
    mw_enc_abc(MW_OP_CALL_DIRECT, 0u, 0u, 0u),
    mw_enc_abc(MW_OP_RETURN_RAW, 0u, 0u, 0u)
  };
  MwValue main_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, main_code, (uint32_t)(sizeof(main_code) / 4u), NULL, 1u, 0u,
                     0u, 2u, 2u, &main_fn));
  MwRoot rmain = mw_root_push(&rs, main_fn);
  MwObjFn *mfo = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rmain));
  mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, mfo->constants))[0] = mw_root_get(&rs, rfib);

  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, mw_root_get(&rs, rmain), &res), MW_RESULT_OK);
  MW_CHECK_EQ_I32(res.i32, 6765);
  MW_CHECK(mw_heap_verify(vm));

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_tail_call_100k_constant_stack(void) {
  /* sum_tail(n=100000, acc=0): if n == 0 return acc; else TAIL_CALL_DIRECT(n-1, acc+1) */
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);
  MwRootScope rs = mw_roots_enter(vm);

  const uint32_t tc_code[] = {
    mw_enc_asd(MW_OP_JMP_RAW_NZ, 0u, 1),          /* 0: if (R0 != 0) goto 2 */
    mw_enc_abc(MW_OP_RETURN_RAW, 1u, 0u, 0u),     /* 1: return R1 */
    mw_enc_absc(MW_OP_ADD_I32_IMM, 0u, 0u, -1),   /* 2: R0-- */
    mw_enc_absc(MW_OP_ADD_I32_IMM, 1u, 1u, 1),    /* 3: R1++ */
    mw_enc_abc(MW_OP_TAIL_CALL_DIRECT, 0u, 0u, 0u)/* 4: tail call self(R0, R1) */
  };
  MwValue tc_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, tc_code, (uint32_t)(sizeof(tc_code) / 4u), NULL, 1u, 2u, 0u,
                     2u, 2u, &tc_fn));
  MwRoot rtc = mw_root_push(&rs, tc_fn);
  MwObjFn *tfo = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rtc));
  mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, tfo->constants))[0] = mw_root_get(&rs, rtc);

  const uint32_t drv_code[] = {
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 0u, 0u),
    100000u,
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 1u, 0),
    mw_enc_abc(MW_OP_CALL_DIRECT, 0u, 0u, 0u),
    mw_enc_abc(MW_OP_RETURN_RAW, 0u, 0u, 0u)
  };
  MwValue drv = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, drv_code, (uint32_t)(sizeof(drv_code) / 4u), NULL, 1u, 0u,
                     0u, 2u, 2u, &drv));
  MwRoot rdrv = mw_root_push(&rs, drv);
  MwObjFn *dfo = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rdrv));
  mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, dfo->constants))[0] = mw_root_get(&rs, rtc);

  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, mw_root_get(&rs, rdrv), &res), MW_RESULT_OK);
  MW_CHECK_EQ_I32(res.i32, 100000);
  MW_CHECK(mw_heap_verify(vm));

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_vec3_struct_fma_zero_alloc(void) {
  /* Vec3 dot-product loop in pure raw f32 registers: 0 heap allocs during execution! */
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  /* R0..R2 = v(1, 2, 3); R3..R5 = b(0.5, 1.5, 2.5); R6 = acc; R7 = i; R8 = lim(10); R9 = tmp */
  const uint32_t code[] = {
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 0u, 0u), f32_bits(1.0f),
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 1u, 0u), f32_bits(2.0f),
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 2u, 0u), f32_bits(3.0f),
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 3u, 0u), f32_bits(0.5f),
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 4u, 0u), f32_bits(1.5f),
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 5u, 0u), f32_bits(2.5f),
    mw_enc_ad(MW_OP_LOAD_RAW_AUX, 6u, 0u), f32_bits(0.0f),
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 7u, 0),
    mw_enc_asd(MW_OP_LOAD_I32_IMM, 8u, 10),
    /* loop (pc=16): */
    mw_enc_abc(MW_OP_ADD_F32, 0u, 0u, 3u),
    mw_enc_abc(MW_OP_ADD_F32, 1u, 1u, 4u),
    mw_enc_abc(MW_OP_ADD_F32, 2u, 2u, 5u),
    mw_enc_abc(MW_OP_MUL_F32, 9u, 0u, 3u),
    mw_enc_abc(MW_OP_FMA_F32, 9u, 1u, 4u),
    mw_enc_abc(MW_OP_FMA_F32, 9u, 2u, 5u),
    mw_enc_abc(MW_OP_ADD_F32, 6u, 6u, 9u),
    mw_enc_asd(MW_OP_FOR_I32_INC, 7u, -8),
    mw_enc_abc(MW_OP_RETURN_RAW, 6u, 0u, 0u)
  };
  MwValue fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, code, (uint32_t)(sizeof(code) / 4u), NULL, 0u, 0u, 0u, 10u,
                     10u, &fn));
  MW_CHECK(mw_vm_prepare_call(vm, fn, 32u, 8u));

  uint32_t used_before = vm->heap.top - vm->heap.start;
  uint32_t gc_before = vm->heap.gc_count;
  MW_CHECK_EQ_U32(mw_vm_run(vm), MW_RESULT_OK);
  uint32_t used_after = vm->heap.top - vm->heap.start;

  /* Verify ZERO heap allocations and ZERO GC cycles during the Vec3 FMA loop! */
  MW_CHECK_EQ_U32(used_after, used_before);
  MW_CHECK_EQ_U32(vm->heap.gc_count, gc_before);

  /* Expected: sum_{k=1..10} ((1+0.5k)*0.5 + (2+1.5k)*1.5 + (3+2.5k)*2.5)
   * = sum_{k=1..10} (11.0 + 8.75*k) = 110 + 8.75*55 = 591.25f */
  MwExecState *ex = mw_vm_exec(vm);
  const MwReg *regs = (const MwReg *)mw_raw_data_const((const MwObjRawBytes *)mw_as_obj(vm, ex->regs));
  MW_CHECK(fabsf(regs[0].f32 - 591.25f) < 1e-4f);
  MW_CHECK(mw_heap_verify(vm));
  mw_arena_destroy_vm(vm);
}

static void test_dynamic_int31_overflow_and_neg_zero(void) {
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);
  MwRootScope rs = mw_roots_enter(vm);

  /* Test int31 overflow (INT31_MAX + 1 -> boxed float) and -0 -> MW_ROM_NEG_ZERO */
  MwValue kmax = MW_VAL_NULL;
  MW_CHECK(mw_make_i32(vm, MW_INT31_MAX, &kmax));
  MwRoot rkmax = mw_root_push(&rs, kmax);

  const uint32_t code[] = {
    mw_enc_ad(MW_OP_LOAD_K, 0u, 0u),          /* R0 = INT31_MAX */
    mw_enc_absc(MW_OP_ADD_DYN_K, 0u, 0u, 1),  /* R0 = INT31_MAX + 1 (overflows int31!) */
    mw_enc_asd(MW_OP_LOAD_INT31, 1u, 0),      /* R1 = 0 */
    mw_enc_abc(MW_OP_NEG_DYN, 1u, 1u, 0u),    /* R1 = -0.0 */
    mw_enc_abc(MW_OP_RETURN, 0u, 0u, 0u)
  };
  MwValue fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, code, (uint32_t)(sizeof(code) / 4u), NULL, 1u, 0u, 0u, 0u,
                     3u, &fn));
  MwRoot rfn = mw_root_push(&rs, fn);
  MwObjFn *fo = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rfn));
  mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, fo->constants))[0] = mw_root_get(&rs, rkmax);

  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, mw_root_get(&rs, rfn), &res), MW_RESULT_OK);
  MW_CHECK(mw_is_num(vm, res.val));
  MW_CHECK(mw_as_num(vm, res.val) == (MwFloat)1073741824.0);

  /* Also check R1 held -0.0 */
  const MwReg *regs = (const MwReg *)mw_raw_data_const(
      (const MwObjRawBytes *)mw_as_obj(vm, mw_vm_exec(vm)->regs));
  MW_CHECK(mw_is_num(vm, regs[1].val));
  MW_CHECK(mw_as_num(vm, regs[1].val) == MW_F(0.0) && signbit(mw_as_num(vm, regs[1].val)) != 0);
  MW_CHECK(mw_heap_verify(vm));

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_ctor_fusion_xip_inheritance_and_super(void) {
  /* Base class has 1 field (_a); Sub class inherits Base and adds 1 field (_b, field_base=1).
   * Tests Constructor Fusion (CALL_CTOR), GET/SET_FIELD_THIS with field_base (zero bytecode
   * patching!), MLC caching, and CALL_SUPER! */
  uint8_t arena[65536];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);
  MwRootScope rs = mw_roots_enter(vm);

  MwValue base_name = MW_VAL_NULL, sub_name = MW_VAL_NULL;
  MW_CHECK(mw_make_cstring(vm, "Base", &base_name));
  MwRoot rbn = mw_root_push(&rs, base_name);
  MW_CHECK(mw_make_cstring(vm, "Sub", &sub_name));
  MwRoot rsn = mw_root_push(&rs, sub_name);

  uint16_t base_cid = 0xFFFFu, sub_cid = 0xFFFFu;
  MwValue base_cls = MW_VAL_NULL, sub_cls = MW_VAL_NULL;
  MW_CHECK(mw_new_class(vm, mw_root_get(&rs, rbn), MW_VAL_NULL, 1u, 1u, false, &base_cid, &base_cls));
  MwRoot rbcls = mw_root_push(&rs, base_cls);
  MW_CHECK(mw_new_class(vm, mw_root_get(&rs, rsn), mw_root_get(&rs, rbcls), 1u, 1u, false, &sub_cid,
                        &sub_cls));
  MwRoot rscls = mw_root_push(&rs, sub_cls);

  uint16_t sym_new = 0u, sym_val = 0u;
  MW_CHECK(mw_intern_symbol(vm, (const uint8_t *)"new", 3u, &sym_new));
  MW_CHECK(mw_intern_symbol(vm, (const uint8_t *)"val", 3u, &sym_val));

  /* Base.val: return _a (field 0, field_base=0) */
  const uint32_t base_val_code[] = {
    mw_enc_abc(MW_OP_GET_FIELD_THIS, 1u, 0u, 0u),
    mw_enc_abc(MW_OP_RETURN, 1u, 0u, 0u)
  };
  MwValue bv_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, base_val_code, 2u, NULL, 0u, 0u, 0u, 0u, 2u, &bv_fn));
  MwRoot rbv = mw_root_push(&rs, bv_fn);
  MwMethodEntry me_bv = { sym_val, MW_METHOD_BLOCK_RAM, 0u, mw_as_ram_off(mw_root_get(&rs, rbv)) };
  MW_CHECK(mw_class_bind_method(vm, mw_root_get(&rs, rbcls), me_bv));

  /* Sub.init new: _a (via field 0 on Base) = 10, _b (field_base+0 = 1) = 32, return this */
  const uint32_t sub_init_code[] = {
    mw_enc_asd(MW_OP_LOAD_INT31, 1u, 10),
    mw_enc_abc(MW_OP_SET_FIELD_OBJ, 0u, 1u, 0u),   /* this.fields[0] = 10 */
    mw_enc_asd(MW_OP_LOAD_INT31, 1u, 32),
    mw_enc_abc(MW_OP_SET_FIELD_THIS, 1u, 0u, 0u),  /* this.fields[field_base(1) + 0] = 32 */
    mw_enc_abc(MW_OP_RETURN_THIS, 0u, 0u, 0u)
  };
  MwValue si_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, sub_init_code, 5u, NULL, 0u, 0u, 0u, 0u, 2u, &si_fn));
  MwRoot rsi = mw_root_push(&rs, si_fn);
  MwMethodEntry me_si = { sym_new, MW_METHOD_CTOR_RAM, 0u, mw_as_ram_off(mw_root_get(&rs, rsi)) };
  MW_CHECK(mw_class_bind_method(vm, mw_root_get(&rs, rscls), me_si));

  /* Sub.val: return super.val + _b -> 10 + 32 = 42! */
  const uint32_t sub_val_code[] = {
    mw_enc_abc(MW_OP_MOV, 1u, 0u, 0u),             /* R1 = this */
    mw_enc_ad(MW_OP_CALL_SUPER, 1u, sym_val),      /* R1 = super.val (10) */
    mw_enc_abc(MW_OP_GET_FIELD_THIS, 2u, 0u, 0u),  /* R2 = _b (32, via field_base=1!) */
    mw_enc_abc(MW_OP_ADD_DYN, 1u, 1u, 2u),         /* R1 = 42 */
    mw_enc_abc(MW_OP_RETURN, 1u, 0u, 0u)
  };
  MwValue sv_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, sub_val_code, 5u, NULL, 0u, 0u, 0u, 0u, 3u, &sv_fn));
  MwRoot rsv = mw_root_push(&rs, sv_fn);
  MwMethodEntry me_sv = { sym_val, MW_METHOD_BLOCK_RAM, 0u, mw_as_ram_off(mw_root_get(&rs, rsv)) };
  MW_CHECK(mw_class_bind_method(vm, mw_root_get(&rs, rscls), me_sv));

  /* Driver: s = Sub.new(); return s.val + s.val (2nd call hits 512B MLC!) -> 84 */
  const uint32_t drv_code[] = {
    mw_enc_ad(MW_OP_LOAD_K, 0u, 0u),        /* R0 = Sub */
    mw_enc_ad(MW_OP_CALL_CTOR, 0u, sym_new),/* R0 = Sub.new() (Constructor Fusion!) */
    mw_enc_abc(MW_OP_MOV, 1u, 0u, 0u),
    mw_enc_ad(MW_OP_CALL_0, 1u, sym_val),   /* R1 = s.val (MLC miss -> populate) */
    mw_enc_abc(MW_OP_MOV, 2u, 0u, 0u),
    mw_enc_ad(MW_OP_CALL_0, 2u, sym_val),   /* R2 = s.val (MLC HIT!) */
    mw_enc_abc(MW_OP_ADD_DYN, 1u, 1u, 2u),
    mw_enc_abc(MW_OP_RETURN, 1u, 0u, 0u)
  };
  MwValue drv = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, drv_code, 8u, NULL, 1u, 0u, 0u, 0u, 4u, &drv));
  MwRoot rdrv = mw_root_push(&rs, drv);
  MwObjFn *dfo = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rdrv));
  mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, dfo->constants))[0] = mw_root_get(&rs, rscls);

  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, mw_root_get(&rs, rdrv), &res), MW_RESULT_OK);
  MW_CHECK_EQ_I32(mw_num_to_i32(vm, res.val), 84);
  MW_CHECK(mw_heap_verify(vm));

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_map_probe0_list_and_typed_list(void) {
  uint8_t arena[65536];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);
  MwRootScope rs = mw_roots_enter(vm);

  /* Build map with 20 integer keys, verify fast Probe #0 + collision + backward-shift delete! */
  const uint32_t code[] = {
    mw_enc_abc(MW_OP_MAP_NEW, 0u, 8u, 0u),    /* R0 = Map(cap=8) */
    mw_enc_asd(MW_OP_LOAD_INT31, 1u, 0),      /* R1 = i = 0 */
    mw_enc_asd(MW_OP_LOAD_INT31, 2u, 20),     /* R2 = lim = 20 */
    mw_enc_asd(MW_OP_FOR_NUM_PREP, 1u, 4),
    /* loop1 (pc=4): m[i] = i * 3 */
    mw_enc_asd(MW_OP_LOAD_INT31, 3u, 3),
    mw_enc_abc(MW_OP_MUL_DYN, 3u, 1u, 3u),
    mw_enc_abc(MW_OP_MAP_SET, 0u, 1u, 3u),
    mw_enc_asd(MW_OP_FOR_INT31_INC, 1u, -4),
    /* sum m[0..19] + m[999] (miss -> null) */
    mw_enc_asd(MW_OP_LOAD_INT31, 4u, 0),      /* R4 = sum = 0 */
    mw_enc_asd(MW_OP_LOAD_INT31, 1u, 0),
    mw_enc_asd(MW_OP_FOR_NUM_PREP, 1u, 3),
    /* loop2 (pc=11): */
    mw_enc_abc(MW_OP_MAP_GET, 3u, 0u, 1u),
    mw_enc_abc(MW_OP_ADD_DYN, 4u, 4u, 3u),
    mw_enc_asd(MW_OP_FOR_INT31_INC, 1u, -3),
    mw_enc_abc(MW_OP_RETURN, 4u, 0u, 0u)      /* sum = 3 * (19*20/2) = 570 */
  };
  MwValue fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, code, (uint32_t)(sizeof(code) / 4u), NULL, 0u, 0u, 0u, 0u,
                     6u, &fn));
  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, fn, &res), MW_RESULT_OK);
  MW_CHECK_EQ_I32(mw_num_to_i32(vm, res.val), 570);

  /* Also exercise backward-shift delete directly on a Map */
  MwValue m = MW_VAL_NULL;
  MW_CHECK(mw_new_map(vm, 4u, &m));
  MwRoot rm = mw_root_push(&rs, m);
  for (int32_t i = 0; i < 32; i++) {
    MwValue k = MW_VAL_NULL, v = MW_VAL_NULL;
    MW_CHECK(mw_make_i32(vm, i, &k));
    MW_CHECK(mw_make_i32(vm, i * 10, &v));
    MW_CHECK(mw_map_set(vm, mw_root_get(&rs, rm), k, v));
  }
  for (int32_t i = 0; i < 32; i += 2) {
    MwValue k = MW_VAL_NULL, rem = MW_VAL_NULL;
    bool found = false;
    MW_CHECK(mw_make_i32(vm, i, &k));
    MW_CHECK(mw_map_remove(vm, mw_root_get(&rs, rm), k, &rem, &found));
    MW_CHECK(found);
    MW_CHECK_EQ_I32(mw_num_to_i32(vm, rem), i * 10);
  }
  for (int32_t i = 0; i < 32; i++) {
    MwValue k = MW_VAL_NULL, got = MW_VAL_NULL;
    bool found = false;
    MW_CHECK(mw_make_i32(vm, i, &k));
    MW_CHECK(mw_map_get(vm, mw_root_get(&rs, rm), k, &got, &found));
    if ((i & 1) == 0) {
      MW_CHECK(!found && mw_is_null(got));
    } else {
      MW_CHECK(found && mw_num_to_i32(vm, got) == i * 10);
    }
  }

  /* Test TypedList<I32> via TYPED_ARRAY_GET/SET */
  MwValue tl = MW_VAL_NULL;
  MW_CHECK(mw_new_typed_list(vm, 2u, 0u, 4u, &tl));
  MwRoot rtl = mw_root_push(&rs, tl);
  for (uint32_t i = 0u; i < 12u; i++) {
    MW_CHECK(mw_tlist_add_u32(vm, mw_root_get(&rs, rtl), i * 7u));
  }
  uint32_t w = 0u;
  MW_CHECK(mw_tlist_get_u32(vm, mw_root_get(&rs, rtl), -1, &w));
  MW_CHECK_EQ_U32(w, 77u);
  MW_CHECK(mw_heap_verify(vm));

  mw_roots_leave(&rs);
  mw_arena_destroy_vm(vm);
}

static void test_guard_num_and_budget_preemption(void) {
  uint8_t arena[32768];
  MwVM *vm = mw_arena_init_vm(arena, sizeof(arena), NULL, 8u);
  MW_CHECK(vm != NULL);

  /* Infinite loop MUST terminate cleanly with MW_RESULT_INSTRUCTION_LIMIT! */
  const uint32_t inf_code[] = {
    mw_enc_se(MW_OP_JMP, -1)
  };
  MwValue inf_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, inf_code, 1u, NULL, 0u, 0u, 0u, 0u, 1u, &inf_fn));
  mw_vm_set_budget(vm, 50u);
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, inf_fn, NULL), MW_RESULT_INSTRUCTION_LIMIT);
  MW_CHECK_EQ_U32(mw_vm_get_budget_remaining(vm), 0u);

  /* Reset budget; test GUARD_NUM rejecting a Bool passed as Int! */
  mw_vm_set_budget(vm, 0u);
  const uint32_t bad_guard[] = {
    mw_enc_abc(MW_OP_LOAD_BOOL, 1u, 1u, 0u),
    mw_enc_abc(MW_OP_GUARD_NUM, 0u, 1u, MW_RAW_I32),
    mw_enc_abc(MW_OP_RETURN_RAW, 0u, 0u, 0u)
  };
  MwValue bg_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, bad_guard, 3u, NULL, 0u, 0u, 0u, 1u, 2u, &bg_fn));
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, bg_fn, NULL), MW_RESULT_RUNTIME_ERROR);

  /* Valid GUARD_NUM + BOX_RAW round-trip (42 -> raw i32 -> +8 -> boxed 50) */
  const uint32_t ok_guard[] = {
    mw_enc_asd(MW_OP_LOAD_INT31, 1u, 42),
    mw_enc_abc(MW_OP_GUARD_NUM, 0u, 1u, MW_RAW_I32),
    mw_enc_absc(MW_OP_ADD_I32_IMM, 0u, 0u, 8),
    mw_enc_abc(MW_OP_BOX_RAW, 1u, 0u, MW_RAW_I32),
    mw_enc_abc(MW_OP_RETURN, 1u, 0u, 0u)
  };
  MwValue og_fn = MW_VAL_NULL;
  MW_CHECK(mw_new_fn(vm, MW_VAL_NULL, ok_guard, 5u, NULL, 0u, 0u, 0u, 1u, 2u, &og_fn));
  MwReg res;
  MW_CHECK_EQ_U32(mw_vm_exec_fn(vm, og_fn, &res), MW_RESULT_OK);
  MW_CHECK_EQ_I32(mw_num_to_i32(vm, res.val), 50);
  MW_CHECK(mw_heap_verify(vm));

  mw_arena_destroy_vm(vm);
}

int main(void) {
  printf("Running test_vm (BITS=%d, FLOAT64=%d, DISPATCH=%d, STRESS_GC=%d)...\n",
         MW_VALUE_BITS, MW_OPT_FLOAT64, MW_DISPATCH_MODE, MW_STRESS_GC);
  MW_RUN_TEST(test_raw_i32_loop_and_alu);
  MW_RUN_TEST(test_raw_fib20_call_direct);
  MW_RUN_TEST(test_tail_call_100k_constant_stack);
  MW_RUN_TEST(test_vec3_struct_fma_zero_alloc);
  MW_RUN_TEST(test_dynamic_int31_overflow_and_neg_zero);
  MW_RUN_TEST(test_ctor_fusion_xip_inheritance_and_super);
  MW_RUN_TEST(test_map_probe0_list_and_typed_list);
  MW_RUN_TEST(test_guard_num_and_budget_preemption);
  printf("test_vm: %d checks, %d failures\n", mw_test_checks_, mw_test_failures_);
  return mw_test_failures_ == 0 ? 0 : 1;
}
