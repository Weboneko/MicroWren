#include "mw_opt.h"

#include <math.h>
#include <stdlib.h>
#include <string.h>

/* ===========================================================================
 * Layer-2 Host CFG / Liveness / Register-IR Optimizing Compiler (-O1 .. -O3)
 *
 * Operates directly on the 32-bit fixed-width register bytecode of every
 * function in the program (root + all nested methods/closures):
 *   1. Exact CFG basic block partitioning (jump targets, LOAD_BOOL skips,
 *      fallthroughs, dual entry points 0 and entry_unchecked)
 *   2. Exact 256-bit backward register liveness analysis (accounting for
 *      contiguous call windows, STRUCT_COPY/RETURN_STRUCT/LIST_NEW/STR_INTERP/
 *      FOR_* ranges, and closure-captured local upvalues)
 *   3. Local Constant Propagation, Constant Folding & Algebraic Simplification
 *      (i32/f32/int31 propagation, identity/zero/power-of-2 shift reduction,
 *      immediate ALU & branch folding, 2-word LOAD_RAW_AUX shrinking)
 *   4. Copy Propagation & Local GVN within basic blocks
 *   5. Liveness-guarded Peephole & Fusion:
 *      - Hardware FMA fusion (`MUL_F32` + `ADD_F32` -> `FMA_F32`)
 *      - Compare-Branch fusion (`CMP_RAW` + `JMP_RAW_Z/NZ` -> `JMP_*_I32/U32/F32`)
 *      - Immediate-Branch & Immediate-ALU fusion
 *      - Single-def Copy Forwarding
 *      - Safe 0-arg Tail-Call Promotion (`CALL_0` + `RETURN` -> `TAIL_CALL`)
 *   6. Liveness-driven Dead Code / Dead Store Elimination (DCE)
 *   7. Safe NOP Compaction (preserves LOAD_BOOL skip slots & verifies all
 *      sC/sD/sE signed jump offset bounds before committing)
 * =========================================================================== */

#define MW_OPT_MAX_CODE_WORDS 65535u

static const char *k_op_names[MW_OP_COUNT] = {
#define MW_NAME_OP(n) #n,
  MW_OP_LIST(MW_NAME_OP)
#undef MW_NAME_OP
};

const char *mw_target_arch_name(MwTargetArch target) {
  switch (target) {
    case MW_TARGET_ARM:    return "arm";
    case MW_TARGET_XTENSA: return "xtensa";
    case MW_TARGET_RISCV:  return "riscv";
    case MW_TARGET_GENERIC:
    default:               return "generic";
  }
}

/* ===========================================================================
 * 256-bit Register Bitset
 * =========================================================================== */

typedef struct {
  uint64_t w[4];
} MwRegSet;

static void rs_clear(MwRegSet *s) {
  s->w[0] = 0ULL;
  s->w[1] = 0ULL;
  s->w[2] = 0ULL;
  s->w[3] = 0ULL;
}

static void rs_set(MwRegSet *s, uint32_t r) {
  if (r < 256u) {
    s->w[r >> 6u] |= (1ULL << (r & 63u));
  }
}

static bool rs_has(const MwRegSet *s, uint32_t r) {
  return (r < 256u) && ((s->w[r >> 6u] & (1ULL << (r & 63u))) != 0ULL);
}

static void rs_set_range(MwRegSet *s, uint32_t start, uint32_t count, uint32_t limit) {
  for (uint32_t i = 0u; i < count; i++) {
    uint32_t r = start + i;
    if (r >= limit || r >= 256u) {
      break;
    }
    rs_set(s, r);
  }
}

static bool rs_is_empty(const MwRegSet *s) {
  return (s->w[0] | s->w[1] | s->w[2] | s->w[3]) == 0ULL;
}

static bool rs_intersects(const MwRegSet *a, const MwRegSet *b) {
  return ((a->w[0] & b->w[0]) | (a->w[1] & b->w[1]) |
          (a->w[2] & b->w[2]) | (a->w[3] & b->w[3])) != 0ULL;
}

static bool rs_or_eq(MwRegSet *dst, const MwRegSet *src) {
  uint64_t o0 = dst->w[0], o1 = dst->w[1], o2 = dst->w[2], o3 = dst->w[3];
  dst->w[0] |= src->w[0];
  dst->w[1] |= src->w[1];
  dst->w[2] |= src->w[2];
  dst->w[3] |= src->w[3];
  return (dst->w[0] != o0) || (dst->w[1] != o1) || (dst->w[2] != o2) || (dst->w[3] != o3);
}

static MwRegSet rs_union_diff(const MwRegSet *use, const MwRegSet *live_out, const MwRegSet *def) {
  MwRegSet r;
  r.w[0] = use->w[0] | (live_out->w[0] & ~def->w[0]);
  r.w[1] = use->w[1] | (live_out->w[1] & ~def->w[1]);
  r.w[2] = use->w[2] | (live_out->w[2] & ~def->w[2]);
  r.w[3] = use->w[3] | (live_out->w[3] & ~def->w[3]);
  return r;
}

static bool rs_eq(const MwRegSet *a, const MwRegSet *b) {
  return a->w[0] == b->w[0] && a->w[1] == b->w[1] &&
         a->w[2] == b->w[2] && a->w[3] == b->w[3];
}

/* ===========================================================================
 * Instruction Classification Helpers
 * =========================================================================== */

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

static bool opt_jump_offset_fits(MwOpcode op, int32_t rel) {
  switch (op) {
    case MW_OP_JMP:
      return rel >= -8388608 && rel <= 8388607;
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
      return rel >= -32768 && rel <= 32767;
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
      return rel >= -128 && rel <= 127;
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

static bool opt_is_terminator(uint32_t insn) {
  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  return op == MW_OP_RETURN || op == MW_OP_RETURN_RAW || op == MW_OP_RETURN_STRUCT ||
         op == MW_OP_RETURN_NULL || op == MW_OP_RETURN_THIS ||
         op == MW_OP_TAIL_CALL || op == MW_OP_TAIL_CALL_DIRECT;
}

static bool opt_insn_is_pure(uint32_t insn) {
  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  switch (op) {
    case MW_OP_NOP:
    case MW_OP_MOV:
    case MW_OP_LOAD_NULL:
    case MW_OP_LOAD_INT31:
    case MW_OP_LOAD_I32_IMM:
    case MW_OP_LOAD_K:
    case MW_OP_LOAD_RAW_AUX:
    case MW_OP_ADD_I32:
    case MW_OP_SUB_I32:
    case MW_OP_MUL_I32:
    case MW_OP_ADD_I32_IMM:
    case MW_OP_NEG_I32:
    case MW_OP_BIT_AND:
    case MW_OP_BIT_OR:
    case MW_OP_BIT_XOR:
    case MW_OP_BIT_SHL:
    case MW_OP_BIT_SHR:
    case MW_OP_BIT_SHIFT_IMM:
    case MW_OP_ADD_F32:
    case MW_OP_SUB_F32:
    case MW_OP_MUL_F32:
    case MW_OP_DIV_F32:
    case MW_OP_FMA_F32:
    case MW_OP_CONV_RAW:
    case MW_OP_CMP_RAW:
    case MW_OP_STRUCT_COPY:
      return true;
    case MW_OP_LOAD_BOOL:
      return MW_INSN_C(insn) == 0u;
    default:
      return false;
  }
}

/* Can this instruction invoke user Wren code (and thus read/mutate captured locals)? */
static bool opt_may_invoke_user(MwOpcode op) {
  switch (op) {
    case MW_OP_NOT_DYN:
    case MW_OP_ADD_DYN:
    case MW_OP_SUB_DYN:
    case MW_OP_MUL_DYN:
    case MW_OP_DIV_DYN:
    case MW_OP_MOD_DYN:
    case MW_OP_ADD_DYN_K:
    case MW_OP_NEG_DYN:
    case MW_OP_EQ_DYN:
    case MW_OP_JMP_EQ_DYN:
    case MW_OP_JMP_NEQ_DYN:
    case MW_OP_JMP_NLT_DYN:
    case MW_OP_JMP_NLE_DYN:
    case MW_OP_JMP_NLT_DYN_K:
    case MW_OP_JMP_NGT_DYN_K:
    case MW_OP_FOR_NUM_PREP:
    case MW_OP_FOR_INT31_INC:
    case MW_OP_FOR_RANGE_ITER:
    case MW_OP_CALL_0:
    case MW_OP_CALL_1:
    case MW_OP_CALL_N:
    case MW_OP_CALL_SUPER:
    case MW_OP_CALL_CTOR:
    case MW_OP_CALL_DIRECT:
    case MW_OP_CALL_DIRECT_MIXED:
    case MW_OP_CALL_CTOR_TYPED:
    case MW_OP_CALL_CLOSURE:
    case MW_OP_TAIL_CALL:
    case MW_OP_TAIL_CALL_DIRECT:
    case MW_OP_FASTCALL:
    case MW_OP_LIST_GET:
    case MW_OP_LIST_SET:
    case MW_OP_LIST_ADD:
    case MW_OP_MAP_GET:
    case MW_OP_MAP_SET:
    case MW_OP_IS_TYPE:
    case MW_OP_META_DEF:
      return true;
    default:
      return false;
  }
}

/* Scan CLOSURE instructions in fn to find all local registers captured as open upvalues */
static void collect_captured_regs(const MwVM *vm, const MwObjFn *fn,
                                  const uint32_t *code, uint32_t n,
                                  MwRegSet *out_captured) {
  rs_clear(out_captured);
  if (!mw_is_obj(fn->constants)) {
    return;
  }
  const MwObjArray *karr = (const MwObjArray *)mw_as_obj(vm, fn->constants);
  uint32_t kcount = mw_arr_cap(karr);
  const MwValue *kv = (const MwValue *)(karr + 1);

  uint32_t pc = 0u;
  while (pc < n) {
    uint32_t insn = code[pc];
    MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
    if (op == MW_OP_CLOSURE) {
      uint32_t kidx = MW_INSN_D(insn);
      if (kidx < kcount && mw_is_obj(kv[kidx]) &&
          mw_hdr_type(mw_as_obj(vm, kv[kidx])->hdr) == MW_OBJ_FN) {
        const MwObjFn *child = (const MwObjFn *)mw_as_obj(vm, kv[kidx]);
        if (child->num_upvalues > 0u && kidx + 1u < kcount && mw_is_obj(kv[kidx + 1u])) {
          const MwObjRawBytes *desc_rb = (const MwObjRawBytes *)mw_as_obj(vm, kv[kidx + 1u]);
          uint32_t blen = mw_hdr_aux24(desc_rb->hdr);
          const uint8_t *dp = mw_raw_data_const(desc_rb);
          for (uint32_t u = 0u; u < child->num_upvalues && (u + 1u) * 2u <= blen; u++) {
            uint16_t d = 0u;
            memcpy(&d, dp + u * 2u, 2u);
            if ((d & 0x8000u) != 0u) {
              uint32_t reg_idx = d & 0x3FFFu;
              if (reg_idx < fn->max_regs) {
                rs_set(out_captured, reg_idx);
              }
            }
          }
        }
      }
    }
    pc += opt_has_aux(op) ? 2u : 1u;
  }
}

/* Compute exact (or sound conservative) USE, MUST_DEF, and MAY_DEF sets for an instruction */
static void opt_insn_effects(uint32_t insn, uint32_t aux, uint8_t num_raw, uint8_t max_regs,
                             const MwRegSet *captured,
                             MwRegSet *out_use, MwRegSet *out_must_def, MwRegSet *out_may_def) {
  rs_clear(out_use);
  rs_clear(out_must_def);
  rs_clear(out_may_def);

  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  uint32_t a = MW_INSN_A(insn);
  uint32_t b = MW_INSN_B(insn);
  uint32_t c = MW_INSN_C(insn);

  switch (op) {
    case MW_OP_NOP:
    case MW_OP_JMP:
    case MW_OP_RETURN_NULL:
      break;

    case MW_OP_MOV:
    case MW_OP_NOT_DYN:
    case MW_OP_ADD_I32_IMM:
    case MW_OP_NEG_I32:
    case MW_OP_BIT_SHIFT_IMM:
    case MW_OP_CONV_RAW:
    case MW_OP_ADD_DYN_K:
    case MW_OP_NEG_DYN:
    case MW_OP_GET_FIELD_OBJ:
      rs_set(out_use, b);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_LOAD_NULL:
      rs_set_range(out_must_def, a, b + 1u, max_regs);
      rs_set_range(out_may_def, a, b + 1u, max_regs);
      break;

    case MW_OP_LOAD_BOOL:
    case MW_OP_LOAD_INT31:
    case MW_OP_LOAD_I32_IMM:
    case MW_OP_LOAD_K:
    case MW_OP_LOAD_RAW_AUX:
    case MW_OP_GET_UPVAL:
    case MW_OP_GET_MODULE:
    case MW_OP_MAP_NEW:
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_CLOSURE:
      rs_or_eq(out_use, captured);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_JMP_FALSE:
    case MW_OP_JMP_TRUE:
    case MW_OP_JMP_NULL:
    case MW_OP_JMP_NOT_NULL:
    case MW_OP_JMP_RAW_Z:
    case MW_OP_JMP_RAW_NZ:
    case MW_OP_JMP_LT_I32_IMM:
    case MW_OP_JMP_GE_I32_IMM:
    case MW_OP_JMP_NLT_DYN_K:
    case MW_OP_JMP_NGT_DYN_K:
    case MW_OP_SET_UPVAL:
    case MW_OP_SET_MODULE:
    case MW_OP_GUARD_CLASS:
    case MW_OP_RETURN:
    case MW_OP_RETURN_RAW:
      rs_set(out_use, a);
      break;

    case MW_OP_RETURN_THIS:
      rs_set(out_use, num_raw);
      break;

    case MW_OP_RETURN_STRUCT:
      rs_set_range(out_use, a, b, num_raw);
      break;

    case MW_OP_ADD_I32:
    case MW_OP_SUB_I32:
    case MW_OP_MUL_I32:
    case MW_OP_DIV_I32:
    case MW_OP_MOD_I32:
    case MW_OP_BIT_AND:
    case MW_OP_BIT_OR:
    case MW_OP_BIT_XOR:
    case MW_OP_BIT_SHL:
    case MW_OP_BIT_SHR:
    case MW_OP_ADD_F32:
    case MW_OP_SUB_F32:
    case MW_OP_MUL_F32:
    case MW_OP_DIV_F32:
    case MW_OP_CMP_RAW:
    case MW_OP_ADD_DYN:
    case MW_OP_SUB_DYN:
    case MW_OP_MUL_DYN:
    case MW_OP_DIV_DYN:
    case MW_OP_MOD_DYN:
    case MW_OP_EQ_DYN:
    case MW_OP_LIST_GET:
    case MW_OP_TYPED_ARRAY_GET:
    case MW_OP_MAP_GET:
    case MW_OP_IS_TYPE:
      rs_set(out_use, b);
      rs_set(out_use, c);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_FMA_F32:
      rs_set(out_use, a);
      rs_set(out_use, b);
      rs_set(out_use, c);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_JMP_EQ_I32:
    case MW_OP_JMP_NE_I32:
    case MW_OP_JMP_LT_I32:
    case MW_OP_JMP_LE_I32:
    case MW_OP_JMP_LT_U32:
    case MW_OP_JMP_LE_U32:
    case MW_OP_JMP_LT_F32:
    case MW_OP_JMP_NLT_F32:
    case MW_OP_JMP_NLE_F32:
    case MW_OP_JMP_EQ_DYN:
    case MW_OP_JMP_NEQ_DYN:
    case MW_OP_JMP_NLT_DYN:
    case MW_OP_JMP_NLE_DYN:
    case MW_OP_SET_FIELD_OBJ:
    case MW_OP_LIST_ADD:
      rs_set(out_use, a);
      rs_set(out_use, b);
      break;

    case MW_OP_FOR_I32_INC:
    case MW_OP_FOR_INT31_INC:
      rs_set(out_use, a);
      rs_set(out_use, a + 1u);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_FOR_I32_STEP:
      rs_set(out_use, a);
      rs_set(out_use, a + 1u);
      rs_set(out_use, a + 2u);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_FOR_NUM_PREP:
      rs_set(out_use, a);
      rs_set(out_use, a + 1u);
      break;

    case MW_OP_FOR_RANGE_ITER:
      rs_set(out_use, a);
      rs_set(out_use, a + 1u);
      rs_set(out_must_def, a + 1u);
      rs_set(out_must_def, a + 2u);
      rs_set(out_may_def, a + 1u);
      rs_set(out_may_def, a + 2u);
      break;

    case MW_OP_CALL_0:
      rs_set(out_use, a);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_CALL_1:
      rs_set(out_use, a);
      rs_set(out_use, a + 1u);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_CALL_N: {
      uint32_t arity = aux & 0xFFu;
      rs_set_range(out_use, a, arity + 1u, max_regs);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;
    }

    case MW_OP_CALL_SUPER:
    case MW_OP_CALL_CTOR:
      rs_set_range(out_use, a, (uint32_t)max_regs - a, max_regs);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_CALL_DIRECT:
      rs_set_range(out_use, a, (uint32_t)max_regs - a, max_regs);
      if (b != 0xFFu) {
        rs_set(out_must_def, b);
        if (b < num_raw) {
          rs_set_range(out_may_def, b, (uint32_t)num_raw - b, num_raw);
        } else {
          rs_set(out_may_def, b);
        }
      }
      break;

    case MW_OP_CALL_DIRECT_MIXED: {
      uint32_t p_raw = (aux >> 24u) & 0xFFu;
      uint32_t raw_src = (aux >> 16u) & 0xFFu;
      uint32_t p_ref = (aux >> 8u) & 0xFFu;
      uint32_t ref_src = aux & 0xFFu;
      rs_set_range(out_use, raw_src, p_raw, num_raw);
      rs_set_range(out_use, ref_src, p_ref, max_regs);
      if (b != 0xFFu) {
        rs_set(out_must_def, b);
        if (b < num_raw) {
          rs_set_range(out_may_def, b, (uint32_t)num_raw - b, num_raw);
        } else {
          rs_set(out_may_def, b);
        }
      }
      break;
    }

    case MW_OP_CALL_CTOR_TYPED:
      rs_set_range(out_use, 0u, num_raw, num_raw);
      rs_set_range(out_use, a, (uint32_t)max_regs - a, max_regs);
      if (b != 0xFFu) {
        rs_set(out_must_def, b);
        rs_set(out_may_def, b);
      }
      break;

    case MW_OP_CALL_CLOSURE:
      rs_set_range(out_use, a, (uint32_t)max_regs - a, max_regs);
      if (c != 0xFFu) {
        rs_set(out_must_def, c);
        rs_set(out_may_def, c);
      }
      break;

    case MW_OP_TAIL_CALL:
      rs_set(out_use, a);
      break;

    case MW_OP_TAIL_CALL_DIRECT:
      rs_set_range(out_use, a, (uint32_t)max_regs - a, max_regs);
      break;

    case MW_OP_FASTCALL: {
      uint32_t part_end = (b < num_raw) ? (uint32_t)num_raw : (uint32_t)max_regs;
      rs_set_range(out_use, b, 4u, part_end);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;
    }

    case MW_OP_GET_FIELD_THIS:
      rs_set(out_use, c);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_SET_FIELD_THIS:
      rs_set(out_use, a);
      rs_set(out_use, c);
      break;

    case MW_OP_CLOSE_UPVALS:
      rs_or_eq(out_use, captured);
      break;

    case MW_OP_LIST_NEW:
    case MW_OP_STR_INTERP:
      rs_set_range(out_use, b, c, max_regs);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_LIST_SET:
    case MW_OP_TYPED_ARRAY_SET:
    case MW_OP_MAP_SET:
      rs_set(out_use, a);
      rs_set(out_use, b);
      rs_set(out_use, c);
      break;

    case MW_OP_STRUCT_COPY:
      rs_set_range(out_use, b, c, num_raw);
      rs_set_range(out_must_def, a, c, num_raw);
      rs_set_range(out_may_def, a, c, num_raw);
      break;

    case MW_OP_STRUCT_LOAD:
      rs_set(out_use, b);
      rs_set(out_use, b + 1u);
      rs_set_range(out_must_def, a, c, num_raw);
      rs_set_range(out_may_def, a, c, num_raw);
      break;

    case MW_OP_STRUCT_STORE:
      rs_set(out_use, a);
      rs_set(out_use, b);
      rs_set(out_use, b + 1u);
      rs_set_range(out_use, a, c, max_regs);
      rs_set_range(out_use, b, c, max_regs);
      break;

    case MW_OP_GUARD_NUM: {
      uint32_t slots = ((c & 0x80u) != 0u) ? ((c & 0x7Fu) + 1u) : 1u;
      rs_set(out_use, b);
      rs_set_range(out_must_def, a, slots, num_raw);
      rs_set_range(out_may_def, a, slots, num_raw);
      break;
    }

    case MW_OP_BOX_RAW: {
      uint32_t slots = ((c & 0x80u) != 0u) ? ((c & 0x7Fu) + 1u) : 1u;
      rs_set_range(out_use, b, slots, num_raw);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;
    }

    case MW_OP_RANGE_NEW:
      rs_set(out_use, b);
      rs_set(out_use, b + 1u);
      rs_set(out_must_def, a);
      rs_set(out_may_def, a);
      break;

    case MW_OP_META_DEF:
      if (c == 0u) {
        if (b != 0xFFu) { rs_set(out_use, b); }
        rs_set(out_must_def, a);
        rs_set(out_may_def, a);
      } else if (c == 1u) {
        rs_set(out_use, a);
      } else if (c == 2u || c == 3u) {
        rs_set(out_must_def, a);
        rs_set(out_may_def, a);
      } else if (c == 4u) {
        rs_set(out_use, b);
        rs_set(out_must_def, a);
        rs_set(out_may_def, a);
      }
      break;

    default:
      break;
  }

  /* Captured locals are observable across calls, returns, and close_upvals */
  if (!rs_is_empty(captured) && (opt_may_invoke_user(op) || opt_is_terminator(insn))) {
    rs_or_eq(out_use, captured);
  }
}

/* ===========================================================================
 * CFG & Backward Liveness Analysis
 * =========================================================================== */

typedef struct {
  uint32_t first_idx;
  uint32_t last_idx;
  int32_t  succ[2];
  MwRegSet use;
  MwRegSet def;
  MwRegSet live_in;
  MwRegSet live_out;
} MwBasicBlock;

typedef struct {
  uint32_t     *insn_pc;       /* [n_insns] word PC of each instruction */
  int32_t      *pc_to_idx;     /* [n_words] instruction index or -1 for AUX */
  int32_t      *idx_to_block;  /* [n_insns] owning basic block */
  MwBasicBlock *blocks;        /* [n_blocks] */
  MwRegSet     *insn_live_out; /* [n_insns] registers live immediately AFTER insn */
  uint32_t      n_insns;
  uint32_t      n_blocks;
  uint32_t      cap_words;
} MwCfg;

static void cfg_free(MwCfg *cfg) {
  free(cfg->insn_pc);
  free(cfg->pc_to_idx);
  free(cfg->idx_to_block);
  free(cfg->blocks);
  free(cfg->insn_live_out);
  memset(cfg, 0, sizeof(*cfg));
}

static bool cfg_alloc(MwCfg *cfg, uint32_t max_words) {
  memset(cfg, 0, sizeof(*cfg));
  cfg->cap_words = max_words;
  cfg->insn_pc = (uint32_t *)malloc(max_words * sizeof(uint32_t));
  cfg->pc_to_idx = (int32_t *)malloc(max_words * sizeof(int32_t));
  cfg->idx_to_block = (int32_t *)malloc(max_words * sizeof(int32_t));
  cfg->blocks = (MwBasicBlock *)malloc(max_words * sizeof(MwBasicBlock));
  cfg->insn_live_out = (MwRegSet *)malloc(max_words * sizeof(MwRegSet));
  if (cfg->insn_pc == NULL || cfg->pc_to_idx == NULL || cfg->idx_to_block == NULL ||
      cfg->blocks == NULL || cfg->insn_live_out == NULL) {
    cfg_free(cfg);
    return false;
  }
  return true;
}

static void cfg_build_and_analyze(MwCfg *cfg, const uint32_t *code, uint32_t n,
                                  uint16_t entry_unchecked, uint8_t num_raw, uint8_t max_regs,
                                  const MwRegSet *captured, uint8_t *is_leader_scratch) {
  /* 1. Decode instruction boundaries */
  for (uint32_t i = 0u; i < n; i++) {
    cfg->pc_to_idx[i] = -1;
    is_leader_scratch[i] = 0u;
  }
  uint32_t ni = 0u;
  uint32_t pc = 0u;
  while (pc < n) {
    MwOpcode op = (MwOpcode)MW_INSN_OP(code[pc]);
    uint32_t len = opt_has_aux(op) ? 2u : 1u;
    if (pc + len > n) {
      break;
    }
    cfg->pc_to_idx[pc] = (int32_t)ni;
    cfg->insn_pc[ni++] = pc;
    pc += len;
  }
  cfg->n_insns = ni;
  cfg->n_blocks = 0u;
  if (ni == 0u) {
    return;
  }

  /* 2. Mark basic block leaders (by instruction index) */
  is_leader_scratch[0] = 1u;
  if (entry_unchecked < n && cfg->pc_to_idx[entry_unchecked] >= 0) {
    is_leader_scratch[cfg->pc_to_idx[entry_unchecked]] = 1u;
  }

  for (uint32_t idx = 0u; idx < ni; idx++) {
    uint32_t ipc = cfg->insn_pc[idx];
    uint32_t insn = code[ipc];
    MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
    int32_t tgt = 0;

    if (opt_get_jump_target(insn, ipc, &tgt)) {
      if (tgt >= 0 && (uint32_t)tgt < n && cfg->pc_to_idx[tgt] >= 0) {
        is_leader_scratch[cfg->pc_to_idx[tgt]] = 1u;
      }
      if (idx + 1u < ni) {
        is_leader_scratch[idx + 1u] = 1u;
      }
    } else if (op == MW_OP_LOAD_BOOL && MW_INSN_C(insn) != 0u) {
      if (idx + 1u < ni) {
        is_leader_scratch[idx + 1u] = 1u;
      }
      if (ipc + 2u < n && cfg->pc_to_idx[ipc + 2u] >= 0) {
        is_leader_scratch[cfg->pc_to_idx[ipc + 2u]] = 1u;
      }
    } else if (opt_is_terminator(insn)) {
      if (idx + 1u < ni) {
        is_leader_scratch[idx + 1u] = 1u;
      }
    }
  }

  /* 3. Create basic blocks */
  uint32_t nb = 0u;
  for (uint32_t idx = 0u; idx < ni; idx++) {
    if (is_leader_scratch[idx] != 0u) {
      if (nb > 0u) {
        cfg->blocks[nb - 1u].last_idx = idx - 1u;
      }
      MwBasicBlock *bb = &cfg->blocks[nb];
      bb->first_idx = idx;
      bb->last_idx = idx;
      bb->succ[0] = -1;
      bb->succ[1] = -1;
      rs_clear(&bb->use);
      rs_clear(&bb->def);
      rs_clear(&bb->live_in);
      rs_clear(&bb->live_out);
      nb++;
    }
    cfg->idx_to_block[idx] = (int32_t)(nb - 1u);
  }
  cfg->blocks[nb - 1u].last_idx = ni - 1u;
  cfg->n_blocks = nb;

  /* 4. Wire CFG successor edges & compute block USE/DEF */
  for (uint32_t bi = 0u; bi < nb; bi++) {
    MwBasicBlock *bb = &cfg->blocks[bi];
    for (uint32_t idx = bb->first_idx; idx <= bb->last_idx; idx++) {
      uint32_t ipc = cfg->insn_pc[idx];
      uint32_t insn = code[ipc];
      uint32_t aux = opt_has_aux((MwOpcode)MW_INSN_OP(insn)) ? code[ipc + 1u] : 0u;
      MwRegSet u, md, mayd;
      opt_insn_effects(insn, aux, num_raw, max_regs, captured, &u, &md, &mayd);
      /* Upward-exposed uses: u & ~bb->def */
      for (int w = 0; w < 4; w++) {
        bb->use.w[w] |= (u.w[w] & ~bb->def.w[w]);
        bb->def.w[w] |= md.w[w];
      }
    }

    uint32_t lpc = cfg->insn_pc[bb->last_idx];
    uint32_t linsn = code[lpc];
    MwOpcode lop = (MwOpcode)MW_INSN_OP(linsn);
    int32_t tgt = 0;
    if (lop == MW_OP_JMP) {
      if (opt_get_jump_target(linsn, lpc, &tgt) && tgt >= 0 && (uint32_t)tgt < n &&
          cfg->pc_to_idx[tgt] >= 0) {
        bb->succ[0] = cfg->idx_to_block[cfg->pc_to_idx[tgt]];
      }
    } else if (lop == MW_OP_LOAD_BOOL && MW_INSN_C(linsn) != 0u) {
      if (lpc + 2u < n && cfg->pc_to_idx[lpc + 2u] >= 0) {
        bb->succ[0] = cfg->idx_to_block[cfg->pc_to_idx[lpc + 2u]];
      }
    } else if (opt_is_terminator(linsn)) {
      /* No successors */
    } else if (opt_get_jump_target(linsn, lpc, &tgt)) {
      /* Conditional branch: fallthrough + jump target */
      if (bb->last_idx + 1u < ni) {
        bb->succ[0] = cfg->idx_to_block[bb->last_idx + 1u];
      }
      if (tgt >= 0 && (uint32_t)tgt < n && cfg->pc_to_idx[tgt] >= 0) {
        bb->succ[1] = cfg->idx_to_block[cfg->pc_to_idx[tgt]];
      }
    } else {
      /* Fallthrough */
      if (bb->last_idx + 1u < ni) {
        bb->succ[0] = cfg->idx_to_block[bb->last_idx + 1u];
      }
    }
  }

  /* 5. Iterative backward liveness fixed point */
  bool changed = true;
  while (changed) {
    changed = false;
    for (uint32_t bi = nb; bi-- > 0u;) {
      MwBasicBlock *bb = &cfg->blocks[bi];
      MwRegSet new_out;
      rs_clear(&new_out);
      if (bb->succ[0] >= 0) {
        (void)rs_or_eq(&new_out, &cfg->blocks[bb->succ[0]].live_in);
      }
      if (bb->succ[1] >= 0) {
        (void)rs_or_eq(&new_out, &cfg->blocks[bb->succ[1]].live_in);
      }
      bb->live_out = new_out;
      MwRegSet new_in = rs_union_diff(&bb->use, &new_out, &bb->def);
      if (!rs_eq(&new_in, &bb->live_in)) {
        bb->live_in = new_in;
        changed = true;
      }
    }
  }

  /* 6. Per-instruction live_out sets */
  for (uint32_t bi = 0u; bi < nb; bi++) {
    const MwBasicBlock *bb = &cfg->blocks[bi];
    MwRegSet live = bb->live_out;
    for (uint32_t idx = bb->last_idx + 1u; idx-- > bb->first_idx;) {
      cfg->insn_live_out[idx] = live;
      uint32_t ipc = cfg->insn_pc[idx];
      uint32_t insn = code[ipc];
      uint32_t aux = opt_has_aux((MwOpcode)MW_INSN_OP(insn)) ? code[ipc + 1u] : 0u;
      MwRegSet u, md, mayd;
      opt_insn_effects(insn, aux, num_raw, max_regs, captured, &u, &md, &mayd);
      live = rs_union_diff(&u, &live, &md);
    }
  }
}

/* ===========================================================================
 * Pass A: Local Constant Propagation, Constant Folding & Algebraic Simplify
 * =========================================================================== */

typedef enum {
  KV_NONE = 0,
  KV_RAW_BITS,
  KV_INT31
} MwKnownKind;

typedef struct {
  MwKnownKind kind;
  uint32_t    u32;
  int32_t     i32;
} MwKnownVal;

static bool u32_is_pow2(uint32_t v, uint32_t *out_shift) {
  if (v <= 1u || (v & (v - 1u)) != 0u) {
    return false;
  }
  uint32_t sh = 0u;
  while ((v & 1u) == 0u) {
    v >>= 1u;
    sh++;
  }
  *out_shift = sh;
  return true;
}

static bool pass_const_prop_and_algebraic(uint32_t *code, const MwCfg *cfg,
                                          uint8_t num_raw, uint8_t max_regs,
                                          const MwRegSet *captured, int opt_level,
                                          MwTargetArch target, MwOptStats *st) {
  MW_UNUSED(target);
  bool changed = false;
  MwKnownVal kv[256];

  for (uint32_t bi = 0u; bi < cfg->n_blocks; bi++) {
    const MwBasicBlock *bb = &cfg->blocks[bi];
    memset(kv, 0, sizeof(kv));

    for (uint32_t idx = bb->first_idx; idx <= bb->last_idx; idx++) {
      uint32_t ipc = cfg->insn_pc[idx];
      uint32_t insn = code[ipc];
      MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
      bool has_aux = opt_has_aux(op);
      uint32_t aux = has_aux ? code[ipc + 1u] : 0u;
      uint8_t a = (uint8_t)MW_INSN_A(insn);
      uint8_t b = (uint8_t)MW_INSN_B(insn);
      uint8_t c = (uint8_t)MW_INSN_C(insn);

      /* Track constant definitions and fold / simplify */
      if (op == MW_OP_LOAD_I32_IMM) {
        int32_t sd = MW_INSN_SD(insn);
        kv[a].kind = KV_RAW_BITS;
        kv[a].u32 = (uint32_t)sd;
        kv[a].i32 = sd;
        continue;
      }
      if (op == MW_OP_LOAD_RAW_AUX) {
        int32_t s = (int32_t)aux;
        if (s >= -32768 && s <= 32767) {
          /* Shrink 2-word LOAD_RAW_AUX to 1-word LOAD_I32_IMM + NOP */
          code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)s);
          code[ipc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
          st->const_folded++;
          changed = true;
        }
        kv[a].kind = KV_RAW_BITS;
        kv[a].u32 = aux;
        kv[a].i32 = s;
        continue;
      }
      if (op == MW_OP_LOAD_INT31) {
        int32_t sd = MW_INSN_SD(insn);
        kv[a].kind = KV_INT31;
        kv[a].i32 = sd;
        kv[a].u32 = (uint32_t)sd;
        continue;
      }
      if (op == MW_OP_MOV) {
        if (a == b) {
          code[ipc] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
          st->mov_elided++;
          changed = true;
          continue;
        }
        MwKnownVal src_kv = kv[b];
        kv[a] = src_kv;
        continue;
      }

      /* Integer & bitwise ALU folding + algebraic simplification */
      if (op == MW_OP_ADD_I32 || op == MW_OP_SUB_I32 || op == MW_OP_MUL_I32 ||
          op == MW_OP_BIT_AND || op == MW_OP_BIT_OR || op == MW_OP_BIT_XOR ||
          op == MW_OP_BIT_SHL || op == MW_OP_BIT_SHR) {
        bool kb = (kv[b].kind == KV_RAW_BITS);
        bool kc = (kv[c].kind == KV_RAW_BITS);
        if (kb && kc) {
          uint32_t res = 0u;
          switch (op) {
            case MW_OP_ADD_I32: res = kv[b].u32 + kv[c].u32; break;
            case MW_OP_SUB_I32: res = kv[b].u32 - kv[c].u32; break;
            case MW_OP_MUL_I32: res = kv[b].u32 * kv[c].u32; break;
            case MW_OP_BIT_AND: res = kv[b].u32 & kv[c].u32; break;
            case MW_OP_BIT_OR:  res = kv[b].u32 | kv[c].u32; break;
            case MW_OP_BIT_XOR: res = kv[b].u32 ^ kv[c].u32; break;
            case MW_OP_BIT_SHL: res = kv[b].u32 << (kv[c].u32 & 31u); break;
            case MW_OP_BIT_SHR: res = kv[b].u32 >> (kv[c].u32 & 31u); break;
            default: break;
          }
          int32_t sres = (int32_t)res;
          if (sres >= -32768 && sres <= 32767) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)sres);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = res;
          kv[a].i32 = sres;
          continue;
        }

        /* Algebraic identities & strength reduction */
        if (op == MW_OP_ADD_I32) {
          if (kc && kv[c].u32 == 0u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
          if (kb && kv[b].u32 == 0u) {
            code[ipc] = (a == c) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[c];
            continue;
          }
          if (kc && kv[c].i32 >= -128 && kv[c].i32 <= 127) {
            code[ipc] = mw_enc_absc(MW_OP_ADD_I32_IMM, a, b, (int8_t)kv[c].i32);
            st->imm_fused++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
          if (kb && kv[b].i32 >= -128 && kv[b].i32 <= 127) {
            code[ipc] = mw_enc_absc(MW_OP_ADD_I32_IMM, a, c, (int8_t)kv[b].i32);
            st->imm_fused++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
        } else if (op == MW_OP_SUB_I32) {
          if (kc && kv[c].u32 == 0u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
          if (b == c) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, 0);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_RAW_BITS;
            kv[a].u32 = 0u;
            kv[a].i32 = 0;
            continue;
          }
          if (kb && kv[b].u32 == 0u) {
            code[ipc] = mw_enc_abc(MW_OP_NEG_I32, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
          if (kc) {
            int32_t neg_c = (int32_t)(0u - kv[c].u32);
            if (neg_c >= -128 && neg_c <= 127) {
              code[ipc] = mw_enc_absc(MW_OP_ADD_I32_IMM, a, b, (int8_t)neg_c);
              st->imm_fused++;
              changed = true;
              kv[a].kind = KV_NONE;
              continue;
            }
          }
        } else if (op == MW_OP_MUL_I32) {
          uint32_t sh = 0u;
          if ((kc && kv[c].u32 == 0u) || (kb && kv[b].u32 == 0u)) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, 0);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_RAW_BITS;
            kv[a].u32 = 0u;
            kv[a].i32 = 0;
            continue;
          }
          if (kc && kv[c].u32 == 1u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
          if (kb && kv[b].u32 == 1u) {
            code[ipc] = (a == c) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[c];
            continue;
          }
          if (kc && kv[c].u32 == 0xFFFFFFFFu) {
            code[ipc] = mw_enc_abc(MW_OP_NEG_I32, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
          if (kb && kv[b].u32 == 0xFFFFFFFFu) {
            code[ipc] = mw_enc_abc(MW_OP_NEG_I32, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
          if (kc && u32_is_pow2(kv[c].u32, &sh)) {
            code[ipc] = mw_enc_abc(MW_OP_BIT_SHIFT_IMM, a, b, (uint8_t)sh);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
          if (kb && u32_is_pow2(kv[b].u32, &sh)) {
            code[ipc] = mw_enc_abc(MW_OP_BIT_SHIFT_IMM, a, c, (uint8_t)sh);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
        } else if (op == MW_OP_BIT_OR) {
          if (kc && kv[c].u32 == 0u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
          if (kb && kv[b].u32 == 0u) {
            code[ipc] = (a == c) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[c];
            continue;
          }
          if ((kc && kv[c].u32 == 0xFFFFFFFFu) || (kb && kv[b].u32 == 0xFFFFFFFFu)) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, -1);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_RAW_BITS;
            kv[a].u32 = 0xFFFFFFFFu;
            kv[a].i32 = -1;
            continue;
          }
          if (b == c) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
        } else if (op == MW_OP_BIT_XOR) {
          if (kc && kv[c].u32 == 0u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
          if (kb && kv[b].u32 == 0u) {
            code[ipc] = (a == c) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[c];
            continue;
          }
          if (b == c) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, 0);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_RAW_BITS;
            kv[a].u32 = 0u;
            kv[a].i32 = 0;
            continue;
          }
          if (kc && kv[c].u32 == 0xFFFFFFFFu) {
            code[ipc] = mw_enc_abc(MW_OP_CONV_RAW, a, b, MW_CONV_BIT_NOT);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
          if (kb && kv[b].u32 == 0xFFFFFFFFu) {
            code[ipc] = mw_enc_abc(MW_OP_CONV_RAW, a, c, MW_CONV_BIT_NOT);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_NONE;
            continue;
          }
        } else if (op == MW_OP_BIT_AND) {
          if ((kc && kv[c].u32 == 0u) || (kb && kv[b].u32 == 0u)) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, 0);
            st->alg_simplified++;
            changed = true;
            kv[a].kind = KV_RAW_BITS;
            kv[a].u32 = 0u;
            kv[a].i32 = 0;
            continue;
          }
          if (kc && kv[c].u32 == 0xFFFFFFFFu) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
          if (kb && kv[b].u32 == 0xFFFFFFFFu) {
            code[ipc] = (a == c) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, c, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[c];
            continue;
          }
          if (b == c) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            st->alg_simplified++;
            changed = true;
            kv[a] = kv[b];
            continue;
          }
        } else if (op == MW_OP_BIT_SHL && kc) {
          uint32_t sh = kv[c].u32 & 31u;
          if (sh == 0u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            kv[a] = kv[b];
          } else {
            code[ipc] = mw_enc_abc(MW_OP_BIT_SHIFT_IMM, a, b, (uint8_t)sh);
            kv[a].kind = KV_NONE;
          }
          st->alg_simplified++;
          changed = true;
          continue;
        } else if (op == MW_OP_BIT_SHR && kc) {
          uint32_t sh = kv[c].u32 & 31u;
          if (sh == 0u) {
            code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
            kv[a] = kv[b];
          } else {
            code[ipc] = mw_enc_abc(MW_OP_BIT_SHIFT_IMM, a, b, (uint8_t)((1u << 5u) | sh));
            kv[a].kind = KV_NONE;
          }
          st->alg_simplified++;
          changed = true;
          continue;
        }

        kv[a].kind = KV_NONE;
        continue;
      }

      if (op == MW_OP_DIV_I32 || op == MW_OP_MOD_I32) {
        if (kv[b].kind == KV_RAW_BITS && kv[c].kind == KV_RAW_BITS && kv[c].i32 != 0) {
          int32_t vb = kv[b].i32;
          int32_t vc = kv[c].i32;
          int32_t res = 0;
          if (vb == INT32_MIN && vc == -1) {
            res = (op == MW_OP_DIV_I32) ? INT32_MIN : 0;
          } else {
            res = (op == MW_OP_DIV_I32) ? (vb / vc) : (vb % vc);
          }
          if (res >= -32768 && res <= 32767) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)res);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].i32 = res;
          kv[a].u32 = (uint32_t)res;
          continue;
        }
        kv[a].kind = KV_NONE;
        continue;
      }

      if (op == MW_OP_ADD_I32_IMM) {
        int32_t sc = MW_INSN_SC(insn);
        if (kv[b].kind == KV_RAW_BITS) {
          uint32_t res = kv[b].u32 + (uint32_t)sc;
          int32_t sres = (int32_t)res;
          if (sres >= -32768 && sres <= 32767) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)sres);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = res;
          kv[a].i32 = sres;
          continue;
        }
        if (sc == 0) {
          code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
          st->alg_simplified++;
          changed = true;
          kv[a] = kv[b];
          continue;
        }
        kv[a].kind = KV_NONE;
        continue;
      }

      if (op == MW_OP_NEG_I32) {
        if (kv[b].kind == KV_RAW_BITS) {
          uint32_t res = 0u - kv[b].u32;
          int32_t sres = (int32_t)res;
          if (sres >= -32768 && sres <= 32767) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)sres);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = res;
          kv[a].i32 = sres;
          continue;
        }
        kv[a].kind = KV_NONE;
        continue;
      }

      if (op == MW_OP_BIT_SHIFT_IMM) {
        uint32_t mode = (uint32_t)c >> 5u;
        uint32_t sh = (uint32_t)c & 31u;
        if (kv[b].kind == KV_RAW_BITS) {
          uint32_t v = kv[b].u32;
          uint32_t res = 0u;
          if (mode == 0u) {
            res = v << sh;
          } else if (mode == 1u) {
            res = v >> sh;
          } else if (mode == 2u) {
            uint32_t sign = (v & 0x80000000u) != 0u ? (sh == 0u ? 0u : (~0u << (32u - sh))) : 0u;
            res = (v >> sh) | sign;
          } else {
            res = (sh == 0u) ? v : ((v >> sh) | (v << (32u - sh)));
          }
          int32_t sres = (int32_t)res;
          if (sres >= -32768 && sres <= 32767) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)sres);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = res;
          kv[a].i32 = sres;
          continue;
        }
        if (sh == 0u) {
          code[ipc] = (a == b) ? mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u) : mw_enc_abc(MW_OP_MOV, a, b, 0u);
          st->alg_simplified++;
          changed = true;
          kv[a] = kv[b];
          continue;
        }
        kv[a].kind = KV_NONE;
        continue;
      }

      if (op == MW_OP_CMP_RAW && kv[b].kind == KV_RAW_BITS && kv[c].kind == KV_RAW_BITS) {
        bool res = false;
        float fb = 0.0f, fc = 0.0f;
        memcpy(&fb, &kv[b].u32, 4u);
        memcpy(&fc, &kv[c].u32, 4u);
        bool known_cmp = true;
        switch (aux) {
          case MW_CMP_EQ_I32: res = (kv[b].i32 == kv[c].i32); break;
          case MW_CMP_NE_I32: res = (kv[b].i32 != kv[c].i32); break;
          case MW_CMP_LT_I32: res = (kv[b].i32 < kv[c].i32); break;
          case MW_CMP_LE_I32: res = (kv[b].i32 <= kv[c].i32); break;
          case MW_CMP_LT_U32: res = (kv[b].u32 < kv[c].u32); break;
          case MW_CMP_LE_U32: res = (kv[b].u32 <= kv[c].u32); break;
          case MW_CMP_EQ_F32: res = (fb == fc); break;
          case MW_CMP_LT_F32: res = (fb < fc); break;
          case MW_CMP_LE_F32: res = (fb <= fc); break;
          default: known_cmp = false; break;
        }
        if (known_cmp) {
          int16_t rv = res ? 1 : 0;
          code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, rv);
          code[ipc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
          st->const_folded++;
          changed = true;
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = (uint32_t)(int32_t)rv;
          kv[a].i32 = (int32_t)rv;
          continue;
        }
      }

      if ((op == MW_OP_ADD_F32 || op == MW_OP_SUB_F32 || op == MW_OP_MUL_F32 || op == MW_OP_DIV_F32) &&
          kv[b].kind == KV_RAW_BITS && kv[c].kind == KV_RAW_BITS) {
        float fb = 0.0f, fc = 0.0f;
        memcpy(&fb, &kv[b].u32, 4u);
        memcpy(&fc, &kv[c].u32, 4u);
        if (op != MW_OP_DIV_F32 || (fc != 0.0f && !isnan(fb) && !isnan(fc))) {
          float fr = 0.0f;
          if (op == MW_OP_ADD_F32)      { fr = fb + fc; }
          else if (op == MW_OP_SUB_F32) { fr = fb - fc; }
          else if (op == MW_OP_MUL_F32) { fr = fb * fc; }
          else                          { fr = fb / fc; }
          uint32_t ru = 0u;
          memcpy(&ru, &fr, 4u);
          if (ru == 0u) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, 0);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = ru;
          kv[a].i32 = (int32_t)ru;
          continue;
        }
      }

      if (op == MW_OP_CONV_RAW && kv[b].kind == KV_RAW_BITS) {
        bool folded = false;
        uint32_t ru = 0u;
        float fb = 0.0f;
        memcpy(&fb, &kv[b].u32, 4u);
        if (c == MW_CONV_BIT_NOT) {
          ru = ~kv[b].u32;
          folded = true;
        } else if (c == MW_CONV_BOOL_NOT) {
          ru = (kv[b].u32 == 0u) ? 1u : 0u;
          folded = true;
        } else if (c == MW_CONV_I32_F32) {
          float fr = (float)kv[b].i32;
          memcpy(&ru, &fr, 4u);
          folded = true;
        } else if (c == MW_CONV_U32_F32) {
          float fr = (float)kv[b].u32;
          memcpy(&ru, &fr, 4u);
          folded = true;
        } else if (c == MW_CONV_NEG_F32) {
          ru = kv[b].u32 ^ 0x80000000u;
          folded = true;
        } else if (c == MW_CONV_ABS_F32) {
          ru = kv[b].u32 & 0x7FFFFFFFu;
          folded = true;
        } else if (c == MW_CONV_SQRT_F32 && fb >= 0.0f && !isnan(fb)) {
          float fr = sqrtf(fb);
          memcpy(&ru, &fr, 4u);
          folded = true;
        }
        if (folded) {
          int32_t sr = (int32_t)ru;
          if (sr >= -32768 && sr <= 32767) {
            code[ipc] = mw_enc_asd(MW_OP_LOAD_I32_IMM, a, (int16_t)sr);
            st->const_folded++;
            changed = true;
          }
          kv[a].kind = KV_RAW_BITS;
          kv[a].u32 = ru;
          kv[a].i32 = sr;
          continue;
        }
      }

      /* Dynamic immediate folding: ADD_DYN a, b, c where c is known int31 in [-128, 127] */
      if (op == MW_OP_ADD_DYN && kv[c].kind == KV_INT31 &&
          kv[c].i32 >= -128 && kv[c].i32 <= 127) {
        code[ipc] = mw_enc_absc(MW_OP_ADD_DYN_K, a, b, (int8_t)kv[c].i32);
        st->imm_fused++;
        changed = true;
        /* ADD_DYN_K can invoke user code; fall through to invalidation below */
      }

      /* Immediate-branch folding (for ARM/Xtensa/RISC-V branch-prediction friendliness) */
      if (opt_level >= 1 && op == MW_OP_JMP_LT_I32) {
        int8_t sc = (int8_t)MW_INSN_SC(insn);
        if (kv[b].kind == KV_RAW_BITS && kv[b].i32 >= -128 && kv[b].i32 <= 127) {
          code[ipc] = mw_enc_asbsc(MW_OP_JMP_LT_I32_IMM, a, (int8_t)kv[b].i32, sc);
          st->cmp_jmp_fused++;
          changed = true;
        } else if (kv[a].kind == KV_RAW_BITS && kv[a].i32 >= -129 && kv[a].i32 <= 126) {
          /* k < b  <=>  b >= k + 1 */
          code[ipc] = mw_enc_asbsc(MW_OP_JMP_GE_I32_IMM, b, (int8_t)(kv[a].i32 + 1), sc);
          st->cmp_jmp_fused++;
          changed = true;
        }
      } else if (opt_level >= 1 && op == MW_OP_JMP_LE_I32) {
        int8_t sc = (int8_t)MW_INSN_SC(insn);
        if (kv[b].kind == KV_RAW_BITS && kv[b].i32 >= -129 && kv[b].i32 <= 126) {
          /* a <= k  <=>  a < k + 1 */
          code[ipc] = mw_enc_asbsc(MW_OP_JMP_LT_I32_IMM, a, (int8_t)(kv[b].i32 + 1), sc);
          st->cmp_jmp_fused++;
          changed = true;
        } else if (kv[a].kind == KV_RAW_BITS && kv[a].i32 >= -128 && kv[a].i32 <= 127) {
          /* k <= b  <=>  b >= k */
          code[ipc] = mw_enc_asbsc(MW_OP_JMP_GE_I32_IMM, b, (int8_t)kv[a].i32, sc);
          st->cmp_jmp_fused++;
          changed = true;
        }
      }

      /* Invalidate any registers that this instruction may define (plus captured regs on calls) */
      MwRegSet u, md, mayd;
      opt_insn_effects(code[ipc], has_aux ? code[ipc + 1u] : 0u,
                       num_raw, max_regs, captured, &u, &md, &mayd);
      if (opt_may_invoke_user((MwOpcode)MW_INSN_OP(code[ipc]))) {
        rs_or_eq(&mayd, captured);
      }
      for (uint32_t r = 0u; r < max_regs; r++) {
        if (rs_has(&mayd, r)) {
          kv[r].kind = KV_NONE;
        }
      }
    }
  }
  return changed;
}

/* ===========================================================================
 * Pass B: Local Copy Propagation & Local GVN (within each basic block)
 * =========================================================================== */

#define MW_GVN_CAP 64u

typedef struct {
  uint8_t  op;
  uint8_t  dst;
  uint16_t extra; /* subop / constant index / bool val */
  uint32_t arg1;
  uint32_t arg2;
  bool     arg1_is_reg;
  bool     arg2_is_reg;
} MwGvnEntry;

static bool gvn_extract(uint32_t insn, uint32_t aux, MwGvnEntry *e) {
  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  memset(e, 0, sizeof(*e));
  e->op = (uint8_t)op;
  e->dst = (uint8_t)MW_INSN_A(insn);

  switch (op) {
    case MW_OP_LOAD_I32_IMM:
    case MW_OP_LOAD_INT31:
    case MW_OP_LOAD_K:
      e->arg1 = MW_INSN_D(insn);
      return true;
    case MW_OP_LOAD_RAW_AUX:
      e->arg1 = aux;
      return true;
    case MW_OP_LOAD_BOOL:
      if (MW_INSN_C(insn) != 0u) { return false; }
      e->arg1 = (MW_INSN_B(insn) != 0u) ? 1u : 0u;
      return true;
    case MW_OP_ADD_I32:
    case MW_OP_MUL_I32:
    case MW_OP_BIT_AND:
    case MW_OP_BIT_OR:
    case MW_OP_BIT_XOR:
    case MW_OP_ADD_F32:
    case MW_OP_MUL_F32: {
      uint32_t r1 = MW_INSN_B(insn);
      uint32_t r2 = MW_INSN_C(insn);
      if (r1 > r2) { uint32_t tmp = r1; r1 = r2; r2 = tmp; }
      e->arg1 = r1;
      e->arg2 = r2;
      e->arg1_is_reg = true;
      e->arg2_is_reg = true;
      return true;
    }
    case MW_OP_SUB_I32:
    case MW_OP_BIT_SHL:
    case MW_OP_BIT_SHR:
    case MW_OP_SUB_F32:
    case MW_OP_DIV_F32:
      e->arg1 = MW_INSN_B(insn);
      e->arg2 = MW_INSN_C(insn);
      e->arg1_is_reg = true;
      e->arg2_is_reg = true;
      return true;
    case MW_OP_CMP_RAW:
      e->extra = (uint16_t)aux;
      e->arg1 = MW_INSN_B(insn);
      e->arg2 = MW_INSN_C(insn);
      e->arg1_is_reg = true;
      e->arg2_is_reg = true;
      return true;
    case MW_OP_ADD_I32_IMM:
    case MW_OP_BIT_SHIFT_IMM:
    case MW_OP_CONV_RAW:
      e->extra = (uint16_t)MW_INSN_C(insn);
      e->arg1 = MW_INSN_B(insn);
      e->arg1_is_reg = true;
      return true;
    case MW_OP_NEG_I32:
      e->arg1 = MW_INSN_B(insn);
      e->arg1_is_reg = true;
      return true;
    default:
      return false;
  }
}

static bool gvn_same_expr(const MwGvnEntry *a, const MwGvnEntry *b) {
  return a->op == b->op && a->extra == b->extra &&
         a->arg1 == b->arg1 && a->arg2 == b->arg2 &&
         a->arg1_is_reg == b->arg1_is_reg && a->arg2_is_reg == b->arg2_is_reg;
}

static uint32_t rewrite_reg_field(uint32_t insn, uint32_t shift, uint8_t new_reg) {
  return (insn & ~(0xFFu << shift)) | ((uint32_t)new_reg << shift);
}

static bool try_copy_prop_reg(uint32_t *io_insn, uint32_t shift, const int16_t *copy_of,
                              uint8_t num_raw, const MwRegSet *captured) {
  uint32_t r = (*io_insn >> shift) & 0xFFu;
  if (r < 256u && copy_of[r] >= 0 && !rs_has(captured, r)) {
    uint32_t src = (uint32_t)copy_of[r];
    if (!rs_has(captured, src) && ((src < num_raw) == (r < num_raw))) {
      *io_insn = rewrite_reg_field(*io_insn, shift, (uint8_t)src);
      return true;
    }
  }
  return false;
}

static bool pass_copy_prop_and_gvn(uint32_t *code, const MwCfg *cfg,
                                   uint8_t num_raw, uint8_t max_regs,
                                   const MwRegSet *captured, MwOptStats *st) {
  bool changed = false;
  int16_t copy_of[256];
  MwGvnEntry gvn[MW_GVN_CAP];

  for (uint32_t bi = 0u; bi < cfg->n_blocks; bi++) {
    const MwBasicBlock *bb = &cfg->blocks[bi];
    for (uint32_t r = 0u; r < 256u; r++) {
      copy_of[r] = -1;
    }
    uint32_t gvn_count = 0u;

    for (uint32_t idx = bb->first_idx; idx <= bb->last_idx; idx++) {
      uint32_t ipc = cfg->insn_pc[idx];
      uint32_t insn = code[ipc];
      MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
      bool has_aux = opt_has_aux(op);
      uint32_t aux = has_aux ? code[ipc + 1u] : 0u;

      /* 1. Copy propagation on pure read-only register operands (never range operands) */
      bool prop_hit = false;
      switch (op) {
        case MW_OP_MOV:
        case MW_OP_NOT_DYN:
        case MW_OP_ADD_I32_IMM:
        case MW_OP_NEG_I32:
        case MW_OP_BIT_SHIFT_IMM:
        case MW_OP_CONV_RAW:
        case MW_OP_ADD_DYN_K:
        case MW_OP_NEG_DYN:
        case MW_OP_GET_FIELD_OBJ:
          prop_hit = try_copy_prop_reg(&insn, 16u, copy_of, num_raw, captured);
          break;

        case MW_OP_ADD_I32:
        case MW_OP_SUB_I32:
        case MW_OP_MUL_I32:
        case MW_OP_DIV_I32:
        case MW_OP_MOD_I32:
        case MW_OP_BIT_AND:
        case MW_OP_BIT_OR:
        case MW_OP_BIT_XOR:
        case MW_OP_BIT_SHL:
        case MW_OP_BIT_SHR:
        case MW_OP_ADD_F32:
        case MW_OP_SUB_F32:
        case MW_OP_MUL_F32:
        case MW_OP_DIV_F32:
        case MW_OP_FMA_F32: /* Only B and C are read-only; A is in-out accumulator! */
        case MW_OP_CMP_RAW:
        case MW_OP_ADD_DYN:
        case MW_OP_SUB_DYN:
        case MW_OP_MUL_DYN:
        case MW_OP_DIV_DYN:
        case MW_OP_MOD_DYN:
        case MW_OP_EQ_DYN:
        case MW_OP_LIST_GET:
        case MW_OP_TYPED_ARRAY_GET:
        case MW_OP_MAP_GET:
        case MW_OP_IS_TYPE:
          prop_hit |= try_copy_prop_reg(&insn, 16u, copy_of, num_raw, captured);
          prop_hit |= try_copy_prop_reg(&insn, 24u, copy_of, num_raw, captured);
          break;

        case MW_OP_JMP_FALSE:
        case MW_OP_JMP_TRUE:
        case MW_OP_JMP_NULL:
        case MW_OP_JMP_NOT_NULL:
        case MW_OP_JMP_RAW_Z:
        case MW_OP_JMP_RAW_NZ:
        case MW_OP_JMP_LT_I32_IMM:
        case MW_OP_JMP_GE_I32_IMM:
        case MW_OP_JMP_NLT_DYN_K:
        case MW_OP_JMP_NGT_DYN_K:
        case MW_OP_SET_UPVAL:
        case MW_OP_SET_MODULE:
        case MW_OP_GUARD_CLASS:
        case MW_OP_RETURN:
        case MW_OP_RETURN_RAW:
          prop_hit = try_copy_prop_reg(&insn, 8u, copy_of, num_raw, captured);
          break;

        case MW_OP_JMP_EQ_I32:
        case MW_OP_JMP_NE_I32:
        case MW_OP_JMP_LT_I32:
        case MW_OP_JMP_LE_I32:
        case MW_OP_JMP_LT_U32:
        case MW_OP_JMP_LE_U32:
        case MW_OP_JMP_LT_F32:
        case MW_OP_JMP_NLT_F32:
        case MW_OP_JMP_NLE_F32:
        case MW_OP_JMP_EQ_DYN:
        case MW_OP_JMP_NEQ_DYN:
        case MW_OP_JMP_NLT_DYN:
        case MW_OP_JMP_NLE_DYN:
        case MW_OP_SET_FIELD_OBJ:
        case MW_OP_LIST_ADD:
          prop_hit |= try_copy_prop_reg(&insn, 8u, copy_of, num_raw, captured);
          prop_hit |= try_copy_prop_reg(&insn, 16u, copy_of, num_raw, captured);
          break;

        case MW_OP_GET_FIELD_THIS:
          prop_hit = try_copy_prop_reg(&insn, 24u, copy_of, num_raw, captured);
          break;

        case MW_OP_SET_FIELD_THIS:
          prop_hit |= try_copy_prop_reg(&insn, 8u, copy_of, num_raw, captured);
          prop_hit |= try_copy_prop_reg(&insn, 24u, copy_of, num_raw, captured);
          break;

        case MW_OP_LIST_SET:
        case MW_OP_TYPED_ARRAY_SET:
        case MW_OP_MAP_SET:
          prop_hit |= try_copy_prop_reg(&insn, 8u, copy_of, num_raw, captured);
          prop_hit |= try_copy_prop_reg(&insn, 16u, copy_of, num_raw, captured);
          prop_hit |= try_copy_prop_reg(&insn, 24u, copy_of, num_raw, captured);
          break;

        case MW_OP_GUARD_NUM:
          prop_hit = try_copy_prop_reg(&insn, 16u, copy_of, num_raw, captured);
          break;

        case MW_OP_BOX_RAW:
          if ((MW_INSN_C(insn) & 0x80u) == 0u) {
            prop_hit = try_copy_prop_reg(&insn, 16u, copy_of, num_raw, captured);
          }
          break;

        default:
          break;
      }

      if (prop_hit) {
        code[ipc] = insn;
        st->copy_propagated++;
        changed = true;
      }

      /* Self-MOV after propagation */
      if (op == MW_OP_MOV && MW_INSN_A(insn) == MW_INSN_B(insn)) {
        code[ipc] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
        st->mov_elided++;
        changed = true;
        continue;
      }

      /* 2. Local GVN lookup for pure loads & ALU */
      MwGvnEntry cur_e;
      bool can_gvn = gvn_extract(insn, aux, &cur_e);
      if (can_gvn && !rs_has(captured, cur_e.dst) &&
          (!cur_e.arg1_is_reg || !rs_has(captured, cur_e.arg1)) &&
          (!cur_e.arg2_is_reg || !rs_has(captured, cur_e.arg2))) {
        int32_t match = -1;
        for (uint32_t g = 0u; g < gvn_count; g++) {
          if (gvn_same_expr(&gvn[g], &cur_e)) {
            match = (int32_t)g;
            break;
          }
        }
        if (match >= 0) {
          uint8_t prev_dst = gvn[match].dst;
          if (prev_dst == cur_e.dst) {
            /* Redundant reload/recompute into exact same register! */
            code[ipc] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            if (has_aux) {
              code[ipc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            }
            st->gvn_elided++;
            changed = true;
            continue;
          }
          if ((prev_dst < num_raw) == (cur_e.dst < num_raw)) {
            /* Replace redundant load/ALU with MOV dst, prev_dst (which copy-prop/DCE can eliminate!) */
            code[ipc] = mw_enc_abc(MW_OP_MOV, cur_e.dst, prev_dst, 0u);
            if (has_aux) {
              code[ipc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            }
            insn = code[ipc];
            op = MW_OP_MOV;
            has_aux = false;
            st->gvn_elided++;
            changed = true;
            can_gvn = false;
          }
        }
      } else {
        can_gvn = false;
      }

      /* 3. Update copy_of[] & gvn[] after this instruction executes */
      MwRegSet u, md, mayd;
      opt_insn_effects(insn, has_aux ? code[ipc + 1u] : 0u,
                       num_raw, max_regs, captured, &u, &md, &mayd);
      if (opt_may_invoke_user(op)) {
        rs_or_eq(&mayd, captured);
      }

      /* Invalidate copy_of entries referencing any clobbered register */
      for (uint32_t r = 0u; r < max_regs; r++) {
        if (rs_has(&mayd, r)) {
          copy_of[r] = -1;
        } else if (copy_of[r] >= 0 && rs_has(&mayd, (uint32_t)copy_of[r])) {
          copy_of[r] = -1;
        }
      }

      /* Record new MOV alias */
      if (op == MW_OP_MOV) {
        uint8_t da = (uint8_t)MW_INSN_A(insn);
        uint8_t sb = (uint8_t)MW_INSN_B(insn);
        if (da != sb && !rs_has(captured, da) && !rs_has(captured, sb)) {
          int16_t root = (copy_of[sb] >= 0) ? copy_of[sb] : (int16_t)sb;
          copy_of[da] = (root != (int16_t)da) ? root : -1;
        }
      }

      /* Invalidate GVN entries whose dst or register operands were clobbered */
      uint32_t keep = 0u;
      for (uint32_t g = 0u; g < gvn_count; g++) {
        bool dead = rs_has(&mayd, gvn[g].dst) ||
                    (gvn[g].arg1_is_reg && rs_has(&mayd, gvn[g].arg1)) ||
                    (gvn[g].arg2_is_reg && rs_has(&mayd, gvn[g].arg2));
        if (!dead) {
          gvn[keep++] = gvn[g];
        }
      }
      gvn_count = keep;

      /* Insert new GVN entry if dst did not overwrite its own input register */
      if (can_gvn &&
          (!cur_e.arg1_is_reg || cur_e.arg1 != cur_e.dst) &&
          (!cur_e.arg2_is_reg || cur_e.arg2 != cur_e.dst)) {
        if (gvn_count < MW_GVN_CAP) {
          gvn[gvn_count++] = cur_e;
        }
      }
    }
  }
  return changed;
}

/* ===========================================================================
 * Pass C: Liveness-Guarded Peephole, Fusion, Copy-Forwarding & Tail Calls
 * =========================================================================== */

static bool op_can_forward_dst(uint32_t insn) {
  MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
  switch (op) {
    case MW_OP_MOV:
    case MW_OP_LOAD_INT31:
    case MW_OP_LOAD_I32_IMM:
    case MW_OP_LOAD_K:
    case MW_OP_LOAD_RAW_AUX:
    case MW_OP_NOT_DYN:
    case MW_OP_ADD_I32:
    case MW_OP_SUB_I32:
    case MW_OP_MUL_I32:
    case MW_OP_DIV_I32:
    case MW_OP_MOD_I32:
    case MW_OP_ADD_I32_IMM:
    case MW_OP_NEG_I32:
    case MW_OP_BIT_AND:
    case MW_OP_BIT_OR:
    case MW_OP_BIT_XOR:
    case MW_OP_BIT_SHL:
    case MW_OP_BIT_SHR:
    case MW_OP_BIT_SHIFT_IMM:
    case MW_OP_ADD_F32:
    case MW_OP_SUB_F32:
    case MW_OP_MUL_F32:
    case MW_OP_DIV_F32:
    case MW_OP_CONV_RAW:
    case MW_OP_CMP_RAW:
    case MW_OP_ADD_DYN:
    case MW_OP_SUB_DYN:
    case MW_OP_MUL_DYN:
    case MW_OP_DIV_DYN:
    case MW_OP_MOD_DYN:
    case MW_OP_ADD_DYN_K:
    case MW_OP_NEG_DYN:
    case MW_OP_EQ_DYN:
    case MW_OP_GET_FIELD_THIS:
    case MW_OP_GET_FIELD_OBJ:
    case MW_OP_GET_UPVAL:
    case MW_OP_GET_MODULE:
    case MW_OP_LIST_NEW:
    case MW_OP_LIST_GET:
    case MW_OP_TYPED_ARRAY_GET:
    case MW_OP_MAP_NEW:
    case MW_OP_MAP_GET:
    case MW_OP_BOX_RAW:
    case MW_OP_IS_TYPE:
    case MW_OP_CLOSURE:
    case MW_OP_RANGE_NEW:
    case MW_OP_STR_INTERP:
    case MW_OP_FASTCALL:
      return true;
    case MW_OP_LOAD_NULL:
      return MW_INSN_B(insn) == 0u;
    case MW_OP_LOAD_BOOL:
      return MW_INSN_C(insn) == 0u;
    case MW_OP_GUARD_NUM:
      return (MW_INSN_C(insn) & 0x80u) == 0u;
    default:
      return false;
  }
}

static bool pass_peephole_and_fusion(uint32_t *code, const MwCfg *cfg,
                                     const MwObjFn *fn, const MwRegSet *captured,
                                     bool allow_tail_call, int opt_level,
                                     MwTargetArch target, MwOptStats *st) {
  MW_UNUSED(target);
  bool changed = false;

  for (uint32_t bi = 0u; bi < cfg->n_blocks; bi++) {
    const MwBasicBlock *bb = &cfg->blocks[bi];

    for (uint32_t idx = bb->first_idx; idx <= bb->last_idx; idx++) {
      uint32_t pc0 = cfg->insn_pc[idx];
      uint32_t i0 = code[pc0];
      MwOpcode op0 = (MwOpcode)MW_INSN_OP(i0);

      /* Self-MOV elimination */
      if (op0 == MW_OP_MOV && MW_INSN_A(i0) == MW_INSN_B(i0)) {
        code[pc0] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
        st->mov_elided++;
        changed = true;
        continue;
      }

      /* Eliminate zero-offset fallthrough JMP / raw conditional jumps */
      if (op0 == MW_OP_JMP && MW_INSN_SE(i0) == 0) {
        code[pc0] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
        st->dce_removed++;
        changed = true;
        continue;
      }

      if (idx + 1u > bb->last_idx) {
        continue;
      }

      uint32_t pc1 = cfg->insn_pc[idx + 1u];
      uint32_t i1 = code[pc1];
      MwOpcode op1 = (MwOpcode)MW_INSN_OP(i1);
      const MwRegSet *live_after_1 = &cfg->insn_live_out[idx + 1u];

      /* Rule 1: Hardware FMA fusion (`MUL_F32 t, b, c; ADD_F32 a, a, t` -> `FMA_F32 a, b, c`) */
      if (opt_level >= 1 && op0 == MW_OP_MUL_F32 && op1 == MW_OP_ADD_F32) {
        uint8_t t = (uint8_t)MW_INSN_A(i0);
        uint8_t mb = (uint8_t)MW_INSN_B(i0);
        uint8_t mc = (uint8_t)MW_INSN_C(i0);
        uint8_t da = (uint8_t)MW_INSN_A(i1);
        uint8_t ab = (uint8_t)MW_INSN_B(i1);
        uint8_t ac = (uint8_t)MW_INSN_C(i1);
        if (t != da && ((ab == da && ac == t) || (ac == da && ab == t)) &&
            !rs_has(live_after_1, t) && !rs_has(captured, t)) {
          code[pc0] = mw_enc_abc(MW_OP_FMA_F32, da, mb, mc);
          code[pc1] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
          st->fma_fused++;
          changed = true;
          idx++;
          continue;
        }
      }

      /* Rule 2: Compare-Branch Fusion (`CMP_RAW t, a, b, kind; JMP_RAW_Z/NZ t, off`) */
      if (opt_level >= 1 && op0 == MW_OP_CMP_RAW &&
          (op1 == MW_OP_JMP_RAW_Z || op1 == MW_OP_JMP_RAW_NZ)) {
        uint8_t t = (uint8_t)MW_INSN_A(i0);
        uint8_t ca = (uint8_t)MW_INSN_B(i0);
        uint8_t cb = (uint8_t)MW_INSN_C(i0);
        uint32_t kind = code[pc0 + 1u];
        int32_t new_rel = MW_INSN_SD(i1) + 2;
        if (MW_INSN_A(i1) == t && !rs_has(live_after_1, t) && !rs_has(captured, t) &&
            new_rel >= -128 && new_rel <= 127) {
          uint8_t jop = 0u;
          uint8_t ja = ca;
          uint8_t jb = cb;
          if (op1 == MW_OP_JMP_RAW_Z) {
            /* Jumps when condition is FALSE */
            if (kind == MW_CMP_EQ_I32)      { jop = MW_OP_JMP_NE_I32; }
            else if (kind == MW_CMP_NE_I32) { jop = MW_OP_JMP_EQ_I32; }
            else if (kind == MW_CMP_LT_I32) { jop = MW_OP_JMP_LE_I32; ja = cb; jb = ca; }
            else if (kind == MW_CMP_LE_I32) { jop = MW_OP_JMP_LT_I32; ja = cb; jb = ca; }
            else if (kind == MW_CMP_LT_U32) { jop = MW_OP_JMP_LE_U32; ja = cb; jb = ca; }
            else if (kind == MW_CMP_LE_U32) { jop = MW_OP_JMP_LT_U32; ja = cb; jb = ca; }
            else if (kind == MW_CMP_LT_F32) { jop = MW_OP_JMP_NLT_F32; }
            else if (kind == MW_CMP_LE_F32) { jop = MW_OP_JMP_NLE_F32; }
          } else {
            /* JMP_RAW_NZ: jumps when condition is TRUE */
            if (kind == MW_CMP_EQ_I32)      { jop = MW_OP_JMP_EQ_I32; }
            else if (kind == MW_CMP_NE_I32) { jop = MW_OP_JMP_NE_I32; }
            else if (kind == MW_CMP_LT_I32) { jop = MW_OP_JMP_LT_I32; }
            else if (kind == MW_CMP_LE_I32) { jop = MW_OP_JMP_LE_I32; }
            else if (kind == MW_CMP_LT_U32) { jop = MW_OP_JMP_LT_U32; }
            else if (kind == MW_CMP_LE_U32) { jop = MW_OP_JMP_LE_U32; }
            else if (kind == MW_CMP_LT_F32) { jop = MW_OP_JMP_LT_F32; }
          }
          if (jop != 0u) {
            code[pc0] = mw_enc_absc(jop, ja, jb, (int8_t)new_rel);
            code[pc0 + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            code[pc1] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            st->cmp_jmp_fused++;
            changed = true;
            idx++;
            continue;
          }
        }
      }

      /* Rule 3: Immediate-Branch Fusion (`LOAD_I32_IMM t, k; JMP_LT_I32 a, t, off`) */
      if (opt_level >= 1 && op0 == MW_OP_LOAD_I32_IMM && op1 == MW_OP_JMP_LT_I32) {
        uint8_t t = (uint8_t)MW_INSN_A(i0);
        int32_t k = MW_INSN_SD(i0);
        uint8_t ja = (uint8_t)MW_INSN_A(i1);
        uint8_t jb = (uint8_t)MW_INSN_B(i1);
        int32_t new_rel = MW_INSN_SC(i1) + 1;
        if (!rs_has(live_after_1, t) && !rs_has(captured, t) &&
            new_rel >= -128 && new_rel <= 127) {
          if (jb == t && ja != t && k >= -128 && k <= 127) {
            code[pc0] = mw_enc_asbsc(MW_OP_JMP_LT_I32_IMM, ja, (int8_t)k, (int8_t)new_rel);
            code[pc1] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            st->cmp_jmp_fused++;
            changed = true;
            idx++;
            continue;
          }
          if (ja == t && jb != t && k >= -129 && k <= 126) {
            code[pc0] = mw_enc_asbsc(MW_OP_JMP_GE_I32_IMM, jb, (int8_t)(k + 1), (int8_t)new_rel);
            code[pc1] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
            st->cmp_jmp_fused++;
            changed = true;
            idx++;
            continue;
          }
        }
      }

      /* Rule 4: Liveness-Guarded Single-Def Copy Forwarding (`OP t, ...; MOV dst, t`) */
      if (opt_level >= 2 && op1 == MW_OP_MOV && op_can_forward_dst(i0)) {
        uint8_t t = (uint8_t)MW_INSN_A(i0);
        uint8_t dst = (uint8_t)MW_INSN_A(i1);
        uint8_t src = (uint8_t)MW_INSN_B(i1);
        if (src == t && dst != t &&
            ((dst < fn->num_raw_regs) == (t < fn->num_raw_regs)) &&
            !rs_has(live_after_1, t) && !rs_has(captured, t) && !rs_has(captured, dst)) {
          code[pc0] = rewrite_reg_field(i0, 8u, dst);
          code[pc1] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
          st->mov_elided++;
          changed = true;
          idx++;
          continue;
        }
      }

      /* Rule 5: Safe 0-arg Tail-Call Promotion (`CALL_0 a, sym; RETURN a` -> `TAIL_CALL a, sym; RETURN a`)
       * Note: Keeping RETURN a right after TAIL_CALL ensures C primitives (which return without
       * popping the frame) still return cleanly, while Wren methods execute in O(1) stack space! */
      if (opt_level >= 2 && allow_tail_call &&
          op0 == MW_OP_CALL_0 && op1 == MW_OP_RETURN &&
          MW_INSN_A(i0) == MW_INSN_A(i1) &&
          fn->num_upvalues == 0u && fn->num_raw_regs == 0u && rs_is_empty(captured)) {
        code[pc0] = mw_enc_ad(MW_OP_TAIL_CALL, (uint8_t)MW_INSN_A(i0), (uint16_t)MW_INSN_D(i0));
        st->tail_promoted++;
        changed = true;
        idx++;
        continue;
      }
    }
  }
  return changed;
}

/* ===========================================================================
 * Pass D: Backward-Liveness Dead Code / Dead Store Elimination (DCE)
 * =========================================================================== */

static bool pass_dce(uint32_t *code, const MwCfg *cfg,
                     uint8_t num_raw, uint8_t max_regs,
                     const MwRegSet *captured, MwOptStats *st) {
  bool changed = false;
  for (uint32_t idx = 0u; idx < cfg->n_insns; idx++) {
    uint32_t ipc = cfg->insn_pc[idx];
    uint32_t insn = code[ipc];
    MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
    if (op == MW_OP_NOP || !opt_insn_is_pure(insn)) {
      continue;
    }
    bool has_aux = opt_has_aux(op);
    uint32_t aux = has_aux ? code[ipc + 1u] : 0u;
    MwRegSet u, md, mayd;
    opt_insn_effects(insn, aux, num_raw, max_regs, captured, &u, &md, &mayd);
    if (rs_is_empty(&mayd)) {
      continue;
    }
    if (!rs_intersects(&mayd, &cfg->insn_live_out[idx]) && !rs_intersects(&mayd, captured)) {
      code[ipc] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
      if (has_aux) {
        code[ipc + 1u] = mw_enc_abc(MW_OP_NOP, 0u, 0u, 0u);
      }
      st->dce_removed++;
      changed = true;
    }
  }
  return changed;
}

/* ===========================================================================
 * Pass E: Safe NOP Compaction (LOAD_BOOL skip-safe + Jump Bounds Checked)
 * =========================================================================== */

static uint32_t compact_nops(uint32_t *code, uint32_t n, uint16_t *io_entry,
                             uint32_t *new_pc, uint32_t *out, uint8_t *keep_nop) {
  memset(keep_nop, 0, n);

  /* Never compact a NOP immediately following LOAD_BOOL with skip bit C != 0! */
  uint32_t pc = 0u;
  while (pc < n) {
    MwOpcode op = (MwOpcode)MW_INSN_OP(code[pc]);
    bool has_aux = opt_has_aux(op);
    if (op == MW_OP_LOAD_BOOL && MW_INSN_C(code[pc]) != 0u && pc + 1u < n) {
      keep_nop[pc + 1u] = 1u;
    }
    pc += has_aux ? 2u : 1u;
  }

  uint32_t w = 0u;
  pc = 0u;
  while (pc < n) {
    new_pc[pc] = w;
    MwOpcode op = (MwOpcode)MW_INSN_OP(code[pc]);
    bool has_aux = opt_has_aux(op);
    if (op == MW_OP_NOP && keep_nop[pc] == 0u) {
      pc++;
      continue;
    }
    out[w++] = code[pc];
    if (has_aux && pc + 1u < n) {
      new_pc[pc + 1u] = w;
      out[w++] = code[pc + 1u];
      pc += 2u;
    } else {
      pc++;
    }
  }
  new_pc[n] = w;

  /* Abort if compaction would empty the function or invalidate entry_unchecked */
  if (w == 0u || w == n) {
    return n;
  }
  uint32_t new_entry = (io_entry != NULL && *io_entry < n) ? new_pc[*io_entry] : 0u;
  if (io_entry != NULL && *io_entry < n && new_entry >= w) {
    return n;
  }

  /* Remap jump offsets and verify EVERY signed offset fits before committing! */
  uint32_t opc = 0u;
  uint32_t npc = 0u;
  while (opc < n) {
    MwOpcode op = (MwOpcode)MW_INSN_OP(code[opc]);
    bool has_aux = opt_has_aux(op);
    if (op == MW_OP_NOP && keep_nop[opc] == 0u) {
      opc++;
      continue;
    }
    int32_t old_tgt = 0;
    if (opt_get_jump_target(code[opc], opc, &old_tgt)) {
      if (old_tgt < 0 || (uint32_t)old_tgt > n) {
        return n; /* Unsafe/invalid target: abort compaction */
      }
      int32_t new_tgt = (int32_t)new_pc[old_tgt];
      if (new_tgt < 0 || (uint32_t)new_tgt >= w) {
        return n;
      }
      int32_t rel = new_tgt - (int32_t)(npc + 1u);
      if (!opt_jump_offset_fits(op, rel)) {
        return n; /* Jump offset would overflow sC/sD/sE: abort compaction safely! */
      }
      out[npc] = opt_patch_jump(out[npc], rel);
    }
    npc += has_aux ? 2u : 1u;
    opc += has_aux ? 2u : 1u;
  }

  if (io_entry != NULL && *io_entry < n) {
    *io_entry = (uint16_t)new_entry;
  }
  memcpy(code, out, w * sizeof(uint32_t));
  return w;
}

/* ===========================================================================
 * Per-Function & Whole-Program Driver (100% GC-Safe)
 * =========================================================================== */

static void opt_single_fn(MwVM *vm, MwValue fn_val, int opt_level, MwTargetArch target,
                          bool allow_tail_call, MwOptStats *st) {
  if (!mw_is_ram_obj(fn_val)) {
    return;
  }
  const MwObjFn *fn = (const MwObjFn *)mw_as_ram_ptr(vm, fn_val);
  if (!mw_is_ram_obj(fn->code)) {
    return;
  }
  const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_ram_ptr(vm, fn->code);
  uint32_t orig_n = mw_hdr_aux24(rb->hdr) / 4u;
  if (orig_n == 0u || orig_n > MW_OPT_MAX_CODE_WORDS) {
    return;
  }

  uint32_t *buf = (uint32_t *)malloc(orig_n * sizeof(uint32_t));
  uint32_t *new_pc = (uint32_t *)malloc((orig_n + 1u) * sizeof(uint32_t));
  uint32_t *out_tmp = (uint32_t *)malloc(orig_n * sizeof(uint32_t));
  uint8_t *scratch = (uint8_t *)malloc(orig_n * sizeof(uint8_t));
  MwCfg cfg;
  if (buf == NULL || new_pc == NULL || out_tmp == NULL || scratch == NULL ||
      !cfg_alloc(&cfg, orig_n)) {
    free(buf);
    free(new_pc);
    free(out_tmp);
    free(scratch);
    cfg_free(&cfg);
    return;
  }

  memcpy(buf, mw_raw_data_const(rb), orig_n * 4u);
  uint32_t n = orig_n;
  uint16_t entry_unchecked = fn->entry_unchecked;
  uint8_t num_raw = fn->num_raw_regs;
  uint8_t max_regs = fn->max_regs;

  MwRegSet captured;
  collect_captured_regs(vm, fn, buf, n, &captured);

  st->fns_optimized++;
  st->insns_before += orig_n;

  int max_iters = (opt_level >= 3) ? 6 : (opt_level >= 2 ? 4 : 2);
  bool any_modified = false;

  for (int iter = 0; iter < max_iters; iter++) {
    bool iter_changed = false;

    /* Rebuild CFG & run constant propagation + algebraic simplification */
    cfg_build_and_analyze(&cfg, buf, n, entry_unchecked, num_raw, max_regs, &captured, scratch);
    if (pass_const_prop_and_algebraic(buf, &cfg, num_raw, max_regs, &captured,
                                      opt_level, target, st)) {
      iter_changed = true;
    }

    /* Local Copy Propagation & Local GVN at -O2 / -O3 */
    if (opt_level >= 2) {
      if (iter_changed) {
        cfg_build_and_analyze(&cfg, buf, n, entry_unchecked, num_raw, max_regs, &captured, scratch);
      }
      if (pass_copy_prop_and_gvn(buf, &cfg, num_raw, max_regs, &captured, st)) {
        iter_changed = true;
      }
    }

    /* Recompute exact backward liveness before fusion & copy-forwarding */
    cfg_build_and_analyze(&cfg, buf, n, entry_unchecked, num_raw, max_regs, &captured, scratch);
    if (pass_peephole_and_fusion(buf, &cfg, fn, &captured, allow_tail_call,
                                 opt_level, target, st)) {
      iter_changed = true;
    }

    /* Recompute exact backward liveness before DCE */
    cfg_build_and_analyze(&cfg, buf, n, entry_unchecked, num_raw, max_regs, &captured, scratch);
    if (pass_dce(buf, &cfg, num_raw, max_regs, &captured, st)) {
      iter_changed = true;
    }

    if (iter_changed) {
      any_modified = true;
      n = compact_nops(buf, n, &entry_unchecked, new_pc, out_tmp, scratch);
    } else {
      break;
    }
  }

  /* Commit optimized bytecode atomically ONLY if modified AND allocation succeeds! */
  if (any_modified) {
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rfn = mw_root_push(&rs, fn_val);
    uint32_t nbytes = n * 4u;
    uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + nbytes);
    if (off != 0u) {
      MwObjRawBytes *nrb = (MwObjRawBytes *)(vm->heap_base + off);
      nrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, nbytes);
      memcpy(mw_raw_data(nrb), buf, nbytes);
      MwObjFn *mut_fn = (MwObjFn *)mw_as_ram_ptr(vm, mw_root_get(&rs, rfn));
      mut_fn->code = mw_ram_val(off);
      mut_fn->entry_unchecked = entry_unchecked;
      st->insns_after += n;
    } else {
      /* OOM: leave original fn->code and fn->entry_unchecked completely untouched! */
      st->insns_after += orig_n;
    }
    mw_roots_leave(&rs);
  } else {
    st->insns_after += orig_n;
  }

  cfg_free(&cfg);
  free(scratch);
  free(out_tmp);
  free(new_pc);
  free(buf);
}

MwValue mw_opt_program_for(MwVM *vm, MwValue root_fn, int opt_level, MwTargetArch target,
                           MwOptStats *out_stats) {
  MwOptStats st;
  memset(&st, 0, sizeof(st));
  if (vm == NULL || opt_level <= 0 || !mw_is_ram_obj(root_fn)) {
    if (out_stats != NULL) {
      *out_stats = st;
    }
    return root_fn;
  }

  /* BFS-collect all MwObjFn values into a dynamic host buffer first (0 VM allocations during BFS) */
  uint32_t qcap = 64u;
  uint32_t qcount = 0u;
  MwValue *queue = (MwValue *)malloc(qcap * sizeof(MwValue));
  if (queue == NULL) {
    if (out_stats != NULL) { *out_stats = st; }
    return root_fn;
  }

  queue[qcount++] = root_fn;
  bool any_zero_arity_has_raw = false;

  for (uint32_t i = 0u; i < qcount; i++) {
    const MwObjFn *fn = (const MwObjFn *)mw_as_obj(vm, queue[i]);
    if (fn->arity == 0u && fn->num_raw_regs > 0u) {
      any_zero_arity_has_raw = true;
    }
    if (!mw_is_obj(fn->constants)) {
      continue;
    }
    const MwObjArray *karr = (const MwObjArray *)mw_as_obj(vm, fn->constants);
    uint32_t kc = mw_arr_cap(karr);
    const MwValue *kv = (const MwValue *)(karr + 1);
    for (uint32_t k = 0u; k < kc; k++) {
      if (mw_is_ram_obj(kv[k]) && mw_hdr_type(mw_as_obj(vm, kv[k])->hdr) == MW_OBJ_FN) {
        bool seen = false;
        for (uint32_t j = 0u; j < qcount; j++) {
          if (queue[j] == kv[k]) {
            seen = true;
            break;
          }
        }
        if (!seen) {
          if (qcount == qcap) {
            uint32_t new_cap = qcap * 2u;
            MwValue *nq = (MwValue *)realloc(queue, new_cap * sizeof(MwValue));
            if (nq == NULL) {
              break;
            }
            queue = nq;
            qcap = new_cap;
          }
          queue[qcount++] = kv[k];
        }
      }
    }
  }

  /* Move collected MwObjFns into a GC-traced MwObjArray rooted in a single MwRootScope slot!
   * That way GC can freely run & relocate objects during opt_single_fn without stale refs. */
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rroot = mw_root_push(&rs, root_fn);

  uint32_t arr_off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + qcount * (uint32_t)sizeof(MwValue));
  if (arr_off == 0u) {
    /* OOM: mw_alloc_raw may have triggered GC before failing, so never dereference queue[]! */
    free(queue);
    MwValue ret = mw_root_get(&rs, rroot);
    mw_roots_leave(&rs);
    if (out_stats != NULL) { *out_stats = st; }
    return ret;
  }

  /* Note: mw_alloc_raw above could have triggered GC! Re-collect directly into GC-traced array */
  MwObjArray *fn_arr = (MwObjArray *)(vm->heap_base + arr_off);
  fn_arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, qcount);
  MwValue *av = mw_arr_vals(fn_arr);
  for (uint32_t i = 0u; i < qcount; i++) {
    av[i] = MW_VAL_NULL;
  }
  MwRoot rarr = mw_root_push(&rs, mw_ram_val(arr_off));
  free(queue);

  /* Populate GC-traced array directly via BFS from rooted root_fn (0 allocations in this loop) */
  uint32_t acount = 0u;
  av = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, rarr)));
  av[acount++] = mw_root_get(&rs, rroot);
  for (uint32_t i = 0u; i < acount; i++) {
    const MwObjFn *fn = (const MwObjFn *)mw_as_obj(vm, av[i]);
    if (!mw_is_obj(fn->constants)) {
      continue;
    }
    const MwObjArray *karr = (const MwObjArray *)mw_as_obj(vm, fn->constants);
    uint32_t kc = mw_arr_cap(karr);
    const MwValue *kv = (const MwValue *)(karr + 1);
    for (uint32_t k = 0u; k < kc && acount < qcount; k++) {
      if (mw_is_ram_obj(kv[k]) && mw_hdr_type(mw_as_obj(vm, kv[k])->hdr) == MW_OBJ_FN) {
        bool seen = false;
        for (uint32_t j = 0u; j < acount; j++) {
          if (av[j] == kv[k]) {
            seen = true;
            break;
          }
        }
        if (!seen) {
          av[acount++] = kv[k];
        }
      }
    }
  }

  /* Optimize every function, re-reading its relocated MwValue from the rooted array each time */
  bool allow_tail = !any_zero_arity_has_raw;
  for (uint32_t i = 0u; i < acount; i++) {
    MwValue cur_fn = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, mw_root_get(&rs, rarr)))[i];
    opt_single_fn(vm, cur_fn, opt_level, target, allow_tail, &st);
  }

  MwValue final_root = mw_root_get(&rs, rroot);
  mw_roots_leave(&rs);

  if (out_stats != NULL) {
    *out_stats = st;
  }
  return final_root;
}

void mw_opt_program(MwVM *vm, MwValue root_fn, int opt_level, MwOptStats *out_stats) {
  (void)mw_opt_program_for(vm, root_fn, opt_level, MW_TARGET_GENERIC, out_stats);
}

void mw_mwb_disasm(const void *mwb_buf, size_t len, FILE *out) {
  if (mw_mwb_verify(mwb_buf, len) != MW_RESULT_OK) {
    fprintf(out, "; invalid .mwb image\n");
    return;
  }
  const uint8_t *bytes = (const uint8_t *)mwb_buf;
  MwMwbHeader hdr;
  memcpy(&hdr, bytes, sizeof(hdr));
  fprintf(out, "; .mwb v%u isa=%u bits=%u flags=0x%02X size=%uB fns=%u syms=%u crc32=0x%08X\n",
          hdr.format_ver, hdr.isa_ver, hdr.value_bits, hdr.flags, hdr.total_size,
          hdr.fn_count, hdr.sym_count, hdr.crc32);

  for (uint32_t fi = 0u; fi < hdr.fn_count; fi++) {
    uint32_t fn_off = mw_read_u32_le(bytes + hdr.fn_table_off + fi * 4u);
    const MwObjFn *fn = (const MwObjFn *)(bytes + fn_off);
    const MwObjRawBytes *rb = (const MwObjRawBytes *)(bytes + mw_rom_off(fn->code));
    uint32_t nwords = mw_hdr_aux24(rb->hdr) / 4u;
    const uint32_t *code = (const uint32_t *)mw_raw_data_const(rb);
    fprintf(out, "\nfn#%u @0x%04X (arity=%u raw=%u max=%u upvals=%u entry=%u words=%u):\n",
            fi, fn_off, fn->arity, fn->num_raw_regs, fn->max_regs, fn->num_upvalues,
            fn->entry_unchecked, nwords);
    uint32_t pc = 0u;
    while (pc < nwords) {
      uint32_t insn = code[pc];
      MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
      bool has_aux = opt_has_aux(op);
      fprintf(out, "  %04u: %-18s A=%-3u B=%-3u C=%-3u D=%u",
              pc, k_op_names[op], MW_INSN_A(insn), MW_INSN_B(insn),
              MW_INSN_C(insn), MW_INSN_D(insn));
      if (has_aux && pc + 1u < nwords) {
        fprintf(out, "  AUX=0x%08X", code[pc + 1u]);
      }
      fprintf(out, "\n");
      pc += has_aux ? 2u : 1u;
    }
  }
}
