#ifndef MW_OPCODES_H
#define MW_OPCODES_H

#include "mw_common.h"

/* ===========================================================================
 * MicroWren 32-Bit Fixed-Width Register VM Instruction Format
 *
 *   Bit:  31      24 23      16 15       8 7        0
 *   ABC:  |  C / sC  |  B / sB  |    A     |   OP   |
 *   AD:   |      D (u16) / sD (s16)        |   OP   |
 *   sE:   |         sE (signed 24-bit)     |   OP   |
 *   AUX:  |           raw uint32_t                  |  (optional 2nd word)
 * =========================================================================== */

#define MW_ISA_VERSION 1u

/* Zero-UB strict C99 decoders (lower to single UXTB/UBFX/LSRS/ASRS on ARM/RV32) */
#define MW_INSN_OP(i) ((uint32_t)((i) & 0xFFu))
#define MW_INSN_A(i)  ((uint32_t)(((i) >> 8u) & 0xFFu))
#define MW_INSN_B(i)  ((uint32_t)(((i) >> 16u) & 0xFFu))
#define MW_INSN_C(i)  ((uint32_t)((i) >> 24u))
#define MW_INSN_D(i)  ((uint32_t)((i) >> 16u))

static inline int32_t mw_sext8(uint32_t x) {
  return (int32_t)(x & 0x7Fu) - (int32_t)(x & 0x80u);
}

static inline int32_t mw_sext16(uint32_t x) {
  return (int32_t)(x & 0x7FFFu) - (int32_t)(x & 0x8000u);
}

static inline int32_t mw_sext24(uint32_t x) {
  return (int32_t)(x & 0x7FFFFFu) - (int32_t)(x & 0x800000u);
}

#define MW_INSN_SB(i) mw_sext8(MW_INSN_B(i))
#define MW_INSN_SC(i) mw_sext8(MW_INSN_C(i))
#define MW_INSN_SD(i) mw_sext16(MW_INSN_D(i))
#define MW_INSN_SE(i) mw_sext24((i) >> 8u)

/* Encoders */
static inline uint32_t mw_enc_abc(uint8_t op, uint8_t a, uint8_t b, uint8_t c) {
  return (uint32_t)op | ((uint32_t)a << 8u) | ((uint32_t)b << 16u) | ((uint32_t)c << 24u);
}

static inline uint32_t mw_enc_absc(uint8_t op, uint8_t a, uint8_t b, int8_t sc) {
  return mw_enc_abc(op, a, b, (uint8_t)sc);
}

static inline uint32_t mw_enc_asbsc(uint8_t op, uint8_t a, int8_t sb, int8_t sc) {
  return mw_enc_abc(op, a, (uint8_t)sb, (uint8_t)sc);
}

static inline uint32_t mw_enc_ad(uint8_t op, uint8_t a, uint16_t d) {
  return (uint32_t)op | ((uint32_t)a << 8u) | ((uint32_t)d << 16u);
}

static inline uint32_t mw_enc_asd(uint8_t op, uint8_t a, int16_t sd) {
  return mw_enc_ad(op, a, (uint16_t)sd);
}

static inline uint32_t mw_enc_se(uint8_t op, int32_t se) {
  MW_ASSERT(se >= -8388608 && se <= 8388607);
  return (uint32_t)op | (((uint32_t)se & 0x00FFFFFFu) << 8u);
}

/* ===========================================================================
 * Dense 112-Opcode Master Table (0x00..0x6F, hot-first for ARM TBH & I-cache)
 * =========================================================================== */
#define MW_OP_LIST(X)       \
  /* Group 0: Moves, Constants & Branches (0x00..0x0F) */ \
  X(NOP)                    \
  X(MOV)                    \
  X(LOAD_NULL)              \
  X(LOAD_BOOL)              \
  X(LOAD_INT31)             \
  X(LOAD_I32_IMM)           \
  X(LOAD_K)                 \
  X(LOAD_RAW_AUX)           \
  X(JMP)                    \
  X(JMP_FALSE)              \
  X(JMP_TRUE)               \
  X(JMP_NULL)               \
  X(JMP_NOT_NULL)           \
  X(JMP_RAW_Z)              \
  X(JMP_RAW_NZ)             \
  X(NOT_DYN)                \
  /* Group 1: Raw Unboxed i32/u32/f32 ALU, Bitwise, Branch & Loops (0x10..0x30) */ \
  X(ADD_I32)                \
  X(SUB_I32)                \
  X(MUL_I32)                \
  X(DIV_I32)                \
  X(MOD_I32)                \
  X(ADD_I32_IMM)            \
  X(NEG_I32)                \
  X(BIT_AND)                \
  X(BIT_OR)                 \
  X(BIT_XOR)                \
  X(BIT_SHL)                \
  X(BIT_SHR)                \
  X(BIT_SHIFT_IMM)          \
  X(ADD_F32)                \
  X(SUB_F32)                \
  X(MUL_F32)                \
  X(DIV_F32)                \
  X(FMA_F32)                \
  X(CONV_RAW)               \
  X(CMP_RAW)                \
  X(JMP_EQ_I32)             \
  X(JMP_NE_I32)             \
  X(JMP_LT_I32)             \
  X(JMP_LE_I32)             \
  X(JMP_LT_U32)             \
  X(JMP_LE_U32)             \
  X(JMP_LT_I32_IMM)         \
  X(JMP_GE_I32_IMM)         \
  X(JMP_LT_F32)             \
  X(JMP_NLT_F32)            \
  X(JMP_NLE_F32)            \
  X(FOR_I32_INC)            \
  X(FOR_I32_STEP)           \
  /* Group 2: Dynamic Tagged int31-Fast-Path Ops & Loops (0x31..0x41) */ \
  X(ADD_DYN)                \
  X(SUB_DYN)                \
  X(MUL_DYN)                \
  X(DIV_DYN)                \
  X(MOD_DYN)                \
  X(ADD_DYN_K)              \
  X(NEG_DYN)                \
  X(EQ_DYN)                 \
  X(JMP_EQ_DYN)             \
  X(JMP_NEQ_DYN)            \
  X(JMP_NLT_DYN)            \
  X(JMP_NLE_DYN)            \
  X(JMP_NLT_DYN_K)          \
  X(JMP_NGT_DYN_K)          \
  X(FOR_NUM_PREP)           \
  X(FOR_INT31_INC)          \
  X(FOR_RANGE_ITER)         \
  /* Group 3: Calls, Constructor Fusion, Fastcalls & Returns (0x42..0x52) */ \
  X(CALL_0)                 \
  X(CALL_1)                 \
  X(CALL_N)                 \
  X(CALL_SUPER)             \
  X(CALL_CTOR)              \
  X(CALL_DIRECT)            \
  X(CALL_DIRECT_MIXED)      \
  X(CALL_CTOR_TYPED)        \
  X(CALL_CLOSURE)           \
  X(TAIL_CALL)              \
  X(TAIL_CALL_DIRECT)       \
  X(FASTCALL)               \
  X(RETURN)                 \
  X(RETURN_RAW)             \
  X(RETURN_STRUCT)          \
  X(RETURN_NULL)            \
  X(RETURN_THIS)            \
  /* Group 4: Fields, Upvalues, Collections, Structs, Guards & Meta (0x53..0x6F) */ \
  X(GET_FIELD_THIS)         \
  X(SET_FIELD_THIS)         \
  X(GET_FIELD_OBJ)          \
  X(SET_FIELD_OBJ)          \
  X(GET_UPVAL)              \
  X(SET_UPVAL)              \
  X(CLOSE_UPVALS)           \
  X(GET_MODULE)             \
  X(SET_MODULE)             \
  X(LIST_NEW)               \
  X(LIST_GET)               \
  X(LIST_SET)               \
  X(LIST_ADD)               \
  X(TYPED_ARRAY_GET)        \
  X(TYPED_ARRAY_SET)        \
  X(MAP_NEW)                \
  X(MAP_GET)                \
  X(MAP_SET)                \
  X(STRUCT_COPY)            \
  X(STRUCT_LOAD)            \
  X(STRUCT_STORE)           \
  X(GUARD_NUM)              \
  X(GUARD_CLASS)            \
  X(BOX_RAW)                \
  X(IS_TYPE)                \
  X(CLOSURE)                \
  X(RANGE_NEW)              \
  X(STR_INTERP)             \
  X(META_DEF)

#define MW_ENUM_OP(name) MW_OP_##name,
typedef enum {
  MW_OP_LIST(MW_ENUM_OP)
  MW_OP_COUNT
} MwOpcode;
#undef MW_ENUM_OP

MW_STATIC_ASSERT(MW_OP_COUNT == 112, mw_opcode_count_is_112);

/* Sub-opcodes for CONV_RAW (C field) */
enum {
  MW_CONV_NEG_F32  = 0u,
  MW_CONV_ABS_F32  = 1u,
  MW_CONV_SQRT_F32 = 2u,
  MW_CONV_I32_F32  = 3u,
  MW_CONV_U32_F32  = 4u,
  MW_CONV_F32_I32  = 5u,
  MW_CONV_F32_U32  = 6u,
  MW_CONV_BIT_NOT  = 7u,
  MW_CONV_BOOL_NOT = 8u
};

/* Sub-opcodes for CMP_RAW (C field high bits / encoding) */
enum {
  MW_CMP_EQ_I32 = 0u,
  MW_CMP_NE_I32 = 1u,
  MW_CMP_LT_I32 = 2u,
  MW_CMP_LE_I32 = 3u,
  MW_CMP_LT_U32 = 4u,
  MW_CMP_LE_U32 = 5u,
  MW_CMP_EQ_F32 = 6u,
  MW_CMP_LT_F32 = 7u,
  MW_CMP_LE_F32 = 8u
};

/* Sub-opcodes for GUARD_NUM / BOX_RAW (C field) */
enum {
  MW_RAW_I32    = 0u,
  MW_RAW_U32    = 1u,
  MW_RAW_F32    = 2u,
  MW_RAW_BOOL   = 3u,
  MW_RAW_U8     = 4u,
  MW_RAW_STRUCT = 5u
};

/* Core fixed class IDs (0..15 reserved for built-in sealed/core classes) */
enum {
  MW_CLS_NULL     = 0u,
  MW_CLS_BOOL     = 1u,
  MW_CLS_NUM      = 2u,
  MW_CLS_STRING   = 3u,
  MW_CLS_LIST     = 4u,
  MW_CLS_MAP      = 5u,
  MW_CLS_RANGE    = 6u,
  MW_CLS_FN       = 7u,
  MW_CLS_FIBER    = 8u,
  MW_CLS_CLASS    = 9u,
  MW_CLS_OBJECT   = 10u,
  MW_CLS_SEQUENCE = 11u,
  MW_CLS_SYSTEM   = 12u,
  MW_CLS_BYTEBUF  = 13u,
  MW_CLS_CORE_END = 16u
};

/* Core fixed method symbol IDs (0..31 reserved for fast-path operator fallbacks) */
enum {
  MW_SYM_ADD            = 0u,  /* +(_) */
  MW_SYM_SUB            = 1u,  /* -(_) */
  MW_SYM_MUL            = 2u,  /* *(_) */
  MW_SYM_DIV            = 3u,  /* /(_) */
  MW_SYM_MOD            = 4u,  /* %(_) */
  MW_SYM_NEG            = 5u,  /* - */
  MW_SYM_EQ             = 6u,  /* ==(_) */
  MW_SYM_NEQ            = 7u,  /* !=(_) */
  MW_SYM_LT             = 8u,  /* <(_) */
  MW_SYM_LE             = 9u,  /* <=(_) */
  MW_SYM_GT             = 10u, /* >(_) */
  MW_SYM_GE             = 11u, /* >=(_) */
  MW_SYM_NOT            = 12u, /* ! */
  MW_SYM_BIT_AND        = 13u, /* &(_) */
  MW_SYM_BIT_OR         = 14u, /* |(_) */
  MW_SYM_BIT_XOR        = 15u, /* ^(_) */
  MW_SYM_BIT_NOT        = 16u, /* ~ */
  MW_SYM_BIT_SHL        = 17u, /* <<(_) */
  MW_SYM_BIT_SHR        = 18u, /* >>(_) */
  MW_SYM_SUBSCRIPT_GET  = 19u, /* [_] */
  MW_SYM_SUBSCRIPT_SET  = 20u, /* [_]=(_) */
  MW_SYM_ITERATE        = 21u, /* iterate(_) */
  MW_SYM_ITERATOR_VALUE = 22u, /* iteratorValue(_) */
  MW_SYM_TO_STRING      = 23u, /* toString */
  MW_SYM_ADD_ITEM       = 24u, /* add(_) */
  MW_SYM_COUNT          = 25u, /* count */
  MW_SYM_RANGE_INCL     = 26u, /* ..(_) */
  MW_SYM_RANGE_EXCL     = 27u, /* ...(_) */
  MW_SYM_IS             = 28u, /* is(_) */
  MW_SYM_PRINT          = 29u, /* print(_) */
  MW_SYM_CORE_BASE      = 32u
};

#endif /* MW_OPCODES_H */
