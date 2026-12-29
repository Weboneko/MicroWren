#include "vm/mw_mwb.h"
#include "core/mw_core.h"

/* ===========================================================================
 * O(N) Linear-Time .mwb Flash XIP Verifier & Zero-Copy Mount Engine
 * =========================================================================== */

static bool insn_has_aux(MwOpcode op) {
  return op == MW_OP_LOAD_RAW_AUX || op == MW_OP_CALL_N ||
         op == MW_OP_CALL_CTOR_TYPED || op == MW_OP_CMP_RAW ||
         op == MW_OP_CALL_DIRECT_MIXED || op == MW_OP_META_DEF;
}

static bool range_ok(uint32_t off, uint32_t sz, uint32_t total) {
  return off >= MW_MWB_DATA_MIN_OFF && (off & ((uint32_t)sizeof(MwValue) - 1u)) == 0u &&
         off <= total && sz <= total - off;
}

static bool verify_rom_obj_ref(const uint8_t *base, uint32_t total, MwValue kv, bool allow_fn) {
  if (mw_is_ram_obj(kv)) {
    return false; /* RAM pointers are strictly illegal in Flash .mwb! */
  }
  if (!mw_is_rom_obj(kv)) {
    return true; /* Immediates (null, bool, int31, inline 0..3B string, 64b double) */
  }
  uint8_t seg = mw_rom_seg(kv);
  uint32_t ro = mw_rom_off(kv);
  if (seg == MW_ROM_SEG_CORE_CLASS) {
    return (ro >> 2u) < MW_CLS_CORE_END;
  }
  if (seg != 0u) {
    return false;
  }
  if (ro < MW_MWB_DATA_MIN_OFF) {
    /* Built-in ROM Seg 0 singleton offsets */
    return ro == MW_ROM0_OFF_NEG_ZERO || ro == MW_ROM0_OFF_NAN ||
           ro == MW_ROM0_OFF_POS_INF || ro == MW_ROM0_OFF_NEG_INF ||
           ro == MW_ROM0_OFF_STR_OOM;
  }
  if (!range_ok(ro, (uint32_t)sizeof(MwObjHeader), total)) {
    return false;
  }
  const MwObj *o = (const MwObj *)(base + ro);
  switch (mw_hdr_type(o->hdr)) {
    case MW_OBJ_STRING: {
      if (!range_ok(ro, (uint32_t)sizeof(MwObjString), total)) { return false; }
      uint32_t slen = mw_str_len((const MwObjString *)o);
      if (slen > total || !range_ok(ro, (uint32_t)sizeof(MwObjString) + slen + 1u, total)) {
        return false;
      }
      return mw_str_bytes((const MwObjString *)o)[slen] == 0u;
    }
    case MW_OBJ_NUM:
      return range_ok(ro, (uint32_t)sizeof(MwObjNum), total);
    case MW_OBJ_RAW_BYTES: {
      if (!range_ok(ro, (uint32_t)sizeof(MwObjRawBytes), total)) { return false; }
      uint32_t blen = mw_hdr_aux24(o->hdr);
      return blen <= total && range_ok(ro, (uint32_t)sizeof(MwObjRawBytes) + blen, total);
    }
    case MW_OBJ_FN:
      return allow_fn && range_ok(ro, (uint32_t)sizeof(MwObjFn), total);
    default:
      return false;
  }
}

static MwResult verify_fn_at(const uint8_t *base, uint32_t total, uint32_t fn_off) {
  if (!range_ok(fn_off, (uint32_t)sizeof(MwObjFn), total)) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  const MwObjFn *fn = (const MwObjFn *)(base + fn_off);
  if (mw_hdr_type(fn->hdr) != MW_OBJ_FN) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  if (fn->max_regs == 0u || fn->num_raw_regs > fn->max_regs) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  if (!mw_is_null(fn->debug_name) && !verify_rom_obj_ref(base, total, fn->debug_name, false)) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  if (!mw_is_null(fn->debug_lines) && !verify_rom_obj_ref(base, total, fn->debug_lines, false)) {
    return MW_RESULT_INVALID_BYTECODE;
  }

  /* Verify code object */
  if (!mw_is_rom_obj(fn->code)) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  uint32_t code_off = mw_rom_off(fn->code);
  if (!range_ok(code_off, (uint32_t)sizeof(MwObjRawBytes), total)) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  const MwObjRawBytes *code_rb = (const MwObjRawBytes *)(base + code_off);
  if (mw_hdr_type(code_rb->hdr) != MW_OBJ_RAW_BYTES) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  uint32_t code_bytes = mw_hdr_aux24(code_rb->hdr);
  if ((code_bytes & 3u) != 0u || code_bytes == 0u ||
      !range_ok(code_off, (uint32_t)sizeof(MwObjRawBytes) + code_bytes, total)) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  uint32_t code_words = code_bytes / 4u;
  if (fn->entry_unchecked >= code_words) {
    return MW_RESULT_INVALID_BYTECODE;
  }

  /* Verify constant pool if present */
  uint32_t const_count = 0u;
  if (!mw_is_null(fn->constants)) {
    if (!mw_is_rom_obj(fn->constants)) {
      return MW_RESULT_INVALID_BYTECODE;
    }
    uint32_t k_off = mw_rom_off(fn->constants);
    if (!range_ok(k_off, (uint32_t)sizeof(MwObjArray), total)) {
      return MW_RESULT_INVALID_BYTECODE;
    }
    const MwObjArray *karr = (const MwObjArray *)(base + k_off);
    if (mw_hdr_type(karr->hdr) != MW_OBJ_ARRAY || mw_hdr_flags(karr->hdr) != MW_ARR_KIND_VAL) {
      return MW_RESULT_INVALID_BYTECODE;
    }
    const_count = mw_arr_cap(karr);
    if (!range_ok(k_off, (uint32_t)sizeof(MwObjArray) + const_count * (uint32_t)sizeof(MwValue), total)) {
      return MW_RESULT_INVALID_BYTECODE;
    }
    /* Every constant must be immediate, Seg0 singleton, or fully verified in-bounds ROM object */
    const MwValue *kv = (const MwValue *)(karr + 1);
    for (uint32_t k = 0u; k < const_count; k++) {
      if (!verify_rom_obj_ref(base, total, kv[k], true)) {
        return MW_RESULT_INVALID_BYTECODE;
      }
    }
  }

  /* Linear O(N) instruction & Inverted-Partition register-safety pass */
  const uint32_t *code = (const uint32_t *)mw_raw_data_const(code_rb);
  uint32_t num_raw = fn->num_raw_regs;
  uint32_t max_regs = fn->max_regs;
  uint32_t pc = 0u;

  while (pc < code_words) {
    uint32_t insn = code[pc];
    uint32_t op_u = MW_INSN_OP(insn);
    if (op_u >= (uint32_t)MW_OP_COUNT) {
      return MW_RESULT_INVALID_BYTECODE;
    }
    MwOpcode op = (MwOpcode)op_u;
    bool has_aux = insn_has_aux(op);
    if (has_aux && pc + 1u >= code_words) {
      return MW_RESULT_INVALID_BYTECODE; /* Truncated AUX word */
    }

    uint32_t a = MW_INSN_A(insn);
    uint32_t b = MW_INSN_B(insn);
    uint32_t c = MW_INSN_C(insn);
    uint32_t d = MW_INSN_D(insn);

    /* Validate register bounds & strict [0..num_raw-1 | num_raw..max_regs-1] partition! */
    switch (op) {
      case MW_OP_NOP:
        break;

      case MW_OP_JMP: {
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SE(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      /* Raw-destined writes: dst A MUST be < num_raw */
      case MW_OP_LOAD_I32_IMM:
      case MW_OP_LOAD_RAW_AUX:
        if (a >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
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
      case MW_OP_FMA_F32:
      case MW_OP_CMP_RAW:
        if (a >= num_raw || b >= num_raw || c >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_ADD_I32_IMM:
      case MW_OP_NEG_I32:
      case MW_OP_BIT_SHIFT_IMM:
      case MW_OP_CONV_RAW:
        if (a >= num_raw || b >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_JMP_RAW_Z:
      case MW_OP_JMP_RAW_NZ: {
        if (a >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_JMP_EQ_I32:
      case MW_OP_JMP_NE_I32:
      case MW_OP_JMP_LT_I32:
      case MW_OP_JMP_LE_I32:
      case MW_OP_JMP_LT_U32:
      case MW_OP_JMP_LE_U32:
      case MW_OP_JMP_LT_F32:
      case MW_OP_JMP_NLT_F32:
      case MW_OP_JMP_NLE_F32: {
        if (a >= num_raw || b >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SC(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_JMP_LT_I32_IMM:
      case MW_OP_JMP_GE_I32_IMM: {
        if (a >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SC(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_FOR_I32_INC: {
        if (a + 1u >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_FOR_I32_STEP: {
        if (a + 2u >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_GUARD_NUM: {
        uint32_t slots = ((c & 0x80u) != 0u) ? ((c & 0x7Fu) + 1u) : 1u;
        if (a + slots > num_raw || b < num_raw || b >= max_regs) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;
      }

      case MW_OP_BOX_RAW: {
        uint32_t slots = ((c & 0x80u) != 0u) ? ((c & 0x7Fu) + 1u) : 1u;
        if (a < num_raw || a >= max_regs || b + slots > num_raw) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;
      }

      /* Ref-destined writes: MUST live in [num_raw .. max_regs-1]! */
      case MW_OP_LOAD_K:
      case MW_OP_CLOSURE:
        if (a < num_raw || a >= max_regs || d >= const_count) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_LOAD_NULL:
        if (a < num_raw || a + b >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_LOAD_BOOL:
      case MW_OP_LOAD_INT31:
      case MW_OP_GET_MODULE:
      case MW_OP_SET_MODULE:
      case MW_OP_GUARD_CLASS:
      case MW_OP_MAP_NEW:
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_JMP_FALSE:
      case MW_OP_JMP_TRUE:
      case MW_OP_JMP_NULL:
      case MW_OP_JMP_NOT_NULL: {
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_FOR_NUM_PREP:
      case MW_OP_FOR_INT31_INC: {
        if (a < num_raw || a + 1u >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_FOR_RANGE_ITER: {
        if (a < num_raw || a + 2u >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SD(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_ADD_DYN:
      case MW_OP_SUB_DYN:
      case MW_OP_MUL_DYN:
      case MW_OP_DIV_DYN:
      case MW_OP_MOD_DYN:
      case MW_OP_EQ_DYN:
      case MW_OP_LIST_GET:
      case MW_OP_LIST_SET:
      case MW_OP_MAP_GET:
      case MW_OP_MAP_SET:
      case MW_OP_IS_TYPE:
        if (a < num_raw || a >= max_regs || b < num_raw || b >= max_regs ||
            c < num_raw || c >= max_regs) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_ADD_DYN_K:
      case MW_OP_NEG_DYN:
      case MW_OP_NOT_DYN:
      case MW_OP_LIST_ADD:
        if (a < num_raw || a >= max_regs || b < num_raw || b >= max_regs) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_JMP_EQ_DYN:
      case MW_OP_JMP_NEQ_DYN:
      case MW_OP_JMP_NLT_DYN:
      case MW_OP_JMP_NLE_DYN: {
        if (a < num_raw || a >= max_regs || b < num_raw || b >= max_regs) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SC(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_JMP_NLT_DYN_K:
      case MW_OP_JMP_NGT_DYN_K: {
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        int32_t target = (int32_t)(pc + 1u) + MW_INSN_SC(insn);
        if (target < 0 || (uint32_t)target >= code_words) { return MW_RESULT_INVALID_BYTECODE; }
        break;
      }

      case MW_OP_MOV:
        /* MOV must never cross the Raw <-> Ref partition boundary! */
        if (a >= max_regs || b >= max_regs || ((a < num_raw) != (b < num_raw))) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_STRUCT_COPY:
        if (a + c > num_raw || b + c > num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_RETURN:
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_RETURN_RAW:
        if (a >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_RETURN_STRUCT:
        if (a + b > num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_RETURN_NULL:
      case MW_OP_RETURN_THIS:
        break;

      case MW_OP_CALL_0:
      case MW_OP_CALL_1:
      case MW_OP_CALL_N:
      case MW_OP_CALL_SUPER:
      case MW_OP_CALL_CTOR:
      case MW_OP_TAIL_CALL:
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        if (op == MW_OP_CALL_1 && a + 1u >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        if (op == MW_OP_CALL_N) {
          uint32_t arity = code[pc + 1u] & 0xFFu;
          if (arity > 16u || a + arity >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        }
        break;

      case MW_OP_CALL_DIRECT:
      case MW_OP_TAIL_CALL_DIRECT:
      case MW_OP_CALL_DIRECT_MIXED:
      case MW_OP_CALL_CTOR_TYPED:
        if (a >= max_regs || (b != 0xFFu && b >= max_regs) || c >= const_count) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_CALL_CLOSURE:
        if (a < num_raw || a >= max_regs || (c != 0xFFu && (c < num_raw || c >= max_regs))) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_FASTCALL:
        if (a >= max_regs || b >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_GET_FIELD_THIS:
      case MW_OP_SET_FIELD_THIS:
        if (a >= max_regs || c < num_raw || c >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_GET_FIELD_OBJ:
        if (a >= max_regs || b < num_raw || b >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_SET_FIELD_OBJ:
        if (a < num_raw || a >= max_regs || b >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_GET_UPVAL:
      case MW_OP_SET_UPVAL:
        if (a >= max_regs || b >= fn->num_upvalues) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_CLOSE_UPVALS:
        if (a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_LIST_NEW:
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        if (c > 0u && (b < num_raw || b + c > max_regs)) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_TYPED_ARRAY_GET:
        if (a >= num_raw || b < num_raw || b >= max_regs || c >= num_raw) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_TYPED_ARRAY_SET:
        if (a < num_raw || a >= max_regs || b >= num_raw || c >= num_raw) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_STRUCT_LOAD:
        if (a >= num_raw || b < num_raw || b >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_STRUCT_STORE:
        if (a < num_raw || a >= max_regs || b >= num_raw) { return MW_RESULT_INVALID_BYTECODE; }
        break;

      case MW_OP_RANGE_NEW:
        if (a < num_raw || a >= max_regs || b < num_raw || b + 1u >= max_regs) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_STR_INTERP:
        if (a < num_raw || a >= max_regs || b < num_raw || b + c > max_regs) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;

      case MW_OP_META_DEF: {
        uint32_t aux = code[pc + 1u];
        if (a < num_raw || a >= max_regs) { return MW_RESULT_INVALID_BYTECODE; }
        if (c == 0u) {
          if ((b != 0xFFu && (b < num_raw || b >= max_regs)) || (aux & 0xFFFFu) >= const_count) {
            return MW_RESULT_INVALID_BYTECODE;
          }
        } else if (c == 1u) {
          if (b < 3u && ((aux >> 16u) & 0xFFFFu) >= const_count) {
            return MW_RESULT_INVALID_BYTECODE;
          }
        } else if (c == 3u) {
          if (aux >= const_count) { return MW_RESULT_INVALID_BYTECODE; }
        } else if (c == 4u) {
          if (b < num_raw || b >= max_regs || aux >= const_count) {
            return MW_RESULT_INVALID_BYTECODE;
          }
        } else if (c != 2u) {
          return MW_RESULT_INVALID_BYTECODE;
        }
        break;
      }

      default:
        return MW_RESULT_INVALID_BYTECODE;
    }

    pc += has_aux ? 2u : 1u;
  }

  return MW_RESULT_OK;
}

MwResult mw_mwb_verify_flags(const void *buf, size_t len, uint32_t load_flags) {
  if (buf == NULL || len < MW_MWB_DATA_MIN_OFF || (len & (sizeof(MwValue) - 1u)) != 0u ||
      ((uintptr_t)buf & ((uintptr_t)sizeof(MwValue) - 1u)) != 0u || len > 0x03FFFFFCu) {
    return MW_RESULT_INVALID_BYTECODE;
  }

  const uint8_t *bytes = (const uint8_t *)buf;
  MwMwbHeader hdr;
  memcpy(&hdr, bytes, sizeof(hdr));

  if (hdr.magic[0] != MW_MWB_MAGIC_0 || hdr.magic[1] != MW_MWB_MAGIC_1 ||
      hdr.magic[2] != MW_MWB_MAGIC_2 || hdr.magic[3] != MW_MWB_MAGIC_3) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  if (hdr.format_ver != MW_MWB_FORMAT_VER || hdr.isa_ver != MW_ISA_VERSION ||
      hdr.value_bits != (uint8_t)MW_VALUE_BITS) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  uint8_t want_f64 = (MW_OPT_FLOAT64 != 0) ? (uint8_t)MW_MWB_FLAG_FLOAT64 : 0u;
  if ((hdr.flags & (uint8_t)MW_MWB_FLAG_FLOAT64) != want_f64) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  if (hdr.total_size != (uint32_t)len || hdr.fn_count == 0u) {
    return MW_RESULT_INVALID_BYTECODE;
  }

  /* Verify IEEE 802.3 CRC32 over bytes [16 .. total_size) unless MW_LOAD_SKIP_CRC */
  if ((load_flags & MW_LOAD_SKIP_CRC) == 0u) {
    uint32_t calc_crc = mw_crc32(bytes + 16u, (size_t)(hdr.total_size - 16u));
    if (calc_crc != hdr.crc32) {
      return MW_RESULT_INVALID_BYTECODE;
    }
  }

  /* Verify function table & every function */
  if (hdr.fn_table_off < (uint32_t)sizeof(MwMwbHeader) || (hdr.fn_table_off & 3u) != 0u ||
      hdr.fn_table_off > hdr.total_size ||
      hdr.fn_count > (hdr.total_size - hdr.fn_table_off) / 4u) {
    return MW_RESULT_INVALID_BYTECODE;
  }
  bool saw_entry = false;
  for (uint32_t i = 0u; i < hdr.fn_count; i++) {
    uint32_t fn_off = mw_read_u32_le(bytes + hdr.fn_table_off + i * 4u);
    if (fn_off == hdr.entry_fn_off) {
      saw_entry = true;
    }
    MwResult vr = verify_fn_at(bytes, hdr.total_size, fn_off);
    if (vr != MW_RESULT_OK) {
      return vr;
    }
  }
  if (!saw_entry) {
    return MW_RESULT_INVALID_BYTECODE;
  }

  return MW_RESULT_OK;
}

MwResult mw_mwb_verify(const void *buf, size_t len) {
  return mw_mwb_verify_flags(buf, len, MW_LOAD_DEFAULT);
}

static bool mwb_ensure_seg_array(MwVM *vm, MwValue *arr_slot) {
  if (mw_is_ram_obj(*arr_slot)) {
    return true;
  }
  uint32_t aoff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) +
                                   (uint32_t)MW_MAX_ROM_IMAGES * (uint32_t)sizeof(MwValue));
  if (aoff == 0u) {
    return false;
  }
  MwObjArray *arr = (MwObjArray *)(vm->heap_base + aoff);
  arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, MW_MAX_ROM_IMAGES);
  MwValue *vals = mw_arr_vals(arr);
  for (uint32_t i = 0u; i < MW_MAX_ROM_IMAGES; i++) {
    vals[i] = MW_VAL_NULL;
  }
  *arr_slot = mw_ram_val(aoff);
  return true;
}

MwResult mw_mwb_mount_flags(MwVM *vm, const void *buf, size_t len, uint32_t load_flags,
                            MwValue *out_entry_fn) {
  if (vm == NULL || buf == NULL || out_entry_fn == NULL) {
    return MW_RESULT_INVALID_BYTECODE;
  }
#if MW_OPT_MWB_VERIFY
  MwResult vr = mw_mwb_verify_flags(buf, len, load_flags);
  if (vr != MW_RESULT_OK) {
    return vr;
  }
#else
  MW_UNUSED(len);
  MW_UNUSED(load_flags);
#endif

  /* Find free ROM segment slot 1..30 (31 reserved for core class refs) */
  uint8_t seg_id = 0u;
  for (uint8_t s = 1u; s < (uint8_t)MW_ROM_SEG_CORE_CLASS; s++) {
    if (vm->rom_images[s].base == NULL) {
      seg_id = s;
      break;
    }
  }
  if (seg_id == 0u) {
    return MW_RESULT_OUT_OF_MEMORY;
  }

  const uint8_t *bytes = (const uint8_t *)buf;
  MwMwbHeader hdr;
  memcpy(&hdr, bytes, sizeof(hdr));

  /* Intern symbol table entries & build optional zero-copy XIP symbol remap table */
  if (mw_is_ram_obj(vm->rom_sym_remap)) {
    mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->rom_sym_remap))[seg_id] = MW_VAL_NULL;
  }
  if (hdr.sym_count > 0u && hdr.sym_table_off < hdr.total_size) {
    uint32_t pos = hdr.sym_table_off;
    bool needs_remap = false;
    /* First pass: intern symbols & check if any differ from compile-time MW_SYM_CORE_BASE + i */
    uint32_t scan_pos = pos;
    for (uint32_t i = 0u; i < hdr.sym_count; i++) {
      if (scan_pos + 2u > hdr.total_size) {
        return MW_RESULT_INVALID_BYTECODE;
      }
      uint16_t slen = mw_read_u16_le(bytes + scan_pos);
      scan_pos += 2u;
      if (scan_pos + slen > hdr.total_size) {
        return MW_RESULT_INVALID_BYTECODE;
      }
      uint16_t sym = 0u;
      if (!mw_intern_symbol(vm, bytes + scan_pos, slen, &sym)) {
        return MW_RESULT_OUT_OF_MEMORY;
      }
      if (sym != (uint16_t)(MW_SYM_CORE_BASE + i)) {
        needs_remap = true;
      }
      scan_pos += slen;
    }
    if (needs_remap) {
      if (!mwb_ensure_seg_array(vm, &vm->rom_sym_remap)) {
        return MW_RESULT_OUT_OF_MEMORY;
      }
      uint32_t rbytes = hdr.sym_count * (uint32_t)sizeof(uint16_t);
      uint32_t roff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjRawBytes) + rbytes);
      if (roff == 0u) {
        return MW_RESULT_OUT_OF_MEMORY;
      }
      MwObjRawBytes *rrb = (MwObjRawBytes *)(vm->heap_base + roff);
      rrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, rbytes);
      mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->rom_sym_remap))[seg_id] = mw_ram_val(roff);
      vm->has_sym_remap = true;

      scan_pos = pos;
      for (uint32_t i = 0u; i < hdr.sym_count; i++) {
        uint16_t slen = mw_read_u16_le(bytes + scan_pos);
        scan_pos += 2u;
        uint16_t sym = 0u;
        (void)mw_intern_symbol(vm, bytes + scan_pos, slen, &sym);
        MwValue rval = mw_rom_remap_at(vm, seg_id);
        uint16_t *rtbl = (uint16_t *)mw_raw_data((MwObjRawBytes *)mw_as_ram_ptr(vm, rval));
        rtbl[i] = sym;
        scan_pos += slen;
      }
    }
  }

  /* Mount ZERO-COPY directly from Flash / PROT_READ memory! */
  vm->rom_images[seg_id].base = bytes;
  vm->rom_images[seg_id].size = hdr.total_size;
  vm->rom_class_base[seg_id] = vm->class_count;

  *out_entry_fn = mw_rom_val(seg_id, hdr.entry_fn_off);
  return MW_RESULT_OK;
}

MwResult mw_mwb_mount(MwVM *vm, const void *buf, size_t len, MwValue *out_entry_fn) {
  return mw_mwb_mount_flags(vm, buf, len, MW_LOAD_DEFAULT, out_entry_fn);
}

/* Public C99 API wrapper (declared in include/mwren.h) */
MwResult mw_load_bytecode(MwVM *vm, const uint8_t *mwb_data, size_t mwb_len, uint32_t load_flags) {
  MwValue entry_fn = MW_VAL_NULL;
  MwResult mr = mw_mwb_mount_flags(vm, (const void *)mwb_data, mwb_len, load_flags, &entry_fn);
  if (mr != MW_RESULT_OK) {
    return mr;
  }
  uint8_t seg = mw_rom_seg(entry_fn);
  MwMwbHeader hdr;
  memcpy(&hdr, mwb_data, sizeof(hdr));
  uint32_t var_slots = (hdr.mod_var_count > 64u) ? hdr.mod_var_count : 64u;

  /* Allocate a runtime MwObjModule so top-level classes & module vars work from Flash XIP! */
  MwRootScope rs = mw_roots_enter(vm);
  MwValue mn = MW_VAL_NULL;
  if (!mw_make_cstring(vm, "xip", &mn)) {
    mw_roots_leave(&rs);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwRoot rmn = mw_root_push(&rs, mn);
  MwValue mod = MW_VAL_NULL;
  if (!mw_new_module(vm, mw_root_get(&rs, rmn), &mod)) {
    mw_roots_leave(&rs);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwRoot rmod = mw_root_push(&rs, mod);
  uint32_t aoff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + var_slots * (uint32_t)sizeof(MwValue));
  if (aoff == 0u) {
    mw_roots_leave(&rs);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwObjArray *arr = (MwObjArray *)(vm->heap_base + aoff);
  arr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, var_slots);
  MwValue *vals = mw_arr_vals(arr);
  for (uint32_t i = 0u; i < var_slots; i++) {
    vals[i] = MW_VAL_NULL;
  }
  MwObjModule *mo = (MwObjModule *)mw_as_ram_ptr(vm, mw_root_get(&rs, rmod));
  mo->variables = mw_ram_val(aoff);
  mo->var_count = var_slots;
  /* Store active module in vm->rom_modules[seg] and vm->modules[seg] for O(1) ROM dispatch! */
  if (!mwb_ensure_seg_array(vm, &vm->rom_modules)) {
    mw_roots_leave(&rs);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->rom_modules))[seg] = mw_root_get(&rs, rmod);
#if MW_VALUE_BITS == 32
  MwValue seg_key = mw_int31_val((int32_t)seg);
#else
  MwValue seg_key = mw_double_val((double)seg);
#endif
  (void)mw_map_set(vm, vm->modules, seg_key, mw_root_get(&rs, rmod));
  vm->active_module = mw_root_get(&rs, rmod);
  mw_roots_leave(&rs);

  if ((load_flags & MW_LOAD_NO_EXEC) != 0u) {
    return MW_RESULT_OK;
  }
  return mw_vm_exec_fn(vm, entry_fn, NULL);
}
