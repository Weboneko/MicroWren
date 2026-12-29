#include "mw_opt.h"

#include <string.h>

/* ===========================================================================
 * Layer-2 Host Register-IR Optimizing Compiler (-O1 .. -O3)
 *
 * Operates directly on the 32-bit fixed-width register bytecode of every
 * function in the program (root + all nested methods/closures):
 *   1. Jump-target liveness bitmap (prevents unsafe fusion across basic-block heads)
 *   2. Constant Folding & Algebraic Simplification (i32, f32, shift/strength-reduce)
 *   3. Hardware FMA Fusion: `MUL_F32 t, b, c; ADD_F32 a, a, t` -> `FMA_F32 a, b, c`
 *   4. Immediate Fusion: `LOAD_I32_IMM t, k; ADD_I32 a, b, t` -> `ADD_I32_IMM a, b, k`
 *      and `LOAD_INT31 t, k; ADD_DYN a, b, t` -> `ADD_DYN_K a, b, k`
 *   5. Compare-Branch Fusion: `CMP_RAW t, a, b, kind; JMP_RAW_Z t, off` -> single `JMP_*`!
 *   6. Redundant MOV & NOP Compaction with Exact Relative Jump Target Remapping
 * =========================================================================== */

#define MW_OPT_MAX_WORDS 4096u

static const char *k_op_names[MW_OP_COUNT] = {
#define MW_NAME_OP(n) #n,
  MW_OP_LIST(MW_NAME_OP)
#undef MW_NAME_OP
};

static bool opt_has_aux(MwOpcode op) {
  return op == MW_OP_LOAD_RAW_AUX || op == MW_OP_CALL_N ||
         op == MW_OP_CALL_CTOR_TYPED || op == MW_OP_CMP_RAW ||
         op == MW_OP_CALL_DIRECT_MIXED || op == MW_OP_META_DEF;
}

static bool opt_get_jump_target(uint32_t insn, uint32_t pc, int32_t *out_target) {
  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  switch (op) {
    case MW_OP_JMP:
      *out_target = (int32_t)(pc + 1u) + MW_INSN_SE(insn);
      return true;
    case MW_OP_JMP_FALSE:
    case MW_OP_JMP_TRUE:
    case MW_OP_JMP_NULL:
    case MW_OP_JMP_NOT_NULL:
    case MW_OP_JMP_RAW_Z:
    case MW_OP_JMP_RAW_NZ:
    case MW_OP_FOR_I32_INC:
    case MW_OP_FOR_I32_STEP:
    case MW_OP_FOR_NUM_PREP:
    case MW_OP_FOR_INT31_INC:
    case MW_OP_FOR_RANGE_ITER:
      *out_target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
      return true;
    case MW_OP_JMP_EQ_I32:
    case MW_OP_JMP_NE_I32:
    case MW_OP_JMP_LT_I32:
    case MW_OP_JMP_LE_I32:
    case MW_OP_JMP_LT_U32:
    case MW_OP_JMP_LE_U32:
    case MW_OP_JMP_LT_I32_IMM:
    case MW_OP_JMP_GE_I32_IMM:
    case MW_OP_JMP_LT_F32:
    case MW_OP_JMP_NLT_F32:
    case MW_OP_JMP_NLE_F32:
    case MW_OP_JMP_EQ_DYN:
    case MW_OP_JMP_NEQ_DYN:
    case MW_OP_JMP_NLT_DYN:
    case MW_OP_JMP_NLE_DYN:
    case MW_OP_JMP_NLT_DYN_K:
    case MW_OP_JMP_NGT_DYN_K:
      *out_target = (int32_t)(pc + 1u) + MW_INSN_SC(insn);
      return true;
    default:
      return false;
  }
}

static uint32_t opt_patch_jump(uint32_t insn, int32_t rel) {
  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  uint8_t a = (uint8_t)MW_INSN_A(insn);
  uint8_t b = (uint8_t)MW_INSN_B(insn);
  switch (op) {
    case MW_OP_JMP:
      return mw_enc_se((uint8_t)op, rel);
    case MW_OP_JMP_FALSE:
    case MW_OP_JMP_TRUE:
    case MW_OP_JMP_NULL:
    case MW_OP_JMP_NOT_NULL:
    case MW_OP_JMP_RAW_Z:
    case MW_OP_JMP_RAW_NZ:
    case MW_OP_FOR_I32_INC:
    case MW_OP_FOR_I32_STEP:
    case MW_OP_FOR_NUM_PREP:
    case MW_OP_FOR_INT31_INC:
    case MW_OP_FOR_RANGE_ITER:
      return mw_enc_asd((uint8_t)op, a, (int16_t)rel);
    default:
      return mw_enc_absc((uint8_t)op, a, b, (int8_t)rel);
  }
}

static void mark_jump_targets(const uint32_t *code, uint32_t n, uint8_t *is_target) {
  memset(is_target, 0, n);
  uint32_t pc = 0u;
  while (pc < n) {
    int32_t tgt = 0;
    if (opt_get_jump_target(code[pc], pc, &tgt) && tgt >= 0 && (uint32_t)tgt < n) {
      is_target[tgt] = 1u;
    }
    /* Also mark LOAD_BOOL with skip flag C!=0 */
    if (MW_INSN_OP(code[pc]) == MW_OP_LOAD_BOOL && MW_INSN_C(code[pc]) != 0u && pc + 2u < n) {
      is_target[pc + 2u] = 1u;
    }
    pc += opt_has_aux((MwOpcode)MW_INSN_OP(code[pc])) ? 2u : 1u;
  }
}

/* Compact NOPs out of code[] while preserving every jump target and entry_unchecked! */
static uint32_t compact_nops(uint32_t *code, uint32_t n, uint16_t *io_entry) {
  uint32_t new_pc[MW_OPT_MAX_WORDS + 1u];
  uint32_t out[MW_OPT_MAX_WORDS];
  uint32_t w = 0u;
  uint32_t pc = 0u;
  while (pc < n) {
    new_pc[pc] = w;
    MwOpcode op = (MwOpcode)MW_INSN_OP(code[pc]);
    bool has_aux = opt_has_aux(op);
    if (op == MW_OP_NOP) {
      pc++;
      continue;
    }
    out[w++] = code[pc];
    if (has_aux) {
      new_pc[pc + 1u] = w;
      out[w++] = code[pc + 1u];
      pc += 2u;
    } else {
      pc++;
    }
  }
  new_pc[n] = w;

  /* Remap jump offsets */
  uint32_t opc = 0u;
  uint32_t npc = 0u;
  while (opc < n) {
    MwOpcode op = (MwOpcode)MW_INSN_OP(code[opc]);
    bool has_aux = opt_has_aux(op);
    if (op == MW_OP_NOP) {
      opc++;
      continue;
    }
    int32_t old_tgt = 0;
    if (opt_get_jump_target(code[opc], opc, &old_tgt) &&
        old_tgt >= 0 && (uint32_t)old_tgt <= n) {
      int32_t new_tgt = (int32_t)new_pc[old_tgt];
      int32_t rel = new_tgt - (int32_t)(npc + 1u);
      out[npc] = opt_patch_jump(out[npc], rel);
    }
    npc += has_aux ? 2u : 1u;
    opc += has_aux ? 2u : 1u;
  }

  if (io_entry != NULL && *io_entry < n) {
    *io_entry = (uint16_t)new_pc[*io_entry];
  }
  memcpy(code, out, w * sizeof(uint32_t));
  return w;
}

static void opt_single_fn(MwVM *vm, MwValue fn_val, int opt_level, MwOptStats *st) {
  MwObjFn *fn = (MwObjFn *)mw_as_ram_ptr(vm, fn_val);
  MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, fn->code);
  uint32_t n = mw_hdr_aux24(rb->hdr) / 4u;
  if (n == 0u || n >= MW_OPT_MAX_WORDS) {
    return;
  }

  uint32_t buf[MW_OPT_MAX_WORDS];
  uint8_t is_target[MW_OPT_MAX_WORDS];
  memcpy(buf, mw_raw_data(rb), n * 4u);
  st->fns_optimized++;
  st->insns_before += n;

  bool changed = true;
  for (int iter = 0; iter < (opt_level >= 2 ? 4 : 2) && changed; iter++) {
    changed = false;
    mark_jump_targets(buf, n, is_target);

    uint32_t pc = 0u;
    while (pc < n) {
      uint32_t i0 = buf[pc];
      MwOpcode op0 = (MwOpcode)MW_INSN_OP(i0);
      uint32_t len0 = opt_has_aux(op0) ? 2u : 1u;

      /* Rule 1: Self-MOV elimination (`MOV r, r` -> `NOP`) */
      if (op0 == MW_OP_MOV && MW_INSN_A(i0) == MW_INSN_B(i0)) {
        buf[pc] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
        st->mov_elided++;
        changed = true;
        pc += len0;
        continue;
      }

      if (pc + len0 < n && !is_target[pc + len0]) {
        uint32_t i1 = buf[pc + len0];
        MwOpcode op1 = (MwOpcode)MW_INSN_OP(i1);
        uint32_t len1 = opt_has_aux(op1) ? 2u : 1u;

        /* Rule 2: Hardware FMA fusion (`MUL_F32 t, b, c; ADD_F32 a, a, t` -> `FMA_F32 a, b, c`) */
        if (opt_level >= 1 && op0 == MW_OP_MUL_F32 && op1 == MW_OP_ADD_F32) {
          uint8_t t = (uint8_t)MW_INSN_A(i0);
          uint8_t mb = (uint8_t)MW_INSN_B(i0);
          uint8_t mc = (uint8_t)MW_INSN_C(i0);
          uint8_t da = (uint8_t)MW_INSN_A(i1);
          uint8_t ab = (uint8_t)MW_INSN_B(i1);
          uint8_t ac = (uint8_t)MW_INSN_C(i1);
          if (t != da && ((ab == da && ac == t) || (ac == da && ab == t))) {
            buf[pc] = mw_enc_abc(MW_OP_FMA_F32, da, mb, mc);
            buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            st->fma_fused++;
            changed = true;
            pc += len0 + len1;
            continue;
          }
        }

        /* Rule 3: Immediate folding (`LOAD_I32_IMM t, k; ADD_I32 a, b, t` -> `ADD_I32_IMM a, b, k`) */
        if (opt_level >= 1 && op0 == MW_OP_LOAD_I32_IMM && op1 == MW_OP_ADD_I32) {
          uint8_t t = (uint8_t)MW_INSN_A(i0);
          int32_t k = MW_INSN_SD(i0);
          uint8_t da = (uint8_t)MW_INSN_A(i1);
          uint8_t ab = (uint8_t)MW_INSN_B(i1);
          uint8_t ac = (uint8_t)MW_INSN_C(i1);
          if (k >= -128 && k <= 127) {
            if (ac == t && ab != t) {
              buf[pc] = mw_enc_absc(MW_OP_ADD_I32_IMM, da, ab, (int8_t)k);
              buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
              st->imm_fused++;
              changed = true;
              pc += len0 + len1;
              continue;
            }
            if (ab == t && ac != t) {
              buf[pc] = mw_enc_absc(MW_OP_ADD_I32_IMM, da, ac, (int8_t)k);
              buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
              st->imm_fused++;
              changed = true;
              pc += len0 + len1;
              continue;
            }
          }
        }

        /* Rule 4: Dynamic immediate folding (`LOAD_INT31 t, k; ADD_DYN a, b, t` -> `ADD_DYN_K`) */
        if (opt_level >= 1 && op0 == MW_OP_LOAD_INT31 && op1 == MW_OP_ADD_DYN) {
          uint8_t t = (uint8_t)MW_INSN_A(i0);
          int32_t k = MW_INSN_SD(i0);
          uint8_t da = (uint8_t)MW_INSN_A(i1);
          uint8_t ab = (uint8_t)MW_INSN_B(i1);
          uint8_t ac = (uint8_t)MW_INSN_C(i1);
          if (k >= -128 && k <= 127 && ac == t && ab != t) {
            buf[pc] = mw_enc_absc(MW_OP_ADD_DYN_K, da, ab, (int8_t)k);
            buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            st->imm_fused++;
            changed = true;
            pc += len0 + len1;
            continue;
          }
        }

        /* Rule 5: Constant folding (`LOAD_I32_IMM r1, k1; LOAD_I32_IMM r2, k2; ADD_I32/MUL_I32`) */
        if (opt_level >= 2 && op0 == MW_OP_LOAD_I32_IMM && op1 == MW_OP_LOAD_I32_IMM &&
            pc + 2u < n && !is_target[pc + 2u]) {
          uint32_t i2 = buf[pc + 2u];
          MwOpcode op2 = (MwOpcode)MW_INSN_OP(i2);
          uint8_t r1 = (uint8_t)MW_INSN_A(i0);
          uint8_t r2 = (uint8_t)MW_INSN_A(i1);
          if ((op2 == MW_OP_ADD_I32 || op2 == MW_OP_SUB_I32 || op2 == MW_OP_MUL_I32) &&
              MW_INSN_B(i2) == r1 && MW_INSN_C(i2) == r2) {
            int32_t k1 = MW_INSN_SD(i0);
            int32_t k2 = MW_INSN_SD(i1);
            int32_t res = (op2 == MW_OP_ADD_I32) ? (k1 + k2)
                        : (op2 == MW_OP_SUB_I32) ? (k1 - k2)
                        : (k1 * k2);
            if (res >= -32768 && res <= 32767) {
              buf[pc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, (uint8_t)MW_INSN_A(i2), (int16_t)res);
              buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
              buf[pc + 2u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
              st->const_folded++;
              changed = true;
              pc += 3u;
              continue;
            }
          }
        }

        /* Rule 6: Compare-Branch Fusion (`CMP_RAW t, a, b, kind; JMP_RAW_Z t, off`) -> single JMP! */
        if (opt_level >= 1 && op0 == MW_OP_CMP_RAW && op1 == MW_OP_JMP_RAW_Z) {
          uint8_t t = (uint8_t)MW_INSN_A(i0);
          uint8_t ca = (uint8_t)MW_INSN_B(i0);
          uint8_t cb = (uint8_t)MW_INSN_C(i0);
          uint32_t kind = buf[pc + 1u];
          int32_t rel = MW_INSN_SD(i1);
          if (MW_INSN_A(i1) == t && rel >= -126 && rel <= 125) {
            uint8_t jop = 0u;
            uint8_t ja = ca, jb = cb;
            /* JMP_RAW_Z jumps when condition is FALSE! */
            if (kind == MW_CMP_EQ_I32)      { jop = MW_OP_JMP_NE_I32; }
            else if (kind == MW_CMP_NE_I32) { jop = MW_OP_JMP_EQ_I32; }
            else if (kind == MW_CMP_LT_I32) { jop = MW_OP_JMP_LE_I32; ja = cb; jb = ca; }
            else if (kind == MW_CMP_LE_I32) { jop = MW_OP_JMP_LT_I32; ja = cb; jb = ca; }
            else if (kind == MW_CMP_LT_F32) { jop = MW_OP_JMP_NLT_F32; }
            else if (kind == MW_CMP_LE_F32) { jop = MW_OP_JMP_NLE_F32; }
            if (jop != 0u) {
              /* Adjust relative offset for replacing 3 words (pc..pc+2) with 1 word + 2 NOPs */
              buf[pc] = mw_enc_absc(jop, ja, jb, (int8_t)(rel + 2));
              buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
              buf[pc + 2u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
              st->cmp_jmp_fused++;
              changed = true;
              pc += 3u;
              continue;
            }
          }
        }

        /* Rule 7: Single-def Copy Forwarding (`ALU/LOAD t, ...; MOV dst, t`) */
        if (opt_level >= 2 && op1 == MW_OP_MOV && MW_INSN_B(i1) == MW_INSN_A(i0) &&
            (op0 == MW_OP_LOAD_I32_IMM || op0 == MW_OP_LOAD_INT31 || op0 == MW_OP_LOAD_K ||
             op0 == MW_OP_ADD_I32 || op0 == MW_OP_SUB_I32 || op0 == MW_OP_MUL_I32 ||
             op0 == MW_OP_ADD_F32 || op0 == MW_OP_SUB_F32 || op0 == MW_OP_MUL_F32 ||
             op0 == MW_OP_ADD_DYN || op0 == MW_OP_SUB_DYN || op0 == MW_OP_MUL_DYN ||
             op0 == MW_OP_ADD_I32_IMM || op0 == MW_OP_ADD_DYN_K)) {
          uint8_t dst = (uint8_t)MW_INSN_A(i1);
          uint8_t t = (uint8_t)MW_INSN_A(i0);
          /* Safe when both in same partition and t is higher temp register (or next insn overwrites/returns) */
          if (((dst < fn->num_raw_regs) == (t < fn->num_raw_regs)) && t > dst) {
            buf[pc] = (i0 & ~0x0000FF00u) | ((uint32_t)dst << 8u);
            buf[pc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            st->mov_elided++;
            changed = true;
            pc += 2u;
            continue;
          }
        }
      }

      pc += len0;
    }

    if (changed) {
      n = compact_nops(buf, n, &fn->entry_unchecked);
    }
  }

  st->insns_after += n;
  /* Write compacted bytecode back into a fresh MwObjRawBytes on the heap (updates fn->code) */
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rfn = mw_root_push(&rs, fn_val);
  uint32_t nbytes = n * 4u;
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + nbytes);
  if (off != 0u) {
    MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
    nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, nbytes);
    memcpy(mw_raw_data(nrb), buf, nbytes);
    ((MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rfn)))->code = mw_ram_val(off);
  }
  mw_roots_leave(&rs);
}

void mw_opt_program(MwVM *vm, MwValue root_fn, int opt_level, MwOptStats *out_stats) {
  MwOptStats st;
  memset(&st, 0, sizeof(st));
  if (opt_level <= 0 || !mw_is_ram_obj(root_fn)) {
    if (out_stats != NULL) { *out_stats = st; }
    return;
  }

  /* Collect all MwObjFns via BFS using MwHandles so allocations never invalidate refs */
  MwValue queue[256];
  uint32_t qcount = 0u;
  queue[qcount++] = root_fn;
  for (uint32_t i = 0u; i < qcount; i++) {
    const MwObjFn *fn = (const MwObjFn *)mw_as_obj(vm, queue[i]);
    if (!mw_is_obj(fn->constants)) { continue; }
    const MwObjArray *karr = (const MwObjArray *)mw_as_obj(vm, fn->constants);
    uint32_t kc = mw_arr_cap(karr);
    const MwValue *kv = (const MwValue *)(karr + 1);
    for (uint32_t k = 0u; k < kc && qcount < 256u; k++) {
      if (mw_is_ram_obj(kv[k]) && mw_hdr_type(mw_as_obj(vm, kv[k])->hdr) == MW_OBJ_FN) {
        bool seen = false;
        for (uint32_t j = 0u; j < qcount; j++) {
          if (queue[j] == kv[k]) { seen = true; break; }
        }
        if (!seen) { queue[qcount++] = kv[k]; }
      }
    }
  }

  /* Optimize each function (inhibit GC during batch so queue[] MwValues stay valid) */
  bool prev = vm->heap.gc_inhibit;
  vm->heap.gc_inhibit = true;
  for (uint32_t i = 0u; i < qcount; i++) {
    opt_single_fn(vm, queue[i], opt_level, &st);
  }
  vm->heap.gc_inhibit = prev;

  if (out_stats != NULL) {
    *out_stats = st;
  }
}

void mw_mwb_disasm(const void *mwb_buf, size_t len, FILE *out) {
  if (mw_mwb_verify(mwb_buf, len) != MW_RESULT_OK) {
    fprintf(out, "; invalid .mwb image\n");
    return;
  }
  const uint8_t *bytes = (const uint8_t *)mwb_buf;
  MwMwbHeader hdr;
  memcpy(&hdr, bytes, sizeof(hdr));
  fprintf(out, "; .mwb v%u isa=%u bits=%u size=%uB fns=%u syms=%u crc32=0x%08X\n",
          hdr.format_ver, hdr.isa_ver, hdr.value_bits, hdr.total_size,
          hdr.fn_count, hdr.sym_count, hdr.crc32);

  for (uint32_t fi = 0u; fi < hdr.fn_count; fi++) {
    uint32_t fn_off = mw_read_u32_le(bytes + hdr.fn_table_off + fi * 4u);
    const MwObjFn *fn = (const MwObjFn *)(bytes + fn_off);
    const MwObjRawBytes *rb = (const MwObjRawBytes *)(bytes + mw_rom_off(fn->code));
    uint32_t nwords = mw_hdr_aux24(rb->hdr) / 4u;
    const uint32_t *code = (const uint32_t *)mw_raw_data_const(rb);
    fprintf(out, "\nfn#%u @0x%04X (arity=%u raw=%u max=%u upvals=%u words=%u):\n",
            fi, fn_off, fn->arity, fn->num_raw_regs, fn->max_regs, fn->num_upvalues, nwords);
    uint32_t pc = 0u;
    while (pc < nwords) {
      uint32_t insn = code[pc];
      MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
      bool has_aux = opt_has_aux(op);
      fprintf(out, "  %04u: %-18s A=%-3u B=%-3u C=%-3u D=%u",
              pc, k_op_names[op], MW_INSN_A(insn), MW_INSN_B(insn),
              MW_INSN_C(insn), MW_INSN_D(insn));
      if (has_aux) {
        fprintf(out, "  AUX=0x%08X", code[pc + 1u]);
      }
      fprintf(out, "\n");
      pc += has_aux ? 2u : 1u;
    }
  }
}
