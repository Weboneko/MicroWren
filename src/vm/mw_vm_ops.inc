/*
 * MicroWren 112-Opcode Register VM Handler Definitions (mw_vm_ops.inc).
 *
 * Included once by src/vm/mw_vm.c under any of the 3 dispatch backends:
 *   - MW_DISPATCH_TAILCALL (Clang preserve_none + musttail)
 *   - MW_DISPATCH_GOTO     (.rodata computed-goto table)
 *   - MW_DISPATCH_SWITCH   (strict ISO C99 dense 0..111 switch for ARM TBH/TBB)
 *
 * Live state visible in every handler:
 *   vm, pc (const uint32_t *), base (MwReg *), heap_base (uint8_t *),
 *   kpool (const MwValue *), insn (uint32_t)
 */

/* ===========================================================================
 * Group 0: Moves, Constants & Branches (0x00..0x0F)
 * =========================================================================== */

MW_OP(NOP) {
  MW_NEXT();
} MW_END_OP()

MW_OP(MOV) {
  base[MW_INSN_A(insn)] = base[MW_INSN_B(insn)];
  MW_NEXT();
} MW_END_OP()

MW_OP(LOAD_NULL) {
  uint32_t a = MW_INSN_A(insn);
  uint32_t count = MW_INSN_B(insn);
  for (uint32_t i = 0u; i <= count; i++) {
    base[a + i].val = MW_VAL_NULL;
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(LOAD_BOOL) {
  base[MW_INSN_A(insn)].val = mw_bool_val(MW_INSN_B(insn) != 0u);
  if (MW_INSN_C(insn) != 0u) {
    pc++;
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(LOAD_INT31) {
  int32_t sd = MW_INSN_SD(insn);
#if MW_VALUE_BITS == 32
  base[MW_INSN_A(insn)].val = mw_int31_val(sd);
#else
  base[MW_INSN_A(insn)].val = mw_double_val((double)sd);
#endif
  MW_NEXT();
} MW_END_OP()

MW_OP(LOAD_I32_IMM) {
  base[MW_INSN_A(insn)].i32 = MW_INSN_SD(insn);
  MW_NEXT();
} MW_END_OP()

MW_OP(LOAD_K) {
  MW_ASSERT(kpool != NULL);
  MwValue kv = kpool[MW_INSN_D(insn)];
  if (MW_UNLIKELY(mw_is_rom_obj(kv))) {
    kv = mw_resolve_kval(vm, kv, mw_callee_seg(vm, mw_cur_frame(vm)->callee));
  }
  base[MW_INSN_A(insn)].val = kv;
  MW_NEXT();
} MW_END_OP()

MW_OP(LOAD_RAW_AUX) {
  base[MW_INSN_A(insn)].u32 = *pc++;
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP) {
  int32_t off = MW_INSN_SE(insn);
  pc += off;
  if (off < 0) {
    MW_BUDGET_CHECK();
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_FALSE) {
  if (mw_is_falsy(base[MW_INSN_A(insn)].val)) {
    int32_t off = MW_INSN_SD(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_TRUE) {
  if (!mw_is_falsy(base[MW_INSN_A(insn)].val)) {
    int32_t off = MW_INSN_SD(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NULL) {
  if (mw_is_null(base[MW_INSN_A(insn)].val)) {
    int32_t off = MW_INSN_SD(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NOT_NULL) {
  if (!mw_is_null(base[MW_INSN_A(insn)].val)) {
    int32_t off = MW_INSN_SD(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_RAW_Z) {
  if (base[MW_INSN_A(insn)].u32 == 0u) {
    int32_t off = MW_INSN_SD(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_RAW_NZ) {
  if (base[MW_INSN_A(insn)].u32 != 0u) {
    int32_t off = MW_INSN_SD(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(NOT_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  if (MW_LIKELY(!mw_is_obj(vb))) {
    base[a].val = mw_bool_val(mw_is_falsy(vb));
    MW_NEXT();
  }
  MwObjType t = mw_hdr_type(mw_as_obj(vm, vb)->hdr);
  if (MW_LIKELY(t != MW_OBJ_INSTANCE && t != MW_OBJ_CLASS)) {
    base[a].val = mw_bool_val(false);
    MW_NEXT();
  }
  MW_CALL_SLOW(mw_slow_not(vm, a, MW_INSN_B(insn)));
  MW_NEXT();
} MW_END_OP()

/* ===========================================================================
 * Group 1: Raw Unboxed i32/u32/f32 ALU, Bitwise, Branch & Loops (0x10..0x30)
 * =========================================================================== */

MW_OP(ADD_I32) {
  uint32_t r = base[MW_INSN_B(insn)].u32 + base[MW_INSN_C(insn)].u32;
  base[MW_INSN_A(insn)].u32 = r;
  MW_NEXT();
} MW_END_OP()

MW_OP(SUB_I32) {
  uint32_t r = base[MW_INSN_B(insn)].u32 - base[MW_INSN_C(insn)].u32;
  base[MW_INSN_A(insn)].u32 = r;
  MW_NEXT();
} MW_END_OP()

MW_OP(MUL_I32) {
  uint32_t r = base[MW_INSN_B(insn)].u32 * base[MW_INSN_C(insn)].u32;
  base[MW_INSN_A(insn)].u32 = r;
  MW_NEXT();
} MW_END_OP()

MW_OP(DIV_I32) {
  int32_t b = base[MW_INSN_B(insn)].i32;
  int32_t c = base[MW_INSN_C(insn)].i32;
  if (MW_UNLIKELY(c == 0)) {
    MW_RETURN(mw_vm_runtime_error(vm, MW_VAL_NULL));
  }
  if (MW_UNLIKELY(b == INT32_MIN && c == -1)) {
    base[MW_INSN_A(insn)].i32 = INT32_MIN;
  } else {
    base[MW_INSN_A(insn)].i32 = b / c;
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(MOD_I32) {
  int32_t b = base[MW_INSN_B(insn)].i32;
  int32_t c = base[MW_INSN_C(insn)].i32;
  if (MW_UNLIKELY(c == 0)) {
    MW_RETURN(mw_vm_runtime_error(vm, MW_VAL_NULL));
  }
  if (MW_UNLIKELY(b == INT32_MIN && c == -1)) {
    base[MW_INSN_A(insn)].i32 = 0;
  } else {
    base[MW_INSN_A(insn)].i32 = b % c;
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(ADD_I32_IMM) {
  uint32_t r = base[MW_INSN_B(insn)].u32 + (uint32_t)MW_INSN_SC(insn);
  base[MW_INSN_A(insn)].u32 = r;
  MW_NEXT();
} MW_END_OP()

MW_OP(NEG_I32) {
  base[MW_INSN_A(insn)].u32 = 0u - base[MW_INSN_B(insn)].u32;
  MW_NEXT();
} MW_END_OP()

MW_OP(BIT_AND) {
  base[MW_INSN_A(insn)].u32 = base[MW_INSN_B(insn)].u32 & base[MW_INSN_C(insn)].u32;
  MW_NEXT();
} MW_END_OP()

MW_OP(BIT_OR) {
  base[MW_INSN_A(insn)].u32 = base[MW_INSN_B(insn)].u32 | base[MW_INSN_C(insn)].u32;
  MW_NEXT();
} MW_END_OP()

MW_OP(BIT_XOR) {
  base[MW_INSN_A(insn)].u32 = base[MW_INSN_B(insn)].u32 ^ base[MW_INSN_C(insn)].u32;
  MW_NEXT();
} MW_END_OP()

MW_OP(BIT_SHL) {
  base[MW_INSN_A(insn)].u32 = base[MW_INSN_B(insn)].u32 << (base[MW_INSN_C(insn)].u32 & 31u);
  MW_NEXT();
} MW_END_OP()

MW_OP(BIT_SHR) {
  base[MW_INSN_A(insn)].u32 = base[MW_INSN_B(insn)].u32 >> (base[MW_INSN_C(insn)].u32 & 31u);
  MW_NEXT();
} MW_END_OP()

MW_OP(BIT_SHIFT_IMM) {
  uint32_t c = MW_INSN_C(insn);
  uint32_t mode = c >> 5u;
  uint32_t sh = c & 31u;
  uint32_t v = base[MW_INSN_B(insn)].u32;
  uint32_t r = 0u;
  if (mode == 0u) {
    r = v << sh;
  } else if (mode == 1u) {
    r = v >> sh;
  } else if (mode == 2u) {
    /* Zero-UB arithmetic right shift */
    uint32_t sign = (v & 0x80000000u) != 0u ? (sh == 0u ? 0u : (~0u << (32u - sh))) : 0u;
    r = (v >> sh) | sign;
  } else {
    r = (sh == 0u) ? v : ((v >> sh) | (v << (32u - sh)));
  }
  base[MW_INSN_A(insn)].u32 = r;
  MW_NEXT();
} MW_END_OP()

MW_OP(ADD_F32) {
  base[MW_INSN_A(insn)].f32 = base[MW_INSN_B(insn)].f32 + base[MW_INSN_C(insn)].f32;
  MW_NEXT();
} MW_END_OP()

MW_OP(SUB_F32) {
  base[MW_INSN_A(insn)].f32 = base[MW_INSN_B(insn)].f32 - base[MW_INSN_C(insn)].f32;
  MW_NEXT();
} MW_END_OP()

MW_OP(MUL_F32) {
  base[MW_INSN_A(insn)].f32 = base[MW_INSN_B(insn)].f32 * base[MW_INSN_C(insn)].f32;
  MW_NEXT();
} MW_END_OP()

MW_OP(DIV_F32) {
  base[MW_INSN_A(insn)].f32 = base[MW_INSN_B(insn)].f32 / base[MW_INSN_C(insn)].f32;
  MW_NEXT();
} MW_END_OP()

MW_OP(FMA_F32) {
  uint32_t a = MW_INSN_A(insn);
  base[a].f32 = mw_fma_f32_helper(base[MW_INSN_B(insn)].f32, base[MW_INSN_C(insn)].f32, base[a].f32);
  MW_NEXT();
} MW_END_OP()

MW_OP(CONV_RAW) {
  uint32_t a = MW_INSN_A(insn);
  uint32_t b = MW_INSN_B(insn);
  switch (MW_INSN_C(insn)) {
    case MW_CONV_NEG_F32:  base[a].f32 = -base[b].f32; break;
    case MW_CONV_ABS_F32:  base[a].f32 = fabsf(base[b].f32); break;
    case MW_CONV_SQRT_F32: base[a].f32 = sqrtf(base[b].f32); break;
    case MW_CONV_I32_F32:  base[a].f32 = (float)base[b].i32; break;
    case MW_CONV_U32_F32:  base[a].f32 = (float)base[b].u32; break;
    case MW_CONV_F32_I32:  base[a].i32 = (int32_t)base[b].f32; break;
    case MW_CONV_F32_U32:  base[a].u32 = (uint32_t)base[b].f32; break;
    case MW_CONV_BIT_NOT:  base[a].u32 = ~base[b].u32; break;
    case MW_CONV_BOOL_NOT: base[a].u32 = (base[b].u32 == 0u) ? 1u : 0u; break;
    default: break;
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(CMP_RAW) {
  /* Encodes: A = dst, B = lhs, C = rhs, AUX = cmp_kind */
  uint32_t a = MW_INSN_A(insn);
  uint32_t b = MW_INSN_B(insn);
  uint32_t c = MW_INSN_C(insn);
  uint32_t kind = *pc++;
  bool res = false;
  switch (kind) {
    case MW_CMP_EQ_I32: res = (base[b].i32 == base[c].i32); break;
    case MW_CMP_NE_I32: res = (base[b].i32 != base[c].i32); break;
    case MW_CMP_LT_I32: res = (base[b].i32 < base[c].i32); break;
    case MW_CMP_LE_I32: res = (base[b].i32 <= base[c].i32); break;
    case MW_CMP_LT_U32: res = (base[b].u32 < base[c].u32); break;
    case MW_CMP_LE_U32: res = (base[b].u32 <= base[c].u32); break;
    case MW_CMP_EQ_F32: res = (base[b].f32 == base[c].f32); break;
    case MW_CMP_LT_F32: res = (base[b].f32 < base[c].f32); break;
    case MW_CMP_LE_F32: res = (base[b].f32 <= base[c].f32); break;
    default: break;
  }
  base[a].u32 = res ? 1u : 0u;
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_EQ_I32) {
  if (base[MW_INSN_A(insn)].i32 == base[MW_INSN_B(insn)].i32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NE_I32) {
  if (base[MW_INSN_A(insn)].i32 != base[MW_INSN_B(insn)].i32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_LT_I32) {
  if (base[MW_INSN_A(insn)].i32 < base[MW_INSN_B(insn)].i32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_LE_I32) {
  if (base[MW_INSN_A(insn)].i32 <= base[MW_INSN_B(insn)].i32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_LT_U32) {
  if (base[MW_INSN_A(insn)].u32 < base[MW_INSN_B(insn)].u32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_LE_U32) {
  if (base[MW_INSN_A(insn)].u32 <= base[MW_INSN_B(insn)].u32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_LT_I32_IMM) {
  if (base[MW_INSN_A(insn)].i32 < MW_INSN_SB(insn)) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_GE_I32_IMM) {
  if (base[MW_INSN_A(insn)].i32 >= MW_INSN_SB(insn)) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_LT_F32) {
  if (base[MW_INSN_A(insn)].f32 < base[MW_INSN_B(insn)].f32) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NLT_F32) {
  if (!(base[MW_INSN_A(insn)].f32 < base[MW_INSN_B(insn)].f32)) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NLE_F32) {
  if (!(base[MW_INSN_A(insn)].f32 <= base[MW_INSN_B(insn)].f32)) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(FOR_I32_INC) {
  uint32_t a = MW_INSN_A(insn);
  int32_t next_i = (int32_t)(base[a].u32 + 1u);
  base[a].i32 = next_i;
  if (MW_LIKELY(next_i < base[a + 1u].i32)) {
    pc += MW_INSN_SD(insn);
    MW_BUDGET_CHECK();
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(FOR_I32_STEP) {
  uint32_t a = MW_INSN_A(insn);
  int32_t step = base[a + 2u].i32;
  int32_t next_i = (int32_t)(base[a].u32 + (uint32_t)step);
  base[a].i32 = next_i;
  bool cont = (step >= 0) ? (next_i < base[a + 1u].i32) : (next_i > base[a + 1u].i32);
  if (MW_LIKELY(cont)) {
    pc += MW_INSN_SD(insn);
    MW_BUDGET_CHECK();
  }
  MW_NEXT();
} MW_END_OP()

/* ===========================================================================
 * Group 2: Dynamic Tagged int31-Fast-Path Ops & Loops (0x31..0x41)
 * =========================================================================== */

MW_OP(ADD_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  MwValue vc = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  MwValue out;
  if (MW_LIKELY(((vb & vc & 1u) != 0u) && mw_int31_add_checked(vb, vc, &out))) {
    base[a].val = out;
    MW_NEXT();
  }
#if !MW_STRESS_GC && !MW_OPT_OOM_INJECT && !MW_OPT_FLOAT64
  /* Inline 4-instruction bump allocator for boxed float32 + int31/float32! */
  if (MW_LIKELY((mw_is_ram_obj(vb) || mw_is_int31(vb)) &&
                (mw_is_ram_obj(vc) || mw_is_int31(vc)))) {
    bool ok = true;
    float fa = 0.0f, fb = 0.0f;
    if (mw_is_int31(vb)) {
      fa = (float)mw_as_int31(vb);
    } else {
      const MwObjNum *nb = (const MwObjNum *)(heap_base + mw_as_ram_off(vb));
      if (MW_LIKELY(mw_hdr_type(nb->hdr) == MW_OBJ_NUM)) {
        fa = mw_obj_num_get_float(nb);
      } else {
        ok = false;
      }
    }
    if (ok) {
      if (mw_is_int31(vc)) {
        fb = (float)mw_as_int31(vc);
      } else {
        const MwObjNum *nc = (const MwObjNum *)(heap_base + mw_as_ram_off(vc));
        if (MW_LIKELY(mw_hdr_type(nc->hdr) == MW_OBJ_NUM)) {
          fb = mw_obj_num_get_float(nc);
        } else {
          ok = false;
        }
      }
    }
    if (MW_LIKELY(ok)) {
      float sum = fa + fb;
      /* Check if sum needs boxing (not int31, not special) and bump-alloc inline! */
      uint32_t top = vm->heap.top;
      if (MW_LIKELY(top + (uint32_t)sizeof(MwObjNum) <= vm->heap.limit &&
                    (sum > (float)MW_INT31_MAX || sum < (float)MW_INT31_MIN))) {
        if (MW_LIKELY(!isnan(sum) && !isinf(sum))) {
          MwObjNum *no = (MwObjNum *)(heap_base + top);
          vm->heap.top = top + (uint32_t)sizeof(MwObjNum);
          no->hdr.word = mw_hdr_make(MW_OBJ_NUM, MW_NUM_FLAG_FLOAT, 0u);
          mw_obj_num_set_float(no, sum);
          base[a].val = mw_ram_val(top);
          MW_NEXT();
        }
      }
    }
  }
#endif
#else
  if (MW_LIKELY(mw_is_double(vb) && mw_is_double(vc))) {
    base[a].val = mw_double_val(mw_as_double(vb) + mw_as_double(vc));
    MW_NEXT();
  }
#endif
  MW_CALL_SLOW(mw_slow_binop(vm, a, MW_INSN_B(insn), MW_INSN_C(insn), MW_SYM_ADD));
  MW_NEXT();
} MW_END_OP()

MW_OP(SUB_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  MwValue vc = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  MwValue out;
  if (MW_LIKELY(((vb & vc & 1u) != 0u) && mw_int31_sub_checked(vb, vc, &out))) {
    base[a].val = out;
    MW_NEXT();
  }
#else
  if (MW_LIKELY(mw_is_double(vb) && mw_is_double(vc))) {
    base[a].val = mw_double_val(mw_as_double(vb) - mw_as_double(vc));
    MW_NEXT();
  }
#endif
  MW_CALL_SLOW(mw_slow_binop(vm, a, MW_INSN_B(insn), MW_INSN_C(insn), MW_SYM_SUB));
  MW_NEXT();
} MW_END_OP()

MW_OP(MUL_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  MwValue vc = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  MwValue out;
  if (MW_LIKELY(((vb & vc & 1u) != 0u) && mw_int31_mul_checked(vb, vc, &out))) {
    base[a].val = out;
    MW_NEXT();
  }
#else
  if (MW_LIKELY(mw_is_double(vb) && mw_is_double(vc))) {
    base[a].val = mw_double_val(mw_as_double(vb) * mw_as_double(vc));
    MW_NEXT();
  }
#endif
  MW_CALL_SLOW(mw_slow_binop(vm, a, MW_INSN_B(insn), MW_INSN_C(insn), MW_SYM_MUL));
  MW_NEXT();
} MW_END_OP()

MW_OP(DIV_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  MwValue vc = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 64
  if (MW_LIKELY(mw_is_double(vb) && mw_is_double(vc))) {
    base[a].val = mw_double_val(mw_as_double(vb) / mw_as_double(vc));
    MW_NEXT();
  }
#else
  MW_UNUSED(vb);
  MW_UNUSED(vc);
#endif
  MW_CALL_SLOW(mw_slow_binop(vm, a, MW_INSN_B(insn), MW_INSN_C(insn), MW_SYM_DIV));
  MW_NEXT();
} MW_END_OP()

MW_OP(MOD_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MW_CALL_SLOW(mw_slow_binop(vm, a, MW_INSN_B(insn), MW_INSN_C(insn), MW_SYM_MOD));
  MW_NEXT();
} MW_END_OP()

MW_OP(ADD_DYN_K) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  int32_t sc = MW_INSN_SC(insn);
#if MW_VALUE_BITS == 32
  MwValue out;
  if (MW_LIKELY(mw_is_int31(vb) && mw_int31_add_checked(vb, mw_int31_val(sc), &out))) {
    base[a].val = out;
    MW_NEXT();
  }
#else
  if (MW_LIKELY(mw_is_double(vb))) {
    base[a].val = mw_double_val(mw_as_double(vb) + (double)sc);
    MW_NEXT();
  }
#endif
  MW_CALL_SLOW(mw_slow_add_imm(vm, a, MW_INSN_B(insn), sc));
  MW_NEXT();
} MW_END_OP()

MW_OP(NEG_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
#if MW_VALUE_BITS == 32
  MwValue out;
  if (MW_LIKELY(mw_is_int31(vb) && mw_int31_neg_checked(vb, &out))) {
    base[a].val = out;
    MW_NEXT();
  }
  if (vb == mw_int31_val(0)) {
    base[a].val = MW_ROM_NEG_ZERO;
    MW_NEXT();
  }
#else
  if (MW_LIKELY(mw_is_double(vb))) {
    base[a].val = mw_double_val(-mw_as_double(vb));
    MW_NEXT();
  }
#endif
  MW_CALL_SLOW(mw_slow_neg(vm, a, MW_INSN_B(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(EQ_DYN) {
  uint32_t a = MW_INSN_A(insn);
  MwValue vb = base[MW_INSN_B(insn)].val;
  MwValue vc = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY((vb & vc & 1u) != 0u)) {
    base[a].val = mw_bool_val(vb == vc);
    MW_NEXT();
  }
#endif
  if (MW_UNLIKELY(mw_is_obj(vb))) {
    MwObjType t = mw_hdr_type(mw_as_obj(vm, vb)->hdr);
    if (MW_UNLIKELY(t == MW_OBJ_INSTANCE || t == MW_OBJ_CLASS)) {
      MW_CALL_SLOW(mw_slow_eq_op(vm, a, MW_INSN_B(insn), MW_INSN_C(insn)));
      MW_NEXT();
    }
  }
  base[a].val = mw_bool_val(mw_slow_eq_val(vm, vb, vc));
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_EQ_DYN) {
  MwValue va = base[MW_INSN_A(insn)].val;
  MwValue vb = base[MW_INSN_B(insn)].val;
  bool eq = false;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY((va & vb & 1u) != 0u)) {
    eq = (va == vb);
  } else
#endif
  {
    eq = mw_slow_eq_val(vm, va, vb);
  }
  if (eq) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NEQ_DYN) {
  MwValue va = base[MW_INSN_A(insn)].val;
  MwValue vb = base[MW_INSN_B(insn)].val;
  bool eq = false;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY((va & vb & 1u) != 0u)) {
    eq = (va == vb);
  } else
#endif
  {
    eq = mw_slow_eq_val(vm, va, vb);
  }
  if (!eq) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NLT_DYN) {
  MwValue va = base[MW_INSN_A(insn)].val;
  MwValue vb = base[MW_INSN_B(insn)].val;
  bool lt = false;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY((va & vb & 1u) != 0u)) {
    lt = mw_int31_lt(va, vb);
  } else
#else
  if (MW_LIKELY(mw_is_double(va) && mw_is_double(vb))) {
    lt = (mw_as_double(va) < mw_as_double(vb));
  } else
#endif
  {
    MW_CALL_SLOW(mw_slow_cmp_lt_checked(vm, va, vb, &lt));
  }
  if (!lt) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NLE_DYN) {
  MwValue va = base[MW_INSN_A(insn)].val;
  MwValue vb = base[MW_INSN_B(insn)].val;
  bool le = false;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY((va & vb & 1u) != 0u)) {
    le = mw_int31_le(va, vb);
  } else
#else
  if (MW_LIKELY(mw_is_double(va) && mw_is_double(vb))) {
    le = (mw_as_double(va) <= mw_as_double(vb));
  } else
#endif
  {
    MW_CALL_SLOW(mw_slow_cmp_le_checked(vm, va, vb, &le));
  }
  if (!le) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NLT_DYN_K) {
  MwValue va = base[MW_INSN_A(insn)].val;
  int32_t sb = MW_INSN_SB(insn);
  bool lt = false;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY(mw_is_int31(va))) {
    lt = mw_int31_lt(va, mw_int31_val(sb));
  } else
#else
  if (MW_LIKELY(mw_is_double(va))) {
    lt = (mw_as_double(va) < (double)sb);
  } else
#endif
  {
    lt = mw_slow_cmp_lt_imm(vm, va, sb);
  }
  if (!lt) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(JMP_NGT_DYN_K) {
  MwValue va = base[MW_INSN_A(insn)].val;
  int32_t sb = MW_INSN_SB(insn);
  bool gt = false;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY(mw_is_int31(va))) {
    gt = mw_int31_lt(mw_int31_val(sb), va);
  } else
#else
  if (MW_LIKELY(mw_is_double(va))) {
    gt = (mw_as_double(va) > (double)sb);
  } else
#endif
  {
    gt = mw_slow_cmp_gt_imm(vm, va, sb);
  }
  if (!gt) {
    int32_t off = MW_INSN_SC(insn);
    pc += off;
    if (off < 0) { MW_BUDGET_CHECK(); }
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(FOR_NUM_PREP) {
  /* R[A] = start, R[A+1] = end (exclusive), sD = skip offset if empty */
  uint32_t a = MW_INSN_A(insn);
#if MW_VALUE_BITS == 32
  MwValue va = base[a].val;
  MwValue vb = base[a + 1u].val;
  if (MW_LIKELY((va & vb & 1u) != 0u)) {
    if (!mw_int31_lt(va, vb)) {
      pc += MW_INSN_SD(insn);
    }
    MW_NEXT();
  }
#else
  MwValue va = base[a].val;
  MwValue vb = base[a + 1u].val;
  if (MW_LIKELY(mw_is_double(va) && mw_is_double(vb))) {
    if (!(mw_as_double(va) < mw_as_double(vb))) {
      pc += MW_INSN_SD(insn);
    }
    MW_NEXT();
  }
#endif
  if (!mw_slow_cmp_lt(vm, base[a].val, base[a + 1u].val)) {
    pc += MW_INSN_SD(insn);
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(FOR_INT31_INC) {
  uint32_t a = MW_INSN_A(insn);
#if MW_VALUE_BITS == 32
  MwValue cur = base[a].val;
  MwValue lim = base[a + 1u].val;
  MwValue next_v;
  if (MW_LIKELY(((cur & lim & 1u) != 0u) && mw_int31_add_checked(cur, mw_int31_val(1), &next_v))) {
    base[a].val = next_v;
    if (MW_LIKELY(mw_int31_lt(next_v, lim))) {
      pc += MW_INSN_SD(insn);
      MW_BUDGET_CHECK();
    }
    MW_NEXT();
  }
#else
  MwValue cur = base[a].val;
  MwValue lim = base[a + 1u].val;
  if (MW_LIKELY(mw_is_double(cur) && mw_is_double(lim))) {
    double nv = mw_as_double(cur) + 1.0;
    base[a].val = mw_double_val(nv);
    if (MW_LIKELY(nv < mw_as_double(lim))) {
      pc += MW_INSN_SD(insn);
      MW_BUDGET_CHECK();
    }
    MW_NEXT();
  }
#endif
  MW_CALL_SLOW(mw_slow_add_imm(vm, a, a, 1));
  if (mw_slow_cmp_lt(vm, base[a].val, base[a + 1u].val)) {
    pc += MW_INSN_SD(insn);
    MW_BUDGET_CHECK();
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(FOR_RANGE_ITER) {
  /* R[A] = seq (List/Range), R[A+1] = iter index, R[A+2] = out element, sD = exit offset */
  uint32_t a = MW_INSN_A(insn);
  MwValue seq = base[a].val;
  if (MW_LIKELY(mw_is_obj(seq) && mw_hdr_type(mw_as_obj(vm, seq)->hdr) == MW_OBJ_LIST)) {
    const MwObjList *list = (const MwObjList *)mw_as_obj(vm, seq);
    uint32_t idx = mw_is_null(base[a + 1u].val) ? 0u : (uint32_t)(mw_num_to_i32(vm, base[a + 1u].val) + 1);
    if (idx < list->count) {
#if MW_VALUE_BITS == 32
      base[a + 1u].val = mw_int31_val((int32_t)idx);
#else
      base[a + 1u].val = mw_double_val((double)idx);
#endif
      if (mw_hdr_flags(list->hdr) == MW_LIST_FLAG_UNTYPED) {
        const MwObjArray *arr = (const MwObjArray *)mw_as_obj(vm, list->data);
        base[a + 2u].val = ((const MwValue *)(arr + 1))[idx];
      } else {
        uint32_t w = 0u;
        (void)mw_tlist_get_u32(vm, seq, (int32_t)idx, &w);
        base[a + 2u].u32 = w;
      }
      MW_NEXT();
    }
    pc += MW_INSN_SD(insn);
    MW_NEXT();
  }
  pc += MW_INSN_SD(insn);
  MW_NEXT();
} MW_END_OP()

/* ===========================================================================
 * Group 3: Calls, Constructor Fusion, Fastcalls & Returns (0x42..0x52)
 * =========================================================================== */

MW_OP(CALL_0) {
  MW_BUDGET_CHECK();
  if (MW_LIKELY(!vm->has_sym_remap)) {
    uint32_t cb = MW_INSN_A(insn);
    uint16_t sym = (uint16_t)MW_INSN_D(insn);
    MwValue recv = base[cb].val;
    if (MW_LIKELY(mw_is_ram_obj(recv))) {
      const MwObj *ro = (const MwObj *)(heap_base + mw_as_ram_off(recv));
      uint32_t rt = mw_hdr_type(ro->hdr);
      uint16_t cid = 0u;
      if (rt == MW_OBJ_INSTANCE) {
        cid = mw_inst_class_id((const MwObjInstance *)ro);
      } else if (rt == MW_OBJ_CLASS) {
        MwValue meta = ((const MwObjClass *)ro)->metaclass;
        cid = mw_is_ram_obj(meta)
                  ? mw_class_id((const MwObjClass *)(heap_base + mw_as_ram_off(meta)))
                  : mw_class_id((const MwObjClass *)ro);
      }
      if (MW_LIKELY(cid != 0u)) {
        uint32_t key = ((uint32_t)cid << 16u) | (uint32_t)sym;
        MwMlcEntry *me = &vm->mlc[(((uint32_t)cid << 3u) ^ (uint32_t)cid ^ (uint32_t)sym) & MW_MLC_MASK];
        uint32_t tgt = me->target;
        if (MW_LIKELY(me->key == key && (tgt & 3u) == 0u)) {
          MwValue callee = mw_ram_val(tgt);
          const MwObjClosure *cl = (const MwObjClosure *)(heap_base + tgt);
          if (MW_LIKELY(mw_hdr_type(cl->hdr) == MW_OBJ_CLOSURE && mw_hdr_flags(cl->hdr) == 0u)) {
            MwValue fnv = cl->fn;
            uint8_t nseg = mw_is_rom_obj(fnv) ? mw_rom_seg(fnv) : 0u;
            const MwObjFn *fn = (const MwObjFn *)(mw_is_rom_obj(fnv)
                                    ? (vm->rom_images[nseg].base + mw_rom_off(fnv))
                                    : (heap_base + mw_as_ram_off(fnv)));
            MwExecState *ex = mw_vm_exec(vm);
            MwObjArray *farr = (MwObjArray *)(heap_base + mw_as_ram_off(ex->frames));
            const MwObjRawBytes *rrb = (const MwObjRawBytes *)(heap_base + mw_as_ram_off(ex->regs));
            uint32_t regs_cap = mw_hdr_aux24(rrb->hdr) >> (MW_VALUE_BITS == 32 ? 2u : 3u);
            MwCallFrame *cur = &mw_arr_frames(farr)[ex->frame_count - 1u];
            uint32_t new_rb = (uint32_t)cur->reg_base + cb;
            if (MW_LIKELY(fn->num_raw_regs == 0u &&
                          (uint32_t)ex->frame_count < mw_arr_cap(farr) &&
                          new_rb + fn->max_regs <= regs_cap)) {
              /* Compute cur->pc_off without external calls */
              MwValue ccal = cur->callee;
              const uint32_t *cur_code = NULL;
              if (mw_is_ram_obj(ccal)) {
                const MwObj *co = (const MwObj *)(heap_base + mw_as_ram_off(ccal));
                MwValue cfnv = (mw_hdr_type(co->hdr) == MW_OBJ_CLOSURE)
                                   ? ((const MwObjClosure *)co)->fn
                                   : ccal;
                if (mw_is_ram_obj(cfnv)) {
                  const MwObjFn *cfn = (const MwObjFn *)(heap_base + mw_as_ram_off(cfnv));
                  cur_code = (const uint32_t *)((const MwObjRawBytes *)(heap_base + mw_as_ram_off(cfn->code)) + 1);
                } else {
                  uint8_t cs = mw_rom_seg(cfnv);
                  const MwObjFn *cfn = (const MwObjFn *)(vm->rom_images[cs].base + mw_rom_off(cfnv));
                  cur_code = (const uint32_t *)((const MwObjRawBytes *)(vm->rom_images[cs].base + mw_rom_off(cfn->code)) + 1);
                }
              } else {
                uint8_t cs = mw_rom_seg(ccal);
                const MwObjFn *cfn = (const MwObjFn *)(vm->rom_images[cs].base + mw_rom_off(ccal));
                cur_code = (const uint32_t *)((const MwObjRawBytes *)(vm->rom_images[cs].base + mw_rom_off(cfn->code)) + 1);
              }
              cur->pc_off = (uint16_t)(pc - cur_code);
              MwCallFrame *nf = &mw_arr_frames(farr)[ex->frame_count++];
              nf->callee = callee;
              nf->pc_off = 0u;
              nf->reg_base = (uint16_t)new_rb;
              nf->owner_class_id = mw_closure_owner_class_id(cl);
              nf->ret_reg = (uint8_t)cb;
              nf->field_base = 0u;
              if (MW_UNLIKELY(mw_is_ram_obj(fn->module) && fn->module != vm->active_module)) {
                vm->active_module = fn->module;
              } else if (MW_UNLIKELY(nseg != 0u)) {
                MwValue rm = mw_rom_mod_at(vm, nseg);
                if (mw_is_ram_obj(rm)) { vm->active_module = rm; }
              }
              if (nseg == 0u) {
                pc = (const uint32_t *)((const MwObjRawBytes *)(heap_base + mw_as_ram_off(fn->code)) + 1);
                kpool = mw_is_ram_obj(fn->constants)
                            ? (const MwValue *)((const MwObjArray *)(heap_base + mw_as_ram_off(fn->constants)) + 1)
                            : NULL;
              } else {
                const uint8_t *rbase = vm->rom_images[nseg].base;
                pc = (const uint32_t *)((const MwObjRawBytes *)(rbase + mw_rom_off(fn->code)) + 1);
                kpool = mw_is_rom_obj(fn->constants)
                            ? (const MwValue *)((const MwObjArray *)(rbase + mw_rom_off(fn->constants)) + 1)
                            : NULL;
              }
              base = base + cb;
              for (uint32_t i = 1u; i < fn->max_regs; i++) {
                base[i].val = MW_VAL_NULL;
              }
              MW_NEXT();
            }
          }
        }
      }
    }
  }
  MW_CALL_FRAME_CHANGE(mw_slow_call_method(vm, MW_INSN_A(insn), 0u, (uint16_t)MW_INSN_D(insn), false, false));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_1) {
  MW_BUDGET_CHECK();
  if (MW_LIKELY(!vm->has_sym_remap)) {
    uint32_t cb = MW_INSN_A(insn);
    uint16_t sym = (uint16_t)MW_INSN_D(insn);
    MwValue recv = base[cb].val;
    if (MW_LIKELY(mw_is_ram_obj(recv))) {
      const MwObj *ro = (const MwObj *)(heap_base + mw_as_ram_off(recv));
      uint32_t rt = mw_hdr_type(ro->hdr);
      uint16_t cid = 0u;
      if (rt == MW_OBJ_INSTANCE) {
        cid = mw_inst_class_id((const MwObjInstance *)ro);
      } else if (rt == MW_OBJ_CLASS) {
        MwValue meta = ((const MwObjClass *)ro)->metaclass;
        cid = mw_is_ram_obj(meta)
                  ? mw_class_id((const MwObjClass *)(heap_base + mw_as_ram_off(meta)))
                  : mw_class_id((const MwObjClass *)ro);
      }
      if (MW_LIKELY(cid != 0u)) {
        uint32_t key = ((uint32_t)cid << 16u) | (uint32_t)sym;
        MwMlcEntry *me = &vm->mlc[(((uint32_t)cid << 3u) ^ (uint32_t)cid ^ (uint32_t)sym) & MW_MLC_MASK];
        uint32_t tgt = me->target;
        if (MW_LIKELY(me->key == key && (tgt & 3u) == 0u)) {
          MwValue callee = mw_ram_val(tgt);
          const MwObjClosure *cl = (const MwObjClosure *)(heap_base + tgt);
          if (MW_LIKELY(mw_hdr_type(cl->hdr) == MW_OBJ_CLOSURE && mw_hdr_flags(cl->hdr) == 0u)) {
            MwValue fnv = cl->fn;
            uint8_t nseg = mw_is_rom_obj(fnv) ? mw_rom_seg(fnv) : 0u;
            const MwObjFn *fn = (const MwObjFn *)(mw_is_rom_obj(fnv)
                                    ? (vm->rom_images[nseg].base + mw_rom_off(fnv))
                                    : (heap_base + mw_as_ram_off(fnv)));
            MwExecState *ex = mw_vm_exec(vm);
            MwObjArray *farr = (MwObjArray *)(heap_base + mw_as_ram_off(ex->frames));
            const MwObjRawBytes *rrb = (const MwObjRawBytes *)(heap_base + mw_as_ram_off(ex->regs));
            uint32_t regs_cap = mw_hdr_aux24(rrb->hdr) >> (MW_VALUE_BITS == 32 ? 2u : 3u);
            MwCallFrame *cur = &mw_arr_frames(farr)[ex->frame_count - 1u];
            uint32_t new_rb = (uint32_t)cur->reg_base + cb;
            if (MW_LIKELY(fn->num_raw_regs == 0u &&
                          (uint32_t)ex->frame_count < mw_arr_cap(farr) &&
                          new_rb + fn->max_regs <= regs_cap)) {
              /* Ultra-fast self-recursion check: if cur->callee == callee, cur_code == new_code! */
              const uint32_t *new_code;
              const MwValue *new_kpool;
              if (nseg == 0u) {
                new_code = (const uint32_t *)((const MwObjRawBytes *)(heap_base + mw_as_ram_off(fn->code)) + 1);
                new_kpool = mw_is_ram_obj(fn->constants)
                                ? (const MwValue *)((const MwObjArray *)(heap_base + mw_as_ram_off(fn->constants)) + 1)
                                : NULL;
              } else {
                const uint8_t *rbase = vm->rom_images[nseg].base;
                new_code = (const uint32_t *)((const MwObjRawBytes *)(rbase + mw_rom_off(fn->code)) + 1);
                new_kpool = mw_is_rom_obj(fn->constants)
                                ? (const MwValue *)((const MwObjArray *)(rbase + mw_rom_off(fn->constants)) + 1)
                                : NULL;
              }
              const uint32_t *cur_code = new_code;
              if (MW_UNLIKELY(cur->callee != callee)) {
                MwValue ccal = cur->callee;
                if (mw_is_ram_obj(ccal)) {
                  const MwObj *co = (const MwObj *)(heap_base + mw_as_ram_off(ccal));
                  MwValue cfnv = (mw_hdr_type(co->hdr) == MW_OBJ_CLOSURE)
                                     ? ((const MwObjClosure *)co)->fn
                                     : ccal;
                  if (mw_is_ram_obj(cfnv)) {
                    const MwObjFn *cfn = (const MwObjFn *)(heap_base + mw_as_ram_off(cfnv));
                    cur_code = (const uint32_t *)((const MwObjRawBytes *)(heap_base + mw_as_ram_off(cfn->code)) + 1);
                  } else {
                    uint8_t cs = mw_rom_seg(cfnv);
                    const MwObjFn *cfn = (const MwObjFn *)(vm->rom_images[cs].base + mw_rom_off(cfnv));
                    cur_code = (const uint32_t *)((const MwObjRawBytes *)(vm->rom_images[cs].base + mw_rom_off(cfn->code)) + 1);
                  }
                } else {
                  uint8_t cs = mw_rom_seg(ccal);
                  const MwObjFn *cfn = (const MwObjFn *)(vm->rom_images[cs].base + mw_rom_off(ccal));
                  cur_code = (const uint32_t *)((const MwObjRawBytes *)(vm->rom_images[cs].base + mw_rom_off(cfn->code)) + 1);
                }
              }
              cur->pc_off = (uint16_t)(pc - cur_code);
              MwCallFrame *nf = &mw_arr_frames(farr)[ex->frame_count++];
              nf->callee = callee;
              nf->pc_off = 0u;
              nf->reg_base = (uint16_t)new_rb;
              nf->owner_class_id = mw_closure_owner_class_id(cl);
              nf->ret_reg = (uint8_t)cb;
              nf->field_base = 0u;
              if (MW_UNLIKELY(mw_is_ram_obj(fn->module) && fn->module != vm->active_module)) {
                vm->active_module = fn->module;
              } else if (MW_UNLIKELY(nseg != 0u)) {
                MwValue rm = mw_rom_mod_at(vm, nseg);
                if (mw_is_ram_obj(rm)) { vm->active_module = rm; }
              }
              pc = new_code;
              kpool = new_kpool;
              base = base + cb;
              for (uint32_t i = 2u; i < fn->max_regs; i++) {
                base[i].val = MW_VAL_NULL;
              }
              MW_NEXT();
            }
          }
        }
      }
    }
  }
  MW_CALL_FRAME_CHANGE(mw_slow_call_method(vm, MW_INSN_A(insn), 1u, (uint16_t)MW_INSN_D(insn), false, false));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_N) {
  MW_BUDGET_CHECK();
  uint32_t aux = *pc++;
  MW_CALL_FRAME_CHANGE(mw_slow_call_method(vm, MW_INSN_A(insn), (uint8_t)(aux & 0xFFu),
                                           (uint16_t)MW_INSN_D(insn), false, false));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_SUPER) {
  MW_BUDGET_CHECK();
  MW_CALL_FRAME_CHANGE(mw_slow_call_super(vm, MW_INSN_A(insn), (uint16_t)MW_INSN_D(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_CTOR) {
  MW_BUDGET_CHECK();
  MW_CALL_FRAME_CHANGE(mw_slow_call_method(vm, MW_INSN_A(insn), 0u, (uint16_t)MW_INSN_D(insn), true, false));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_DIRECT) {
  /* A = call_base (args in R[A..]), B = ret_reg, C = K[C] (MwObjFn/Closure) */
  MW_BUDGET_CHECK();
  MW_CALL_FRAME_CHANGE(mw_slow_call_direct(vm, MW_INSN_A(insn), MW_INSN_B(insn),
                                           kpool[MW_INSN_C(insn)], false));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_DIRECT_MIXED) {
  /* A = call_base, B = ret_reg, C = K[C]; AUX = (p_raw8 << 24 | raw_src8 << 16 | p_ref8 << 8 | ref_src8) */
  MW_BUDGET_CHECK();
  uint32_t aux = *pc++;
  MW_CALL_FRAME_CHANGE(mw_slow_call_direct_mixed(vm, MW_INSN_A(insn), MW_INSN_B(insn),
                                                 kpool[MW_INSN_C(insn)], aux));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_CTOR_TYPED) {
  /* A = call_base (args start at A+1 or raw), B = ret_reg, C = K[C] init fn; AUX = class_id */
  MW_BUDGET_CHECK();
  uint32_t cid = *pc++;
  MW_CALL_FRAME_CHANGE(mw_slow_call_ctor_typed(vm, MW_INSN_A(insn), MW_INSN_B(insn),
                                               kpool[MW_INSN_C(insn)], (uint16_t)cid));
  MW_NEXT();
} MW_END_OP()

MW_OP(CALL_CLOSURE) {
  MW_BUDGET_CHECK();
  uint32_t a = MW_INSN_A(insn);
  MW_CALL_FRAME_CHANGE(mw_slow_call_direct(vm, a, MW_INSN_C(insn), base[a].val, false));
  MW_NEXT();
} MW_END_OP()

MW_OP(TAIL_CALL) {
  MW_BUDGET_CHECK();
  MW_CALL_FRAME_CHANGE(mw_slow_call_method(vm, MW_INSN_A(insn), 0u, (uint16_t)MW_INSN_D(insn), false, true));
  MW_NEXT();
} MW_END_OP()

MW_OP(TAIL_CALL_DIRECT) {
  /* Reuses current MwCallFrame in place: O(1) stack space! */
  MW_BUDGET_CHECK();
  MW_CALL_FRAME_CHANGE(mw_slow_call_direct(vm, MW_INSN_A(insn), MW_INSN_B(insn),
                                           kpool[MW_INSN_C(insn)], true));
  MW_NEXT();
} MW_END_OP()

MW_OP(FASTCALL) {
  MW_CALL_SLOW(mw_slow_fastcall(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(RETURN) {
  MwValue ret_val = base[MW_INSN_A(insn)].val;
  MwExecState *ex = mw_vm_exec(vm);
  if (MW_LIKELY(mw_is_null(ex->open_upvalues) && ex->frame_count > 1u)) {
    MwObjArray *farr = (MwObjArray *)(heap_base + mw_as_ram_off(ex->frames));
    MwCallFrame *cf = &mw_arr_frames(farr)[--ex->frame_count];
    MwCallFrame *caller = &mw_arr_frames(farr)[ex->frame_count - 1u];
    MwReg *regs = (MwReg *)mw_raw_data((MwObjRawBytes *)(heap_base + mw_as_ram_off(ex->regs)));
    {
      const MwObjFn *ret_fn = mw_callee_fn(vm, cf->callee);
      if (MW_UNLIKELY(ret_fn->num_raw_regs > 0u)) {
        for (uint32_t zi = 0u; zi < ret_fn->num_raw_regs; zi++) {
          regs[cf->reg_base + zi].val = MW_VAL_NULL;
        }
      }
    }
    if (MW_LIKELY(cf->ret_reg != 0xFFu)) {
      regs[caller->reg_base + cf->ret_reg].val = ret_val;
    }
    base = regs + caller->reg_base;
    /* Ultra-fast self-recursion return: caller->callee == cf->callee -> kpool unchanged! */
    MwValue ccal = caller->callee;
    if (mw_is_ram_obj(ccal)) {
      const MwObj *co = (const MwObj *)(heap_base + mw_as_ram_off(ccal));
      MwValue cfnv = (mw_hdr_type(co->hdr) == MW_OBJ_CLOSURE)
                         ? ((const MwObjClosure *)co)->fn
                         : ccal;
      if (mw_is_ram_obj(cfnv)) {
        const MwObjFn *cfn = (const MwObjFn *)(heap_base + mw_as_ram_off(cfnv));
        if (MW_UNLIKELY(mw_is_ram_obj(cfn->module) && cfn->module != vm->active_module)) {
          vm->active_module = cfn->module;
        }
        pc = (const uint32_t *)((const MwObjRawBytes *)(heap_base + mw_as_ram_off(cfn->code)) + 1) + caller->pc_off;
        kpool = mw_is_ram_obj(cfn->constants)
                    ? (const MwValue *)((const MwObjArray *)(heap_base + mw_as_ram_off(cfn->constants)) + 1)
                    : NULL;
      } else {
        uint8_t cs = mw_rom_seg(cfnv);
        if (MW_UNLIKELY(cs != 0u)) {
          MwValue rm = mw_rom_mod_at(vm, cs);
          if (mw_is_ram_obj(rm)) { vm->active_module = rm; }
        }
        const uint8_t *rbase = vm->rom_images[cs].base;
        const MwObjFn *cfn = (const MwObjFn *)(rbase + mw_rom_off(cfnv));
        pc = (const uint32_t *)((const MwObjRawBytes *)(rbase + mw_rom_off(cfn->code)) + 1) + caller->pc_off;
        kpool = mw_is_rom_obj(cfn->constants)
                    ? (const MwValue *)((const MwObjArray *)(rbase + mw_rom_off(cfn->constants)) + 1)
                    : NULL;
      }
    } else {
      uint8_t cs = mw_rom_seg(ccal);
      if (MW_UNLIKELY(cs != 0u)) {
        MwValue rm = mw_rom_mod_at(vm, cs);
        if (mw_is_ram_obj(rm)) { vm->active_module = rm; }
      }
      const uint8_t *rbase = vm->rom_images[cs].base;
      const MwObjFn *cfn = (const MwObjFn *)(rbase + mw_rom_off(ccal));
      pc = (const uint32_t *)((const MwObjRawBytes *)(rbase + mw_rom_off(cfn->code)) + 1) + caller->pc_off;
      kpool = mw_is_rom_obj(cfn->constants)
                  ? (const MwValue *)((const MwObjArray *)(rbase + mw_rom_off(cfn->constants)) + 1)
                  : NULL;
    }
    MW_NEXT();
  }
  MwResult res = mw_slow_return(vm, ret_val, false, 0u, 0u);
  if (res != MW_RESULT_OK) {
    MW_RETURN(res);
  }
  if (mw_vm_exec(vm)->frame_count == 0u) {
    MW_RETURN(MW_RESULT_OK);
  }
  MW_RELOAD_FRAME();
  MW_NEXT();
} MW_END_OP()

MW_OP(RETURN_RAW) {
  MwReg ret_reg = base[MW_INSN_A(insn)];
  MwResult res = mw_slow_return_raw(vm, ret_reg);
  if (res != MW_RESULT_OK) {
    MW_RETURN(res);
  }
  if (mw_vm_exec(vm)->frame_count == 0u) {
    MW_RETURN(MW_RESULT_OK);
  }
  MW_RELOAD_FRAME();
  MW_NEXT();
} MW_END_OP()

MW_OP(RETURN_STRUCT) {
  MwResult res = mw_slow_return(vm, MW_VAL_NULL, true, (uint8_t)MW_INSN_A(insn), (uint8_t)MW_INSN_B(insn));
  if (res != MW_RESULT_OK) {
    MW_RETURN(res);
  }
  if (mw_vm_exec(vm)->frame_count == 0u) {
    MW_RETURN(MW_RESULT_OK);
  }
  MW_RELOAD_FRAME();
  MW_NEXT();
} MW_END_OP()

MW_OP(RETURN_NULL) {
  MwResult res = mw_slow_return(vm, MW_VAL_NULL, false, 0u, 0u);
  if (res != MW_RESULT_OK) {
    MW_RETURN(res);
  }
  if (mw_vm_exec(vm)->frame_count == 0u) {
    MW_RETURN(MW_RESULT_OK);
  }
  MW_RELOAD_FRAME();
  MW_NEXT();
} MW_END_OP()

MW_OP(RETURN_THIS) {
  MwValue this_val = mw_slow_get_this(vm, base);
  MwResult res = mw_slow_return(vm, this_val, false, 0u, 0u);
  if (res != MW_RESULT_OK) {
    MW_RETURN(res);
  }
  if (mw_vm_exec(vm)->frame_count == 0u) {
    MW_RETURN(MW_RESULT_OK);
  }
  MW_RELOAD_FRAME();
  MW_NEXT();
} MW_END_OP()

/* ===========================================================================
 * Group 4: Fields, Upvalues, Collections, Structs, Guards & Meta (0x53..0x6F)
 * =========================================================================== */

MW_OP(GET_FIELD_THIS) {
  MwCallFrame *cf = mw_cur_frame(vm);
  MwObjInstance *inst = (MwObjInstance *)mw_as_ram_ptr(vm, base[MW_INSN_C(insn)].val);
  base[MW_INSN_A(insn)] = mw_inst_fields(inst)[cf->field_base + MW_INSN_B(insn)];
  MW_NEXT();
} MW_END_OP()

MW_OP(SET_FIELD_THIS) {
  MwCallFrame *cf = mw_cur_frame(vm);
  MwObjInstance *inst = (MwObjInstance *)mw_as_ram_ptr(vm, base[MW_INSN_C(insn)].val);
  mw_inst_fields(inst)[cf->field_base + MW_INSN_B(insn)] = base[MW_INSN_A(insn)];
  MW_NEXT();
} MW_END_OP()

MW_OP(GET_FIELD_OBJ) {
  MwObjInstance *inst = (MwObjInstance *)mw_as_ram_ptr(vm, base[MW_INSN_B(insn)].val);
  base[MW_INSN_A(insn)] = mw_inst_fields(inst)[MW_INSN_C(insn)];
  MW_NEXT();
} MW_END_OP()

MW_OP(SET_FIELD_OBJ) {
  MwObjInstance *inst = (MwObjInstance *)mw_as_ram_ptr(vm, base[MW_INSN_A(insn)].val);
  mw_inst_fields(inst)[MW_INSN_C(insn)] = base[MW_INSN_B(insn)];
  MW_NEXT();
} MW_END_OP()

MW_OP(GET_UPVAL) {
  mw_slow_get_upval(vm, base, MW_INSN_A(insn), MW_INSN_B(insn));
  MW_NEXT();
} MW_END_OP()

MW_OP(SET_UPVAL) {
  mw_slow_set_upval(vm, base, MW_INSN_A(insn), MW_INSN_B(insn));
  MW_NEXT();
} MW_END_OP()

MW_OP(CLOSE_UPVALS) {
  mw_slow_close_upvalues(vm, mw_cur_frame(vm)->reg_base + MW_INSN_A(insn));
  MW_NEXT();
} MW_END_OP()

MW_OP(GET_MODULE) {
  if (MW_LIKELY(mw_is_ram_obj(vm->active_module))) {
    const MwObjModule *mod = (const MwObjModule *)(heap_base + mw_as_ram_off(vm->active_module));
    uint32_t idx = MW_INSN_D(insn);
    if (MW_LIKELY(idx < mod->var_count && mw_is_ram_obj(mod->variables))) {
      const MwObjArray *arr = (const MwObjArray *)(heap_base + mw_as_ram_off(mod->variables));
      base[MW_INSN_A(insn)].val = ((const MwValue *)(arr + 1))[idx];
      MW_NEXT();
    }
  }
  MW_CALL_SLOW(mw_slow_get_module_var(vm, MW_INSN_A(insn), (uint16_t)MW_INSN_D(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(SET_MODULE) {
  if (MW_LIKELY(mw_is_ram_obj(vm->active_module))) {
    MwObjModule *mod = (MwObjModule *)(heap_base + mw_as_ram_off(vm->active_module));
    uint32_t idx = MW_INSN_D(insn);
    if (MW_LIKELY(idx < mod->var_count && mw_is_ram_obj(mod->variables))) {
      MwObjArray *arr = (MwObjArray *)(heap_base + mw_as_ram_off(mod->variables));
      mw_arr_vals(arr)[idx] = base[MW_INSN_A(insn)].val;
      MW_NEXT();
    }
  }
  MW_CALL_SLOW(mw_slow_set_module_var(vm, MW_INSN_A(insn), (uint16_t)MW_INSN_D(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(LIST_NEW) {
  MW_CALL_SLOW(mw_slow_list_new(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(LIST_GET) {
  uint32_t a = MW_INSN_A(insn);
  MwValue lval = base[MW_INSN_B(insn)].val;
  MwValue ival = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY(mw_is_ram_obj(lval) && mw_is_int31(ival))) {
    const MwObj *o = (const MwObj *)(heap_base + mw_as_ram_off(lval));
    if (MW_LIKELY(mw_hdr_type(o->hdr) == MW_OBJ_LIST &&
                  mw_hdr_flags(o->hdr) == MW_LIST_FLAG_UNTYPED)) {
      const MwObjList *list = (const MwObjList *)o;
      uint32_t idx = (uint32_t)mw_as_int31(ival);
      if (MW_LIKELY(idx < list->count)) {
        const MwObjArray *arr = (const MwObjArray *)(heap_base + mw_as_ram_off(list->data));
        base[a].val = ((const MwValue *)(arr + 1))[idx];
        MW_NEXT();
      }
    }
  }
#else
  MW_UNUSED(lval);
  MW_UNUSED(ival);
#endif
  MW_CALL_SLOW(mw_slow_list_get(vm, a, MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(LIST_SET) {
  uint32_t a = MW_INSN_A(insn);
  MwValue lval = base[a].val;
  MwValue ival = base[MW_INSN_B(insn)].val;
  MwValue vval = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY(mw_is_ram_obj(lval) && mw_is_int31(ival))) {
    MwObj *o = (MwObj *)(heap_base + mw_as_ram_off(lval));
    if (MW_LIKELY(mw_hdr_type(o->hdr) == MW_OBJ_LIST &&
                  mw_hdr_flags(o->hdr) == MW_LIST_FLAG_UNTYPED)) {
      MwObjList *list = (MwObjList *)o;
      uint32_t idx = (uint32_t)mw_as_int31(ival);
      if (MW_LIKELY(idx < list->count)) {
        MwObjArray *arr = (MwObjArray *)(heap_base + mw_as_ram_off(list->data));
        mw_arr_vals(arr)[idx] = vval;
        MW_NEXT();
      }
    }
  }
#else
  MW_UNUSED(lval);
  MW_UNUSED(ival);
  MW_UNUSED(vval);
#endif
  MW_CALL_SLOW(mw_slow_list_set(vm, a, MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(LIST_ADD) {
  uint32_t a = MW_INSN_A(insn);
  MwValue lval = base[a].val;
  MwValue item = base[MW_INSN_B(insn)].val;
  if (MW_LIKELY(mw_is_ram_obj(lval))) {
    MwObjList *list = (MwObjList *)(heap_base + mw_as_ram_off(lval));
    if (MW_LIKELY(mw_hdr_type(list->hdr) == MW_OBJ_LIST &&
                  mw_hdr_flags(list->hdr) == MW_LIST_FLAG_UNTYPED &&
                  list->count < list->capacity)) {
      MwObjArray *arr = (MwObjArray *)(heap_base + mw_as_ram_off(list->data));
      mw_arr_vals(arr)[list->count++] = item;
      MW_NEXT();
    }
  }
  MW_CALL_SLOW(mw_slow_list_add(vm, a, MW_INSN_B(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(TYPED_ARRAY_GET) {
  /* A = dst raw reg, B = TypedList/ByteBuf reg, C = raw i32 idx reg */
  uint32_t a = MW_INSN_A(insn);
  MwValue lv = base[MW_INSN_B(insn)].val;
  int32_t idx = base[MW_INSN_C(insn)].i32;
  uint32_t out_w = 0u;
  if (MW_UNLIKELY(!mw_tlist_get_u32(vm, lv, idx, &out_w))) {
    MW_RETURN(mw_vm_runtime_error(vm, MW_VAL_NULL));
  }
  base[a].u32 = out_w;
  MW_NEXT();
} MW_END_OP()

MW_OP(TYPED_ARRAY_SET) {
  /* A = TypedList reg, B = raw i32 idx reg, C = src raw reg */
  MwValue lv = base[MW_INSN_A(insn)].val;
  int32_t idx = base[MW_INSN_B(insn)].i32;
  uint32_t val_w = base[MW_INSN_C(insn)].u32;
  if (MW_UNLIKELY(!mw_tlist_set_u32(vm, lv, idx, val_w))) {
    MW_RETURN(mw_vm_runtime_error(vm, MW_VAL_NULL));
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(MAP_NEW) {
  MW_CALL_SLOW(mw_slow_map_new(vm, MW_INSN_A(insn), MW_INSN_B(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(MAP_GET) {
  /* Inline Map Probe #0 fast path (0 tombstones => definitive miss on UNDEFINED!) */
  uint32_t a = MW_INSN_A(insn);
  MwValue mv = base[MW_INSN_B(insn)].val;
  MwValue kv = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY(mw_is_ram_obj(mv) && mw_is_int31(kv))) {
    const MwObjMap *map = (const MwObjMap *)(heap_base + mw_as_ram_off(mv));
    if (MW_LIKELY(mw_hdr_type(map->hdr) == MW_OBJ_MAP)) {
      if (MW_LIKELY(mw_is_ram_obj(map->entries))) {
        uint32_t mask = mw_hdr_aux24(map->hdr);
        uint32_t h = mw_fmix32((uint32_t)mw_as_int31(kv));
        const MwObjArray *arr = (const MwObjArray *)(heap_base + mw_as_ram_off(map->entries));
        const MwMapEntry *e = &((const MwMapEntry *)(arr + 1))[h & mask];
        if (MW_LIKELY(e->key == kv)) {
          base[a].val = e->value;
          MW_NEXT();
        }
        if (e->key == MW_VAL_UNDEFINED) {
          base[a].val = MW_VAL_NULL;
          MW_NEXT();
        }
      } else {
        base[a].val = MW_VAL_NULL;
        MW_NEXT();
      }
    }
  }
#else
  MW_UNUSED(mv);
  MW_UNUSED(kv);
#endif
  MW_CALL_SLOW(mw_slow_map_get(vm, a, MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(MAP_SET) {
  /* Inline Map Probe #0 fast overwrite & direct zero-tombstone insert! */
  uint32_t a = MW_INSN_A(insn);
  MwValue mv = base[a].val;
  MwValue kv = base[MW_INSN_B(insn)].val;
  MwValue vv = base[MW_INSN_C(insn)].val;
#if MW_VALUE_BITS == 32
  if (MW_LIKELY(mw_is_ram_obj(mv) && mw_is_int31(kv))) {
    MwObjMap *map = (MwObjMap *)(heap_base + mw_as_ram_off(mv));
    if (MW_LIKELY(mw_hdr_type(map->hdr) == MW_OBJ_MAP && mw_is_ram_obj(map->entries))) {
      uint32_t mask = mw_hdr_aux24(map->hdr);
      uint32_t h = mw_fmix32((uint32_t)mw_as_int31(kv));
      MwObjArray *arr = (MwObjArray *)(heap_base + mw_as_ram_off(map->entries));
      MwMapEntry *e = &mw_arr_map_entries(arr)[h & mask];
      if (MW_LIKELY(e->key == kv)) {
        e->value = vv;
        MW_NEXT();
      }
      uint32_t cap = mask + 1u;
      if (MW_LIKELY(e->key == MW_VAL_UNDEFINED && (map->count + 1u) * 4u <= cap * 3u)) {
        e->key = kv;
        e->value = vv;
        map->count++;
        MW_NEXT();
      }
    }
  }
#else
  MW_UNUSED(mv);
  MW_UNUSED(kv);
  MW_UNUSED(vv);
#endif
  MW_CALL_SLOW(mw_slow_map_set(vm, a, MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(STRUCT_COPY) {
  uint32_t a = MW_INSN_A(insn);
  uint32_t b = MW_INSN_B(insn);
  uint32_t n = MW_INSN_C(insn);
  memmove(&base[a], &base[b], n * sizeof(MwReg));
  MW_NEXT();
} MW_END_OP()

MW_OP(STRUCT_LOAD) {
  MW_CALL_SLOW(mw_slow_struct_load(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(STRUCT_STORE) {
  MW_CALL_SLOW(mw_slow_struct_store(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(GUARD_NUM) {
  /* Phase-1/2 boundary guard: check R[B] is Num and unbox to raw R[A] per kind C */
  MwResult res = mw_slow_guard_num(vm, base, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn));
  if (MW_UNLIKELY(res != MW_RESULT_OK)) {
    MW_RETURN(res);
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(GUARD_CLASS) {
  uint32_t d = MW_INSN_D(insn);
  uint16_t want_cid = (uint16_t)(d & 0x7FFFu);
  bool nullable = (d & 0x8000u) != 0u;
  MwValue v = base[MW_INSN_A(insn)].val;
  if (MW_UNLIKELY(!(nullable && mw_is_null(v)) && mw_val_class_id(vm, v) != want_cid)) {
    MwValue emsg = MW_VAL_NULL;
    (void)mw_make_cstring(vm, "TypeError: Class type mismatch.", &emsg);
    MW_RETURN(mw_vm_runtime_error(vm, emsg));
  }
  MW_NEXT();
} MW_END_OP()

MW_OP(BOX_RAW) {
  MW_CALL_SLOW(mw_slow_box_raw(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(IS_TYPE) {
  MW_CALL_SLOW(mw_slow_is_type(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(CLOSURE) {
  MW_CALL_SLOW(mw_slow_closure(vm, MW_INSN_A(insn), (uint16_t)MW_INSN_D(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(RANGE_NEW) {
  MW_CALL_SLOW(mw_slow_range_new(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn) != 0u));
  MW_NEXT();
} MW_END_OP()

MW_OP(STR_INTERP) {
  MW_CALL_SLOW(mw_slow_str_interp(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn)));
  MW_NEXT();
} MW_END_OP()

MW_OP(META_DEF) {
  uint32_t aux = *pc++;
  MW_CALL_SLOW(mw_slow_meta_def(vm, MW_INSN_A(insn), MW_INSN_B(insn), MW_INSN_C(insn), aux));
  MW_NEXT();
} MW_END_OP()
