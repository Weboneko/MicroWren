#include "compiler/mw_compiler.h"

#if MW_OPT_COMPILER

/* ===========================================================================
 * Layer-1 Single-Pass Register Compiler (Wren 0.4 + Gradual Types)
 *
 * Inverted-Partition Register Allocation:
 *   Raw regs [0 .. max_raw - 1]  -> unboxed Int / U32 / U8 / Float / Bool / Struct fields
 *   Ref regs [max_raw .. max_regs - 1] -> GC-traced tagged MwValue slots
 *
 * During single-pass emission, ref indices are tagged with MW_REG_REF_BIT (0x80)
 * and relocated by `max_raw` in one O(N) finalization pass at function end.
 * =========================================================================== */

#define MW_REG_REF_BIT            0x80u
#define MW_REG_MAX_HALF           120u
#define MW_MAX_CODE_WORDS         4096u
#define MW_MAX_CONSTS             1024u
#define MW_MAX_UPVALS             256u
#define MW_MAX_CLASSES            64u
#define MW_MAX_CLASS_FIELDS_POOL  512u
#define MW_MAX_CLASS_METHODS_POOL 512u

/* MwCompLocal.flags */
#define MW_LOCAL_FLAG_CAPTURED    1u
#define MW_LOCAL_FLAG_SYNTH_THIS  2u

/* MwFnState.flags */
#define MW_FN_IS_CTOR             1u
#define MW_FN_DYNAMIC             2u
#define MW_FN_IS_STATIC           4u
#define MW_FN_IS_CLASS_METHOD     8u
#define MW_FN_IS_CLOSURE          16u
#define MW_FN_LOOP_IS_FOR         32u

/* MwClassCompInfo.flags */
#define MW_CLASS_COMP_FOREIGN     1u

/* MwModVarInfo.flags */
#define MW_MODVAR_DEFINED         1u

/* Exact Wren 0.4 Pratt Precedence Levels */
enum {
  MW_PREC_NONE          = 0,
  MW_PREC_LOWEST        = 1,
  MW_PREC_ASSIGNMENT    = 2,  /* =, ?: */
  MW_PREC_CONDITIONAL   = 3,  /* then-branch cap */
  MW_PREC_LOGICAL_OR    = 4,  /* || */
  MW_PREC_LOGICAL_AND   = 5,  /* && */
  MW_PREC_EQUALITY      = 6,  /* == != */
  MW_PREC_IS            = 7,  /* is, as */
  MW_PREC_COMPARISON    = 8,  /* < > <= >= */
  MW_PREC_BITWISE_OR    = 9,  /* | */
  MW_PREC_BITWISE_XOR   = 10, /* ^ */
  MW_PREC_BITWISE_AND   = 11, /* & */
  MW_PREC_BITWISE_SHIFT = 12, /* << >> */
  MW_PREC_RANGE         = 13, /* .. ... */
  MW_PREC_TERM          = 14, /* + - */
  MW_PREC_FACTOR        = 15, /* * / % */
  MW_PREC_UNARY         = 16, /* unary - ! ~ */
  MW_PREC_CALL          = 17, /* . () [] */
  MW_PREC_PRIMARY       = 18
};

typedef struct {
  uint32_t name_off;
  uint16_t name_len;
  MwTypeId type;
  uint8_t  reg;       /* Raw index (0..119) OR (MW_REG_REF_BIT | ref_idx) */
  uint8_t  slots;     /* 1 for scalar/ref, N for flattened value struct */
  int8_t   depth;
  uint8_t  flags;     /* MW_LOCAL_FLAG_* */
} MwCompLocal;

typedef struct {
  uint32_t name_off;
  uint16_t name_len;
  MwTypeId type;
  uint8_t  slot_off;  /* Register offset within flattened struct */
  uint8_t  pad_;
} MwStructFieldInfo;

typedef struct {
  uint32_t name_off;
  uint16_t name_len;
  uint16_t sym;
  MwTypeId ret_type;
  uint8_t  arity;
  uint8_t  kind;     /* 0=getter, 1=method */
} MwStructMethodInfo;

#define MW_MAX_STRUCT_METHODS 8u

typedef struct {
  uint32_t           name_off;
  uint16_t           name_len;
  uint16_t           cls_var_idx; /* Companion class module var for struct methods */
  uint8_t            field_count;
  uint8_t            total_slots;
  uint8_t            method_count;
  uint8_t            has_companion;
  MwStructFieldInfo  fields[MW_MAX_STRUCT_FIELDS];
  MwStructMethodInfo methods[MW_MAX_STRUCT_METHODS];
} MwStructInfo;

typedef struct {
  uint8_t  index;       /* Virtual reg in parent (resolved at parent finalize) or parent upval idx */
  uint8_t  owner_depth; /* Nesting depth of owning MwFnState (prevents nested closure aliasing!) */
  uint8_t  uv_slot;     /* Upvalue slot index 0..f->upval_count-1 within owning fn */
  uint8_t  flags;       /* bit0: is_local, bit1: is_raw */
  MwTypeId type;
} MwCompUpval;

typedef struct {
  uint32_t name_off;
  uint16_t name_len;
  uint16_t class_id;
  uint8_t  num_fields;
  uint8_t  flags;     /* MW_CLASS_COMP_FOREIGN */
  uint16_t pad_;
} MwClassCompInfo;

typedef struct {
  uint32_t name_off;
  uint16_t name_len;
  uint8_t  class_idx;
  uint8_t  field_idx;
} MwClassFieldEntry;

typedef struct {
  uint16_t sym;
  uint8_t  class_idx;
  uint8_t  is_meta;   /* 0 = instance method, 1 = static / constructor */
} MwClassMethodEntry;

typedef struct {
  uint32_t name_off;
  uint16_t name_len;
  MwTypeId type;
  uint16_t var_idx;
  uint16_t first_use_line;
  int8_t   static_cls_idx; /* -1 = normal module var; >= 0 = static field of class */
  uint8_t  flags;          /* MW_MODVAR_DEFINED */
} MwModVarInfo;

/* Lightweight per-function state on C stack: strictly <= 128 bytes! */
typedef struct MwFnState MwFnState;
struct MwFnState {
  MwFnState *parent;
  uint32_t   local_base;
  uint32_t   code_base;
  uint32_t   const_base;
  uint32_t   upval_base;
  uint32_t   method_name_off;
  uint16_t   method_name_len;
  uint16_t   entry_unchecked;
  uint16_t   owner_class_id;
  MwTypeId   ret_type;
  int32_t    loop_start_pc;
  int32_t    break_head;
  int32_t    continue_head;
  uint8_t    upval_count;
  uint8_t    next_raw;
  uint8_t    max_raw;
  uint8_t    next_ref;
  uint8_t    max_ref;
  uint8_t    arity;
  int8_t     scope_depth;
  uint8_t    flags;       /* MW_FN_* */
  int8_t     loop_depth;
  int8_t     class_idx;   /* Index into ctx->classes[], or -1 */
  uint8_t    method_kind; /* 0=getter, 1=method, 2=setter */
  uint8_t    fn_depth;    /* Nesting depth (0 = top-level) for flat upvals[] ownership */
};

MW_STATIC_ASSERT(sizeof(MwFnState) <= 128u, mw_fn_state_fits_tiny_c_stack);

/* Single shared compilation context (allocated inside arena —
 * never duplicated per nested function!). */
typedef struct {
  MwVM               *vm;
  MwLexer             lex;
  MwFnState          *fn;
  uint32_t            parse_depth;
  MwValue             module_val;
  MwRootScope         roots;

  /* Flat scratch arrays (sliced per nested MwFnState) */
  MwCompLocal         locals[MW_MAX_LOCALS];
  uint32_t            local_count;

  MwCompUpval         upvals[MW_MAX_UPVALS];
  uint32_t            upval_count;

  uint32_t            code[MW_MAX_CODE_WORDS];
#if MW_OPT_DEBUG_NAMES
  uint16_t            code_lines[MW_MAX_CODE_WORDS];
#endif
  uint32_t            code_count;

  MwValue             consts[MW_MAX_CONSTS];
  uint32_t            const_count;

  MwStructInfo        structs[MW_MAX_STRUCT_TYPES];
  uint32_t            struct_count;

  MwClassCompInfo     classes[MW_MAX_CLASSES];
  uint32_t            class_count;

  MwClassFieldEntry   class_fields[MW_MAX_CLASS_FIELDS_POOL];
  uint32_t            class_field_count;

  MwClassMethodEntry  class_methods[MW_MAX_CLASS_METHODS_POOL];
  uint32_t            class_method_count;

  MwModVarInfo        mod_vars[MW_MAX_MOD_VARS];
  uint32_t            mod_var_count;
} MwCompileCtx;

/* Expression descriptor returned by expression compiler */
typedef struct {
  uint8_t  reg;     /* Virtual reg (raw 0..119 OR MW_REG_REF_BIT | ref_idx) */
  uint8_t  slots;   /* 1 for scalar/ref, N for flattened value struct */
  bool     is_temp; /* True if reg can be freed after use */
  MwTypeId type;
} MwExp;

/* ---------------------------------------------------------------------------
 * Token & Error Helpers
 * --------------------------------------------------------------------------- */
static bool tok_eq_cstr(const MwCompileCtx *ctx, const MwToken *t, const char *lit) {
  size_t n = strlen(lit);
  return t->length == n && memcmp(ctx->lex.source + t->start, lit, n) == 0;
}

static bool is_local_name(const char *name, uint32_t len) {
  return len > 0u && name[0] >= 'a' && name[0] <= 'z';
}

static void comp_error_at(MwCompileCtx *ctx, int line, const char *msg) {
  if (!ctx->lex.has_error) {
    mw_lexer_error(&ctx->lex, line, msg);
  }
}

static void comp_error(MwCompileCtx *ctx, const char *msg) {
  comp_error_at(ctx, ctx->lex.current.line, msg);
}

static bool match_tok(MwCompileCtx *ctx, MwTokenType t) {
  if (ctx->lex.current.type != t) {
    return false;
  }
  mw_lexer_advance(&ctx->lex);
  return true;
}

static void consume_tok(MwCompileCtx *ctx, MwTokenType t, const char *err) {
  if (ctx->lex.current.type == t) {
    mw_lexer_advance(&ctx->lex);
    return;
  }
  comp_error(ctx, err);
}

static void ignore_newlines(MwCompileCtx *ctx) {
  while (match_tok(ctx, MW_TOK_LINE)) {}
}

static void consume_line(MwCompileCtx *ctx, const char *err) {
  consume_tok(ctx, MW_TOK_LINE, err);
  ignore_newlines(ctx);
}

static void check_ident_len(MwCompileCtx *ctx, const MwToken *t, const char *err) {
  if (t->length > MW_MAX_IDENT_LEN) {
    comp_error_at(ctx, t->line, err);
  }
}

/* ---------------------------------------------------------------------------
 * Virtual Register & Bytecode Emission Helpers
 * --------------------------------------------------------------------------- */
static uint8_t alloc_raw_regs(MwCompileCtx *ctx, uint8_t n) {
  MwFnState *f = ctx->fn;
  if ((uint32_t)f->next_raw + n > MW_REG_MAX_HALF) {
    comp_error(ctx, "Too many raw registers in function.");
    return 0u;
  }
  uint8_t r = f->next_raw;
  f->next_raw = (uint8_t)(f->next_raw + n);
  if (f->next_raw > f->max_raw) {
    f->max_raw = f->next_raw;
  }
  return r;
}

static uint8_t alloc_ref_reg(MwCompileCtx *ctx) {
  MwFnState *f = ctx->fn;
  if (f->next_ref >= MW_REG_MAX_HALF) {
    comp_error(ctx, "Too many registers in function.");
    return MW_REG_REF_BIT;
  }
  uint8_t r = f->next_ref++;
  if (f->next_ref > f->max_ref) {
    f->max_ref = f->next_ref;
  }
  return (uint8_t)(MW_REG_REF_BIT | r);
}

static void free_exp(MwCompileCtx *ctx, MwExp e) {
  if (!e.is_temp) {
    return;
  }
  MwFnState *f = ctx->fn;
  if ((e.reg & MW_REG_REF_BIT) != 0u) {
    uint8_t r = (uint8_t)(e.reg & 0x7Fu);
    if ((uint8_t)(r + e.slots) == f->next_ref) {
      f->next_ref = r;
    }
  } else {
    if ((uint8_t)(e.reg + e.slots) == f->next_raw) {
      f->next_raw = e.reg;
    }
  }
}

static uint32_t emit_word(MwCompileCtx *ctx, uint32_t word) {
  if (ctx->code_count >= MW_MAX_CODE_WORDS) {
    comp_error(ctx, "Function bytecode exceeds compiler limit.");
    return 0u;
  }
  uint32_t pc = ctx->code_count - ctx->fn->code_base;
#if MW_OPT_DEBUG_NAMES
  int ln = (ctx->lex.previous.line > 0) ? ctx->lex.previous.line : ctx->lex.current.line;
  if (ln < 1) { ln = 1; }
  if (ln > 65535) { ln = 65535; }
  ctx->code_lines[ctx->code_count] = (uint16_t)ln;
#endif
  ctx->code[ctx->code_count++] = word;
  return pc;
}

static uint16_t add_const_raw(MwCompileCtx *ctx, MwValue v) {
  if (ctx->const_count >= MW_MAX_CONSTS) {
    comp_error(ctx, "Too many constants.");
    return 0u;
  }
  uint16_t idx = (uint16_t)(ctx->const_count - ctx->fn->const_base);
  ctx->consts[ctx->const_count++] = v;
  return idx;
}

static uint16_t add_const(MwCompileCtx *ctx, MwValue v) {
  uint32_t base = ctx->fn->const_base;
  for (uint32_t i = base; i < ctx->const_count; i++) {
    if (ctx->consts[i] == v) {
      return (uint16_t)(i - base);
    }
  }
  return add_const_raw(ctx, v);
}

/* Patch virtual register indices (bit 7 = ref reg -> offset by max_raw) in one linear pass! */
static uint8_t resolve_vreg(uint8_t vr, uint8_t num_raw) {
  if ((vr & MW_REG_REF_BIT) != 0u) {
    return (uint8_t)(num_raw + (vr & 0x7Fu));
  }
  return vr;
}

static void finalize_fn_vregs(uint32_t *code, uint32_t len, uint8_t num_raw) {
  uint32_t i = 0u;
  while (i < len) {
    uint32_t insn = code[i];
    MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
    uint8_t a = (uint8_t)MW_INSN_A(insn);
    uint8_t b = (uint8_t)MW_INSN_B(insn);
    uint8_t c = (uint8_t)MW_INSN_C(insn);
    uint16_t d = (uint16_t)MW_INSN_D(insn);
    bool has_aux = false;

    switch (op) {
      case MW_OP_NOP:
      case MW_OP_JMP:
        break;

      /* A = reg, D = imm/const/jump/sym */
      case MW_OP_LOAD_INT31:
      case MW_OP_LOAD_I32_IMM:
      case MW_OP_LOAD_K:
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
      case MW_OP_CALL_0:
      case MW_OP_CALL_1:
      case MW_OP_CALL_SUPER:
      case MW_OP_CALL_CTOR:
      case MW_OP_TAIL_CALL:
      case MW_OP_GET_MODULE:
      case MW_OP_SET_MODULE:
      case MW_OP_GUARD_CLASS:
      case MW_OP_CLOSURE:
        code[i] = mw_enc_ad((uint8_t)op, resolve_vreg(a, num_raw), d);
        break;

      case MW_OP_LOAD_RAW_AUX:
      case MW_OP_CALL_N:
        code[i] = mw_enc_ad((uint8_t)op, resolve_vreg(a, num_raw), d);
        has_aux = true;
        break;

      /* A = reg, B = imm, C = imm */
      case MW_OP_LOAD_NULL:
      case MW_OP_LOAD_BOOL:
      case MW_OP_RETURN:
      case MW_OP_RETURN_RAW:
      case MW_OP_RETURN_STRUCT:
      case MW_OP_RETURN_NULL:
      case MW_OP_RETURN_THIS:
      case MW_OP_GET_UPVAL:
      case MW_OP_SET_UPVAL:
      case MW_OP_CLOSE_UPVALS:
      case MW_OP_MAP_NEW:
      case MW_OP_JMP_LT_I32_IMM:
      case MW_OP_JMP_GE_I32_IMM:
      case MW_OP_JMP_NLT_DYN_K:
      case MW_OP_JMP_NGT_DYN_K:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), b, c);
        break;

      case MW_OP_GET_FIELD_THIS:
      case MW_OP_SET_FIELD_THIS:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), b, resolve_vreg(c, num_raw));
        break;

      /* A = reg, B = reg, C = imm */
      case MW_OP_MOV:
      case MW_OP_NOT_DYN:
      case MW_OP_NEG_I32:
      case MW_OP_NEG_DYN:
      case MW_OP_ADD_I32_IMM:
      case MW_OP_ADD_DYN_K:
      case MW_OP_BIT_SHIFT_IMM:
      case MW_OP_CONV_RAW:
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
      case MW_OP_CALL_DIRECT:
      case MW_OP_TAIL_CALL_DIRECT:
      case MW_OP_FASTCALL:
      case MW_OP_GET_FIELD_OBJ:
      case MW_OP_SET_FIELD_OBJ:
      case MW_OP_LIST_NEW:
      case MW_OP_LIST_ADD:
      case MW_OP_STRUCT_COPY:
      case MW_OP_STRUCT_LOAD:
      case MW_OP_STRUCT_STORE:
      case MW_OP_GUARD_NUM:
      case MW_OP_BOX_RAW:
      case MW_OP_RANGE_NEW:
      case MW_OP_STR_INTERP:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), resolve_vreg(b, num_raw), c);
        break;

      case MW_OP_CALL_CTOR_TYPED:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), resolve_vreg(b, num_raw), c);
        has_aux = true;
        break;

      /* A = reg, B = reg, C = reg */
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
      case MW_OP_ADD_DYN:
      case MW_OP_SUB_DYN:
      case MW_OP_MUL_DYN:
      case MW_OP_DIV_DYN:
      case MW_OP_MOD_DYN:
      case MW_OP_EQ_DYN:
      case MW_OP_LIST_GET:
      case MW_OP_LIST_SET:
      case MW_OP_TYPED_ARRAY_GET:
      case MW_OP_TYPED_ARRAY_SET:
      case MW_OP_MAP_GET:
      case MW_OP_MAP_SET:
      case MW_OP_IS_TYPE:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), resolve_vreg(b, num_raw),
                             resolve_vreg(c, num_raw));
        break;

      case MW_OP_CMP_RAW:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), resolve_vreg(b, num_raw),
                             resolve_vreg(c, num_raw));
        has_aux = true;
        break;

      case MW_OP_CALL_CLOSURE:
        code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), b, resolve_vreg(c, num_raw));
        break;

      case MW_OP_CALL_DIRECT_MIXED:
        has_aux = true;
        break;

      case MW_OP_META_DEF:
        if (c == 0u) {
          uint8_t rb = (b == 0xFFu) ? 0xFFu : resolve_vreg(b, num_raw);
          code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), rb, c);
        } else if (c == 4u) {
          /* META_DEF_IMPORT_VAR: a = dst_reg, b = mod_reg, aux = var_name_kidx */
          code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), resolve_vreg(b, num_raw), c);
        } else {
          /* c == 1 (BIND_METHOD), c == 2 (TYPED_LIST), c == 3 (IMPORT): b is immediate */
          code[i] = mw_enc_abc((uint8_t)op, resolve_vreg(a, num_raw), b, c);
        }
        has_aux = true;
        break;

      default:
        break;
    }
    i += has_aux ? 2u : 1u;
  }
}

/* ---------------------------------------------------------------------------
 * Type Parsing & Coercion (Gradual Types + Structs + Nullable T?)
 * --------------------------------------------------------------------------- */
static MwStructInfo *find_struct(MwCompileCtx *ctx, const char *name, uint32_t len, uint32_t *out_idx) {
  for (uint32_t i = 0u; i < ctx->struct_count; i++) {
    if (ctx->structs[i].name_len == len &&
        memcmp(ctx->lex.source + ctx->structs[i].name_off, name, len) == 0) {
      if (out_idx != NULL) { *out_idx = i; }
      return &ctx->structs[i];
    }
  }
  return NULL;
}

static uint8_t type_slots(const MwCompileCtx *ctx, MwTypeId t) {
  if (mw_type_is_struct(t)) {
    uint32_t idx = (uint32_t)(t - MW_TYPE_ID_STRUCT_BASE);
    if (idx < ctx->struct_count) {
      return ctx->structs[idx].total_slots;
    }
  }
  return 1u;
}

static MwModVarInfo *find_mod_var(MwCompileCtx *ctx, const char *name, uint32_t len);
static MwModVarInfo *add_mod_var(MwCompileCtx *ctx, uint32_t name_off, uint16_t name_len,
                                 MwTypeId type, bool is_def, int line);

static MwTypeId parse_type_expr(MwCompileCtx *ctx) {
  MwTypeId base = MW_TYPE_ID_ANY;
  if (ctx->lex.current.type == MW_TOK_LEFT_PAREN) {
    /* Function type syntax: `(T1, T2) -> R` or `() -> R` */
    mw_lexer_advance(&ctx->lex);
    ignore_newlines(ctx);
    if (ctx->lex.current.type != MW_TOK_RIGHT_PAREN) {
      do {
        ignore_newlines(ctx);
        (void)parse_type_expr(ctx);
        ignore_newlines(ctx);
      } while (match_tok(ctx, MW_TOK_COMMA));
    }
    consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after function type parameters.");
    consume_tok(ctx, MW_TOK_ARROW, "Expect '->' in function type.");
    (void)parse_type_expr(ctx);
    base = MW_TYPE_ID_FN;
  } else if (ctx->lex.current.type == MW_TOK_NAME) {
    MwToken t = ctx->lex.current;
    mw_lexer_advance(&ctx->lex);
    if (tok_eq_cstr(ctx, &t, "Any"))             { base = MW_TYPE_ID_ANY; }
    else if (tok_eq_cstr(ctx, &t, "Void"))       { base = MW_TYPE_ID_VOID; }
    else if (tok_eq_cstr(ctx, &t, "Null"))       { base = MW_TYPE_ID_NULL; }
    else if (tok_eq_cstr(ctx, &t, "Bool"))       { base = MW_TYPE_ID_BOOL; }
    else if (tok_eq_cstr(ctx, &t, "Int"))        { base = MW_TYPE_ID_INT; }
    else if (tok_eq_cstr(ctx, &t, "U32"))        { base = MW_TYPE_ID_U32; }
    else if (tok_eq_cstr(ctx, &t, "U8"))         { base = MW_TYPE_ID_U8; }
    else if (tok_eq_cstr(ctx, &t, "Float"))      { base = MW_TYPE_ID_FLOAT; }
    else if (tok_eq_cstr(ctx, &t, "Num"))        { base = MW_TYPE_ID_NUM; }
    else if (tok_eq_cstr(ctx, &t, "String"))     { base = MW_TYPE_ID_STRING; }
    else if (tok_eq_cstr(ctx, &t, "List"))       { base = MW_TYPE_ID_LIST; }
    else if (tok_eq_cstr(ctx, &t, "Map"))        { base = MW_TYPE_ID_MAP; }
    else if (tok_eq_cstr(ctx, &t, "Range"))      { base = MW_TYPE_ID_RANGE; }
    else if (tok_eq_cstr(ctx, &t, "ByteBuffer")) { base = MW_TYPE_ID_BYTEBUF; }
    else if (tok_eq_cstr(ctx, &t, "Fn"))         { base = MW_TYPE_ID_FN; }
    else {
      uint32_t sidx = 0u;
      if (find_struct(ctx, ctx->lex.source + t.start, t.length, &sidx) != NULL) {
        base = (MwTypeId)(MW_TYPE_ID_STRUCT_BASE + sidx);
      } else {
        /* User-defined class name -> bind to module var for runtime IS_TYPE guard! */
        MwModVarInfo *mv = find_mod_var(ctx, ctx->lex.source + t.start, t.length);
        if (mv == NULL && !is_local_name(ctx->lex.source + t.start, t.length)) {
          mv = add_mod_var(ctx, t.start, (uint16_t)t.length, MW_TYPE_ID_ANY, false, t.line);
        }
        if (mv != NULL && mv->var_idx < 0x3E00u) {
          base = (MwTypeId)(MW_TYPE_ID_CLASS_BASE + mv->var_idx);
        } else {
          base = MW_TYPE_ID_ANY;
        }
      }
    }
    /* Optional generic arguments `<T, ...>` (specializes List<Int/U32/U8/Float>!) */
    if (match_tok(ctx, MW_TOK_LT)) {
      MwTypeId arg0 = MW_TYPE_ID_ANY;
      uint32_t arg_idx = 0u;
      do {
        MwTypeId ga = parse_type_expr(ctx);
        if (arg_idx == 0u) { arg0 = ga; }
        arg_idx++;
      } while (match_tok(ctx, MW_TOK_COMMA));
      if (ctx->lex.current.type == MW_TOK_GTGT) {
        /* Split `>>` in O(1) for nested `List<List<Int>>`! */
        ctx->lex.current.type = MW_TOK_GT;
      } else {
        consume_tok(ctx, MW_TOK_GT, "Expect '>' after generic type arguments.");
      }
#if MW_OPT_TYPED_LISTS
      if (base == MW_TYPE_ID_LIST && arg_idx == 1u) {
        if (arg0 == MW_TYPE_ID_INT)        { base = MW_TYPE_ID_LIST_I32; }
        else if (arg0 == MW_TYPE_ID_U32)   { base = MW_TYPE_ID_LIST_U32; }
        else if (arg0 == MW_TYPE_ID_U8)    { base = MW_TYPE_ID_LIST_U8; }
        else if (arg0 == MW_TYPE_ID_FLOAT) { base = MW_TYPE_ID_LIST_F32; }
      }
#else
      MW_UNUSED(arg0);
#endif
    }
  } else {
    comp_error(ctx, "Expect type name.");
  }
  if (match_tok(ctx, MW_TOK_QUESTION)) {
    if (base == MW_TYPE_ID_VOID || base == MW_TYPE_ID_ANY || base == MW_TYPE_ID_NULL) {
      comp_error(ctx, "Cannot make this type nullable.");
    } else {
      base = (MwTypeId)(base | MW_TYPE_FLAG_NULLABLE);
    }
  }
  return base;
}

static uint16_t type_id_to_core_cid(MwTypeId t) {
  MwTypeId b = (MwTypeId)(t & ~MW_TYPE_FLAG_NULLABLE);
  switch (b) {
    case MW_TYPE_ID_BOOL:     return MW_CLS_BOOL;
    case MW_TYPE_ID_INT:
    case MW_TYPE_ID_U32:
    case MW_TYPE_ID_U8:
    case MW_TYPE_ID_FLOAT:
    case MW_TYPE_ID_NUM:      return MW_CLS_NUM;
    case MW_TYPE_ID_STRING:   return MW_CLS_STRING;
    case MW_TYPE_ID_LIST:
    case MW_TYPE_ID_LIST_I32:
    case MW_TYPE_ID_LIST_U32:
    case MW_TYPE_ID_LIST_U8:
    case MW_TYPE_ID_LIST_F32: return MW_CLS_LIST;
    case MW_TYPE_ID_MAP:      return MW_CLS_MAP;
    case MW_TYPE_ID_RANGE:    return MW_CLS_RANGE;
    case MW_TYPE_ID_BYTEBUF:  return MW_CLS_BYTEBUF;
    case MW_TYPE_ID_FN:       return MW_CLS_FN;
    default:                  return 0xFFFFu;
  }
}

static void emit_ref_type_guard(MwCompileCtx *ctx, uint8_t reg, MwTypeId type) {
  bool nullable = (type & MW_TYPE_FLAG_NULLABLE) != 0u;
  MwTypeId base = (MwTypeId)(type & ~MW_TYPE_FLAG_NULLABLE);
  if (base == MW_TYPE_ID_ANY || base == MW_TYPE_ID_VOID || base == MW_TYPE_ID_NULL) {
    return;
  }
  uint16_t cid = type_id_to_core_cid(base);
  if (cid != 0xFFFFu) {
    uint16_t d = (uint16_t)(cid | (nullable ? 0x8000u : 0x0000u));
    emit_word(ctx, mw_enc_ad(MW_OP_GUARD_CLASS, reg, d));
    return;
  }
  if (mw_type_is_user_class(base)) {
    uint16_t mv_idx = (uint16_t)(base - MW_TYPE_ID_CLASS_BASE);
    uint32_t jnull_pc = 0u;
    if (nullable) {
      jnull_pc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_NULL, reg, 0));
    }
    uint8_t cls_r = alloc_ref_reg(ctx);
    uint8_t ok_r = alloc_ref_reg(ctx);
    emit_word(ctx, mw_enc_ad(MW_OP_GET_MODULE, cls_r, mv_idx));
    emit_word(ctx, mw_enc_abc(MW_OP_IS_TYPE, ok_r, reg, cls_r));
    uint32_t jok_pc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_TRUE, ok_r, 0));
    /* Guaranteed runtime TypeError via impossible class ID 0x7FFF */
    emit_word(ctx, mw_enc_ad(MW_OP_GUARD_CLASS, reg, 0x7FFFu));
    uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
    ctx->code[ctx->fn->code_base + jok_pc] =
        mw_enc_asd(MW_OP_JMP_TRUE, ok_r, (int16_t)(end_pc - jok_pc - 1u));
    if (nullable) {
      ctx->code[ctx->fn->code_base + jnull_pc] =
          mw_enc_asd(MW_OP_JMP_NULL, reg, (int16_t)(end_pc - jnull_pc - 1u));
    }
    MwExp e_ok = { ok_r, 1u, true, MW_TYPE_ID_ANY };
    MwExp e_cls = { cls_r, 1u, true, MW_TYPE_ID_ANY };
    free_exp(ctx, e_ok);
    free_exp(ctx, e_cls);
  }
}

static MwExp coerce_to_tagged(MwCompileCtx *ctx, MwExp e) {
  if ((e.reg & MW_REG_REF_BIT) != 0u) {
    return e;
  }
  uint8_t dst = alloc_ref_reg(ctx);
  uint8_t kind = MW_RAW_I32;
  if (mw_type_is_struct(e.type)) {
    uint8_t slots = e.slots;
    if (slots == 0u) { slots = 1u; }
    kind = (uint8_t)(0x80u | ((slots - 1u) & 0x7Fu));
  }
  else if (e.type == MW_TYPE_ID_U32)       { kind = MW_RAW_U32; }
  else if (e.type == MW_TYPE_ID_U8)   { kind = MW_RAW_U8; }
  else if (e.type == MW_TYPE_ID_FLOAT){ kind = MW_RAW_F32; }
  else if (e.type == MW_TYPE_ID_BOOL) { kind = MW_RAW_BOOL; }
  emit_word(ctx, mw_enc_abc(MW_OP_BOX_RAW, dst, e.reg, kind));
  free_exp(ctx, e);
  MwExp out = { dst, 1u, true, MW_TYPE_ID_ANY };
  return out;
}

static MwExp coerce_to_type(MwCompileCtx *ctx, MwExp e, MwTypeId target) {
  if (target == MW_TYPE_ID_ANY) {
    return coerce_to_tagged(ctx, e);
  }
  if (e.type == target) {
    return e;
  }
  if (mw_type_is_struct(target)) {
    uint8_t slots = type_slots(ctx, target);
    if ((e.reg & MW_REG_REF_BIT) != 0u) {
      uint8_t dst = alloc_raw_regs(ctx, slots);
      uint8_t kind = (uint8_t)(0x80u | ((slots - 1u) & 0x7Fu));
      emit_word(ctx, mw_enc_abc(MW_OP_GUARD_NUM, dst, e.reg, kind));
      free_exp(ctx, e);
      MwExp out = { dst, slots, true, target };
      return out;
    }
    return e;
  }
  if (mw_type_is_raw_scalar(target)) {
    uint8_t dst = alloc_raw_regs(ctx, 1u);
    if ((e.reg & MW_REG_REF_BIT) != 0u) {
      /* Guard & unbox dynamic tagged value into raw scalar! */
      uint8_t kind = MW_RAW_I32;
      if (target == MW_TYPE_ID_U32)        { kind = MW_RAW_U32; }
      else if (target == MW_TYPE_ID_U8)    { kind = MW_RAW_U8; }
      else if (target == MW_TYPE_ID_FLOAT) { kind = MW_RAW_F32; }
      else if (target == MW_TYPE_ID_BOOL)  { kind = MW_RAW_BOOL; }
      emit_word(ctx, mw_enc_abc(MW_OP_GUARD_NUM, dst, e.reg, kind));
    } else if (target == MW_TYPE_ID_FLOAT && (e.type == MW_TYPE_ID_INT || e.type == MW_TYPE_ID_U8)) {
      emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, dst, e.reg, MW_CONV_I32_F32));
    } else if (target == MW_TYPE_ID_FLOAT && e.type == MW_TYPE_ID_U32) {
      emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, dst, e.reg, MW_CONV_U32_F32));
    } else if ((target == MW_TYPE_ID_INT || target == MW_TYPE_ID_U8) && e.type == MW_TYPE_ID_FLOAT) {
      emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, dst, e.reg, MW_CONV_F32_I32));
    } else if (target == MW_TYPE_ID_U32 && e.type == MW_TYPE_ID_FLOAT) {
      emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, dst, e.reg, MW_CONV_F32_U32));
    } else {
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, dst, e.reg, 0u));
    }
    free_exp(ctx, e);
    MwExp out = { dst, 1u, true, target };
    return out;
  }
  MwExp tagged = coerce_to_tagged(ctx, e);
  emit_ref_type_guard(ctx, tagged.reg, target);
  tagged.type = target;
  return tagged;
}

/* ---------------------------------------------------------------------------
 * Scope, Upvalue Closing & Variable Resolution
 * --------------------------------------------------------------------------- */
static MwFnState *enclosing_method(MwFnState *f) {
  MwFnState *cur = f;
  while (cur != NULL && (cur->flags & MW_FN_IS_CLOSURE) != 0u) {
    cur = cur->parent;
  }
  if (cur != NULL && (cur->flags & MW_FN_IS_CLASS_METHOD) != 0u) {
    return cur;
  }
  return NULL;
}

static MwCompLocal *find_local(MwCompileCtx *ctx, const char *name, uint32_t len) {
  for (int32_t i = (int32_t)ctx->local_count - 1; i >= (int32_t)ctx->fn->local_base; i--) {
    MwCompLocal *l = &ctx->locals[i];
    if ((l->flags & MW_LOCAL_FLAG_SYNTH_THIS) != 0u) {
      continue;
    }
    if (l->name_len == len && memcmp(ctx->lex.source + l->name_off, name, len) == 0) {
      return l;
    }
  }
  return NULL;
}

static bool has_local_in_current_scope(MwCompileCtx *ctx, const char *name, uint32_t len) {
  for (int32_t i = (int32_t)ctx->local_count - 1; i >= (int32_t)ctx->fn->local_base; i--) {
    MwCompLocal *l = &ctx->locals[i];
    if (l->depth < ctx->fn->scope_depth) {
      break;
    }
    if ((l->flags & MW_LOCAL_FLAG_SYNTH_THIS) != 0u) {
      continue;
    }
    if (l->name_len == len && memcmp(ctx->lex.source + l->name_off, name, len) == 0) {
      return true;
    }
  }
  return false;
}

static MwModVarInfo *find_mod_var(MwCompileCtx *ctx, const char *name, uint32_t len) {
  for (uint32_t i = 0u; i < ctx->mod_var_count; i++) {
    if (ctx->mod_vars[i].static_cls_idx < 0 &&
        ctx->mod_vars[i].name_len == len &&
        memcmp(ctx->lex.source + ctx->mod_vars[i].name_off, name, len) == 0) {
      return &ctx->mod_vars[i];
    }
  }
  return NULL;
}

static uint8_t add_local(MwCompileCtx *ctx, uint32_t name_off, uint16_t name_len, MwTypeId type) {
  if (name_len > MW_MAX_IDENT_LEN) {
    comp_error(ctx, "Variable name cannot be longer than 64 characters.");
    return MW_REG_REF_BIT;
  }
  if (has_local_in_current_scope(ctx, ctx->lex.source + name_off, name_len)) {
    comp_error(ctx, "Variable is already declared in this scope.");
    return MW_REG_REF_BIT;
  }
  if (ctx->local_count >= MW_MAX_LOCALS) {
    comp_error(ctx, "Too many local variables.");
    return MW_REG_REF_BIT;
  }
  uint8_t slots = type_slots(ctx, type);
  uint8_t reg;
  if (mw_type_is_raw_scalar(type) || mw_type_is_struct(type)) {
    reg = alloc_raw_regs(ctx, slots);
  } else {
    reg = alloc_ref_reg(ctx);
  }
  MwCompLocal *l = &ctx->locals[ctx->local_count++];
  l->name_off = name_off;
  l->name_len = name_len;
  l->type = type;
  l->reg = reg;
  l->slots = slots;
  l->depth = ctx->fn->scope_depth;
  l->flags = 0u;
  return reg;
}

static void close_captured_locals_above(MwCompileCtx *ctx, int8_t min_depth) {
  MwFnState *f = ctx->fn;
  uint8_t min_ref_idx = 0xFFu;
  uint8_t min_raw_idx = 0xFFu;
  for (int32_t i = (int32_t)ctx->local_count - 1; i >= (int32_t)f->local_base; i--) {
    const MwCompLocal *l = &ctx->locals[i];
    if (l->depth <= min_depth) {
      break;
    }
    if ((l->flags & MW_LOCAL_FLAG_CAPTURED) != 0u) {
      if ((l->reg & MW_REG_REF_BIT) != 0u) {
        uint8_t r = (uint8_t)(l->reg & 0x7Fu);
        if (r < min_ref_idx) {
          min_ref_idx = r;
        }
      } else {
        if (l->reg < min_raw_idx) {
          min_raw_idx = l->reg;
        }
      }
    }
  }
  if (min_ref_idx != 0xFFu) {
    emit_word(ctx, mw_enc_abc(MW_OP_CLOSE_UPVALS, (uint8_t)(MW_REG_REF_BIT | min_ref_idx), 0u, 0u));
  }
  if (min_raw_idx != 0xFFu) {
    emit_word(ctx, mw_enc_abc(MW_OP_CLOSE_UPVALS, min_raw_idx, 0u, 0u));
  }
}

static void pop_scope(MwCompileCtx *ctx) {
  MwFnState *f = ctx->fn;
  close_captured_locals_above(ctx, (int8_t)(f->scope_depth - 1));
  while (ctx->local_count > f->local_base &&
         ctx->locals[ctx->local_count - 1u].depth == f->scope_depth) {
    MwCompLocal *l = &ctx->locals[--ctx->local_count];
    if ((l->reg & MW_REG_REF_BIT) != 0u) {
      uint8_t r = (uint8_t)(l->reg & 0x7Fu);
      if ((uint8_t)(r + l->slots) == f->next_ref) {
        f->next_ref = r;
      }
    } else {
      if ((uint8_t)(l->reg + l->slots) == f->next_raw) {
        f->next_raw = l->reg;
      }
    }
  }
  f->scope_depth--;
}

/* ---------------------------------------------------------------------------
 * Method Signature Interning (Aligned 100% with Core Fixed Symbols 0..29)
 * --------------------------------------------------------------------------- */
static uint16_t intern_raw_sig(MwCompileCtx *ctx, const char *sig, size_t pos) {
  /* Map all 30 fixed core symbols (0..29) */
  if (pos == 1u) {
    if (sig[0] == '-') { return MW_SYM_NEG; }
    if (sig[0] == '!') { return MW_SYM_NOT; }
    if (sig[0] == '~') { return MW_SYM_BIT_NOT; }
  } else if (pos == 3u) {
    if (memcmp(sig, "[_]", 3u) == 0) { return MW_SYM_SUBSCRIPT_GET; }
  } else if (pos == 4u) {
    if (memcmp(sig, "+(_)", 4u) == 0) { return MW_SYM_ADD; }
    if (memcmp(sig, "-(_)", 4u) == 0) { return MW_SYM_SUB; }
    if (memcmp(sig, "*(_)", 4u) == 0) { return MW_SYM_MUL; }
    if (memcmp(sig, "/(_)", 4u) == 0) { return MW_SYM_DIV; }
    if (memcmp(sig, "%(_)", 4u) == 0) { return MW_SYM_MOD; }
    if (memcmp(sig, "<(_)", 4u) == 0) { return MW_SYM_LT; }
    if (memcmp(sig, ">(_)", 4u) == 0) { return MW_SYM_GT; }
    if (memcmp(sig, "&(_)", 4u) == 0) { return MW_SYM_BIT_AND; }
    if (memcmp(sig, "|(_)", 4u) == 0) { return MW_SYM_BIT_OR; }
    if (memcmp(sig, "^(_)", 4u) == 0) { return MW_SYM_BIT_XOR; }
  } else if (pos == 5u) {
    if (memcmp(sig, "==(_)", 5u) == 0) { return MW_SYM_EQ; }
    if (memcmp(sig, "!=(_)", 5u) == 0) { return MW_SYM_NEQ; }
    if (memcmp(sig, "<=(_)", 5u) == 0) { return MW_SYM_LE; }
    if (memcmp(sig, ">=(_)", 5u) == 0) { return MW_SYM_GE; }
    if (memcmp(sig, "<<(_)", 5u) == 0) { return MW_SYM_BIT_SHL; }
    if (memcmp(sig, ">>(_)", 5u) == 0) { return MW_SYM_BIT_SHR; }
    if (memcmp(sig, "..(_)", 5u) == 0) { return MW_SYM_RANGE_INCL; }
    if (memcmp(sig, "is(_)", 5u) == 0) { return MW_SYM_IS; }
    if (memcmp(sig, "count", 5u) == 0) { return MW_SYM_COUNT; }
  } else if (pos == 6u) {
    if (memcmp(sig, "...(_)", 6u) == 0) { return MW_SYM_RANGE_EXCL; }
    if (memcmp(sig, "add(_)", 6u) == 0) { return MW_SYM_ADD_ITEM; }
  } else if (pos == 7u) {
    if (memcmp(sig, "[_]=(_)", 7u) == 0) { return MW_SYM_SUBSCRIPT_SET; }
  } else if (pos == 8u) {
    if (memcmp(sig, "toString", 8u) == 0) { return MW_SYM_TO_STRING; }
    if (memcmp(sig, "print(_)", 8u) == 0) { return MW_SYM_PRINT; }
  } else if (pos == 10u) {
    if (memcmp(sig, "iterate(_)", 10u) == 0) { return MW_SYM_ITERATE; }
  } else if (pos == 16u) {
    if (memcmp(sig, "iteratorValue(_)", 16u) == 0) { return MW_SYM_ITERATOR_VALUE; }
  }

  uint16_t sym = 0u;
  if (!mw_intern_symbol(ctx->vm, (const uint8_t *)sig, pos, &sym)) {
    ctx->lex.has_oom = true;
  }
  return sym;
}

static uint16_t intern_method_sig(MwCompileCtx *ctx, const char *name, uint32_t name_len,
                                  uint8_t kind, uint8_t arity) {
  /* kind: 0 = getter/unary ("name"), 1 = method ("name()" / "name(_,_)"), 2 = setter ("name=(_)") */
  char sig[128];
  size_t pos = 0u;
  if (name_len > MW_MAX_IDENT_LEN) { name_len = MW_MAX_IDENT_LEN; }
  memcpy(sig, name, name_len);
  pos = name_len;
  if (kind == 2u) {
    memcpy(sig + pos, "=(_)", 4u);
    pos += 4u;
  } else if (kind == 1u) {
    sig[pos++] = '(';
    for (uint8_t i = 0u; i < arity; i++) {
      if (i > 0u) { sig[pos++] = ','; }
      sig[pos++] = '_';
    }
    sig[pos++] = ')';
  }
  sig[pos] = '\0';
  return intern_raw_sig(ctx, sig, pos);
}

static uint16_t intern_subscript_sig(MwCompileCtx *ctx, uint8_t num_indices, bool is_setter) {
  char sig[64];
  size_t pos = 0u;
  sig[pos++] = '[';
  for (uint8_t i = 0u; i < num_indices; i++) {
    if (i > 0u) { sig[pos++] = ','; }
    sig[pos++] = '_';
  }
  sig[pos++] = ']';
  if (is_setter) {
    memcpy(sig + pos, "=(_)", 4u);
    pos += 4u;
  }
  sig[pos] = '\0';
  return intern_raw_sig(ctx, sig, pos);
}

static bool lookup_core_class_id(const MwCompileCtx *ctx, const MwToken *t, uint16_t *out_cid) {
  if (tok_eq_cstr(ctx, t, "Object"))     { *out_cid = MW_CLS_OBJECT; return true; }
  if (tok_eq_cstr(ctx, t, "Class"))      { *out_cid = MW_CLS_CLASS; return true; }
  if (tok_eq_cstr(ctx, t, "Bool"))       { *out_cid = MW_CLS_BOOL; return true; }
  if (tok_eq_cstr(ctx, t, "Null"))       { *out_cid = MW_CLS_NULL; return true; }
  if (tok_eq_cstr(ctx, t, "Num"))        { *out_cid = MW_CLS_NUM; return true; }
  if (tok_eq_cstr(ctx, t, "Sequence"))   { *out_cid = MW_CLS_SEQUENCE; return true; }
  if (tok_eq_cstr(ctx, t, "String"))     { *out_cid = MW_CLS_STRING; return true; }
  if (tok_eq_cstr(ctx, t, "List"))       { *out_cid = MW_CLS_LIST; return true; }
  if (tok_eq_cstr(ctx, t, "Map"))        { *out_cid = MW_CLS_MAP; return true; }
  if (tok_eq_cstr(ctx, t, "Range"))      { *out_cid = MW_CLS_RANGE; return true; }
  if (tok_eq_cstr(ctx, t, "Fn"))         { *out_cid = MW_CLS_FN; return true; }
  if (tok_eq_cstr(ctx, t, "Fiber"))      { *out_cid = MW_CLS_FIBER; return true; }
  if (tok_eq_cstr(ctx, t, "System"))     { *out_cid = MW_CLS_SYSTEM; return true; }
  if (tok_eq_cstr(ctx, t, "ByteBuffer")) { *out_cid = MW_CLS_BYTEBUF; return true; }
  return false;
}

/* Allocate a slot in MwObjModule->variables and MwObjModule->var_names */
static bool grow_module_slot(MwCompileCtx *ctx, const char *export_name, uint16_t export_len,
                             uint16_t *out_idx) {
  MwObjModule *mod = (MwObjModule *)mw_as_ram_ptr(ctx->vm, ctx->module_val);
  uint32_t idx = mod->var_count;
  uint32_t cap = mw_is_ram_obj(mod->variables)
                     ? mw_arr_cap((MwObjArray *)mw_as_ram_ptr(ctx->vm, mod->variables))
                     : 0u;
  if (idx >= cap) {
    uint32_t ncap = (cap == 0u) ? 16u : (cap * 2u);
    uint32_t aoff = mw_alloc_raw(ctx->vm, (uint32_t)sizeof(MwObjArray) + ncap * (uint32_t)sizeof(MwValue));
    if (aoff == 0u) {
      ctx->lex.has_oom = true;
      return false;
    }
    MwObjArray *narr = (MwObjArray *)(ctx->vm->heap_base + aoff);
    narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, ncap);
    MwValue *dst = mw_arr_vals(narr);
    if (cap > 0u) {
      MwObjArray *oarr = (MwObjArray *)mw_as_ram_ptr(ctx->vm, mod->variables);
      memcpy(dst, mw_arr_vals(oarr), cap * sizeof(MwValue));
    }
    for (uint32_t i = cap; i < ncap; i++) {
      dst[i] = MW_VAL_NULL;
    }
    mod->variables = mw_ram_val(aoff);

    uint32_t noff = mw_alloc_raw(ctx->vm, (uint32_t)sizeof(MwObjArray) + ncap * (uint32_t)sizeof(MwValue));
    if (noff == 0u) {
      ctx->lex.has_oom = true;
      return false;
    }
    MwObjArray *nnarr = (MwObjArray *)(ctx->vm->heap_base + noff);
    nnarr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, ncap);
    MwValue *ndst = mw_arr_vals(nnarr);
    if (cap > 0u && mw_is_ram_obj(mod->var_names)) {
      MwObjArray *onarr = (MwObjArray *)mw_as_ram_ptr(ctx->vm, mod->var_names);
      memcpy(ndst, mw_arr_vals(onarr), cap * sizeof(MwValue));
    }
    for (uint32_t i = cap; i < ncap; i++) {
      ndst[i] = MW_VAL_NULL;
    }
    mod->var_names = mw_ram_val(noff);
  }

  MwValue name_val = MW_VAL_NULL;
  if (export_name != NULL && export_len > 0u) {
    if (!mw_make_string(ctx->vm, (const uint8_t *)export_name, export_len, &name_val)) {
      ctx->lex.has_oom = true;
      return false;
    }
  }
  if (mw_is_ram_obj(mod->var_names)) {
    MwObjArray *vn = (MwObjArray *)mw_as_ram_ptr(ctx->vm, mod->var_names);
    mw_arr_vals(vn)[idx] = name_val;
  }
  mod->var_count = idx + 1u;
  *out_idx = (uint16_t)idx;
  return true;
}

static MwModVarInfo *add_mod_var(MwCompileCtx *ctx, uint32_t name_off, uint16_t name_len,
                                 MwTypeId type, bool is_definition, int line) {
  if (name_len > MW_MAX_IDENT_LEN) {
    comp_error_at(ctx, line, "Variable name cannot be longer than 64 characters.");
    return NULL;
  }
  MwModVarInfo *existing = find_mod_var(ctx, ctx->lex.source + name_off, name_len);
  if (existing != NULL) {
    if (is_definition) {
      if ((existing->flags & MW_MODVAR_DEFINED) != 0u) {
        comp_error_at(ctx, line, "Module variable is already defined.");
        return existing;
      }
      existing->flags |= MW_MODVAR_DEFINED;
      existing->type = type;
    }
    return existing;
  }
  if (ctx->mod_var_count >= MW_MAX_MOD_VARS) {
    comp_error_at(ctx, line, "Too many module variables.");
    return NULL;
  }
  uint16_t var_idx = 0u;
  if (!grow_module_slot(ctx, ctx->lex.source + name_off, name_len, &var_idx)) {
    return NULL;
  }

  MwModVarInfo *mv = &ctx->mod_vars[ctx->mod_var_count++];
  mv->name_off = name_off;
  mv->name_len = name_len;
  mv->type = type;
  mv->var_idx = var_idx;
  mv->first_use_line = (uint16_t)(line > 0 ? line : 1);
  mv->static_cls_idx = -1;
  mv->flags = is_definition ? MW_MODVAR_DEFINED : 0u;
  return mv;
}

static MwModVarInfo *find_or_add_static_field(MwCompileCtx *ctx, int8_t cls_idx,
                                              uint32_t name_off, uint16_t name_len, int line) {
  if (name_len > MW_MAX_IDENT_LEN) {
    comp_error_at(ctx, line, "Static field name cannot be longer than 64 characters.");
    return NULL;
  }
  for (uint32_t i = 0u; i < ctx->mod_var_count; i++) {
    if (ctx->mod_vars[i].static_cls_idx == cls_idx &&
        ctx->mod_vars[i].name_len == name_len &&
        memcmp(ctx->lex.source + ctx->mod_vars[i].name_off,
               ctx->lex.source + name_off, name_len) == 0) {
      return &ctx->mod_vars[i];
    }
  }
  if (ctx->mod_var_count >= MW_MAX_MOD_VARS) {
    comp_error_at(ctx, line, "Too many module variables.");
    return NULL;
  }
  /* Pass NULL export_name so static fields are hidden from `import ... for`! */
  uint16_t var_idx = 0u;
  if (!grow_module_slot(ctx, NULL, 0u, &var_idx)) {
    return NULL;
  }
  MwModVarInfo *mv = &ctx->mod_vars[ctx->mod_var_count++];
  mv->name_off = name_off;
  mv->name_len = name_len;
  mv->type = MW_TYPE_ID_ANY;
  mv->var_idx = var_idx;
  mv->first_use_line = (uint16_t)(line > 0 ? line : 1);
  mv->static_cls_idx = cls_idx;
  mv->flags = MW_MODVAR_DEFINED;
  return mv;
}

static int32_t add_upvalue(MwCompileCtx *ctx, MwFnState *f, uint8_t index, bool is_local,
                           bool is_raw, MwTypeId type) {
  uint8_t uflags = (uint8_t)((is_local ? 1u : 0u) | (is_raw ? 2u : 0u));
  for (uint32_t i = 0u; i < ctx->upval_count; i++) {
    MwCompUpval *u = &ctx->upvals[i];
    if (u->owner_depth == f->fn_depth && u->index == index &&
        ((u->flags & 1u) != 0u) == is_local) {
      return (int32_t)u->uv_slot;
    }
  }
  if (ctx->upval_count >= MW_MAX_UPVALS || f->upval_count >= 64u) {
    comp_error(ctx, "Too many closure upvalues.");
    return -1;
  }
  uint8_t slot = f->upval_count++;
  MwCompUpval *u = &ctx->upvals[ctx->upval_count++];
  u->index = index;
  u->owner_depth = f->fn_depth;
  u->uv_slot = slot;
  u->flags = uflags;
  u->type = type;
  return (int32_t)slot;
}

static int32_t resolve_upvalue_rec(MwCompileCtx *ctx, MwFnState *f, const char *name,
                                   uint32_t len, MwTypeId *out_type) {
  if (f->parent == NULL || (f->flags & MW_FN_IS_CLASS_METHOD) != 0u) {
    /* Class methods in Wren do NOT capture locals from outer functions! */
    return -1;
  }
  MwFnState *p = f->parent;
  uint32_t p_end = f->local_base;
  for (int32_t i = (int32_t)p_end - 1; i >= (int32_t)p->local_base; i--) {
    MwCompLocal *l = &ctx->locals[i];
    if ((l->flags & MW_LOCAL_FLAG_SYNTH_THIS) != 0u) {
      continue;
    }
    if (l->name_len == len && memcmp(ctx->lex.source + l->name_off, name, len) == 0) {
      bool is_raw = ((l->reg & MW_REG_REF_BIT) == 0u);
      l->flags |= MW_LOCAL_FLAG_CAPTURED;
      *out_type = l->type;
      return add_upvalue(ctx, f, l->reg, true, is_raw, l->type);
    }
  }
  MwTypeId t = MW_TYPE_ID_ANY;
  int32_t puv = resolve_upvalue_rec(ctx, p, name, len, &t);
  if (puv >= 0) {
    *out_type = t;
    bool is_raw = mw_type_is_raw_scalar(t);
    return add_upvalue(ctx, f, (uint8_t)puv, false, is_raw, t);
  }
  return -1;
}

static int32_t resolve_this_upvalue_rec(MwCompileCtx *ctx, MwFnState *f) {
  if (f->parent == NULL || (f->flags & MW_FN_IS_CLOSURE) == 0u) {
    return -1;
  }
  MwFnState *p = f->parent;
  if ((p->flags & MW_FN_IS_CLASS_METHOD) != 0u) {
    /* Capture synthetic `this` at parent's ref_0! */
    if (p->local_base < f->local_base &&
        (ctx->locals[p->local_base].flags & MW_LOCAL_FLAG_SYNTH_THIS) != 0u) {
      ctx->locals[p->local_base].flags |= MW_LOCAL_FLAG_CAPTURED;
    }
    return add_upvalue(ctx, f, MW_REG_REF_BIT, true, false, MW_TYPE_ID_ANY);
  }
  int32_t puv = resolve_this_upvalue_rec(ctx, p);
  if (puv >= 0) {
    return add_upvalue(ctx, f, (uint8_t)puv, false, false, MW_TYPE_ID_ANY);
  }
  return -1;
}

static bool emit_load_this(MwCompileCtx *ctx, uint8_t *out_reg, bool *out_is_temp) {
  if ((ctx->fn->flags & MW_FN_IS_CLASS_METHOD) != 0u) {
    *out_reg = MW_REG_REF_BIT;
    *out_is_temp = false;
    return true;
  }
  if ((ctx->fn->flags & MW_FN_IS_CLOSURE) != 0u) {
    int32_t uv = resolve_this_upvalue_rec(ctx, ctx->fn);
    if (uv >= 0) {
      uint8_t r = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_GET_UPVAL, r, (uint8_t)uv, 0u));
      *out_reg = r;
      *out_is_temp = true;
      return true;
    }
  }
  return false;
}

static int32_t find_or_add_class_field(MwCompileCtx *ctx, int8_t cls_idx, uint32_t name_off,
                                       uint16_t name_len) {
  if (cls_idx < 0 || (uint32_t)cls_idx >= ctx->class_count) {
    comp_error(ctx, "Cannot use instance field outside of a class.");
    return -1;
  }
  if (name_len > MW_MAX_IDENT_LEN) {
    comp_error(ctx, "Field name cannot be longer than 64 characters.");
    return -1;
  }
  MwClassCompInfo *ci = &ctx->classes[cls_idx];
  for (uint32_t i = 0u; i < ctx->class_field_count; i++) {
    const MwClassFieldEntry *fe = &ctx->class_fields[i];
    if (fe->class_idx == (uint8_t)cls_idx && fe->name_len == name_len &&
        memcmp(ctx->lex.source + fe->name_off, ctx->lex.source + name_off, name_len) == 0) {
      return (int32_t)fe->field_idx;
    }
  }
  if (ci->num_fields >= MW_MAX_CLASS_FIELDS ||
      ctx->class_field_count >= MW_MAX_CLASS_FIELDS_POOL) {
    comp_error(ctx, "A class cannot have more than 255 fields.");
    return -1;
  }
  uint8_t idx = ci->num_fields++;
  MwClassFieldEntry *fe = &ctx->class_fields[ctx->class_field_count++];
  fe->name_off = name_off;
  fe->name_len = name_len;
  fe->class_idx = (uint8_t)cls_idx;
  fe->field_idx = idx;
  return (int32_t)idx;
}

static void register_class_method(MwCompileCtx *ctx, int8_t cls_idx, uint16_t sym, bool is_meta) {
  uint8_t mflag = is_meta ? 1u : 0u;
  for (uint32_t i = 0u; i < ctx->class_method_count; i++) {
    const MwClassMethodEntry *me = &ctx->class_methods[i];
    if (me->class_idx == (uint8_t)cls_idx && me->sym == sym && me->is_meta == mflag) {
      comp_error(ctx, "Class already defines a method with this signature.");
      return;
    }
  }
  if (ctx->class_method_count < MW_MAX_CLASS_METHODS_POOL) {
    MwClassMethodEntry *me = &ctx->class_methods[ctx->class_method_count++];
    me->sym = sym;
    me->class_idx = (uint8_t)cls_idx;
    me->is_meta = mflag;
  }
}

static void patch_child_closure_upvals(MwVM *vm, const uint32_t *code, uint32_t code_len,
                                       const MwValue *consts, uint8_t parent_num_raw) {
  uint32_t i = 0u;
  while (i < code_len) {
    uint32_t insn = code[i];
    MwOpcode op = (MwOpcode)MW_INSN_OP(insn);
    bool has_aux = (op == MW_OP_LOAD_RAW_AUX || op == MW_OP_CALL_N ||
                    op == MW_OP_CALL_CTOR_TYPED || op == MW_OP_CMP_RAW ||
                    op == MW_OP_CALL_DIRECT_MIXED || op == MW_OP_META_DEF);
    if (op == MW_OP_CLOSURE) {
      uint16_t kidx = (uint16_t)MW_INSN_D(insn);
      const MwObjFn *cfn = (const MwObjFn *)mw_as_obj(vm, consts[kidx]);
      if (cfn->num_upvalues > 0u) {
        MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, consts[kidx + 1u]);
        uint8_t *bytes = mw_raw_data(rb);
        for (uint32_t u = 0u; u < cfn->num_upvalues; u++) {
          uint16_t d = 0u;
          memcpy(&d, bytes + u * 2u, 2u);
          if ((d & 0x8000u) != 0u) {
            uint8_t vr = (uint8_t)(d & 0xFFu);
            uint8_t phys = resolve_vreg(vr, parent_num_raw);
            d = (uint16_t)((d & 0xC000u) | phys);
            memcpy(bytes + u * 2u, &d, 2u);
          }
        }
      }
    }
    i += has_aux ? 2u : 1u;
  }
}

static MwValue finish_fn_state(MwCompileCtx *ctx, MwFnState *f, bool emit_this_ret) {
  uint32_t code_len = ctx->code_count - f->code_base;
  if (!ctx->lex.has_error && !ctx->lex.has_oom) {
    if (code_len == 0u ||
        (MW_INSN_OP(ctx->code[ctx->code_count - 1u]) != MW_OP_RETURN &&
         MW_INSN_OP(ctx->code[ctx->code_count - 1u]) != MW_OP_RETURN_RAW &&
         MW_INSN_OP(ctx->code[ctx->code_count - 1u]) != MW_OP_RETURN_NULL &&
         MW_INSN_OP(ctx->code[ctx->code_count - 1u]) != MW_OP_RETURN_THIS &&
         MW_INSN_OP(ctx->code[ctx->code_count - 1u]) != MW_OP_RETURN_STRUCT)) {
      emit_word(ctx, mw_enc_abc(emit_this_ret ? MW_OP_RETURN_THIS : MW_OP_RETURN_NULL, 0u, 0u, 0u));
      code_len = ctx->code_count - f->code_base;
    }
    finalize_fn_vregs(ctx->code + f->code_base, code_len, f->max_raw);
    patch_child_closure_upvals(ctx->vm, ctx->code + f->code_base, code_len,
                               ctx->consts + f->const_base, f->max_raw);
  }

  uint32_t const_cnt = ctx->const_count - f->const_base;
  uint8_t max_regs = (uint8_t)(f->max_raw + f->max_ref);
  if (max_regs == 0u) { max_regs = 1u; }
  MwValue fn_val = MW_VAL_NULL;
  if (!ctx->lex.has_error && !ctx->lex.has_oom) {
    if (!mw_new_fn(ctx->vm, ctx->module_val, ctx->code + f->code_base, code_len,
                   ctx->consts + f->const_base, const_cnt, f->arity, f->upval_count,
                   f->max_raw, max_regs, &fn_val)) {
      ctx->lex.has_oom = true;
    } else {
#if MW_OPT_DEBUG_NAMES
      /* Attach compact debug_name and RLE debug_lines [(u16 count, u16 line)...] */
      MwValue dname = MW_VAL_NULL;
      if (f->method_name_len > 0u) {
        (void)mw_make_string(ctx->vm, (const uint8_t *)(ctx->lex.source + f->method_name_off),
                             f->method_name_len, &dname);
      } else if (f->parent == NULL) {
        (void)mw_make_cstring(ctx->vm, "(script)", &dname);
      } else {
        (void)mw_make_cstring(ctx->vm, "(fn)", &dname);
      }
      ((MwObjFn *)mw_as_ram_ptr(ctx->vm, fn_val))->debug_name = dname;

      if (code_len > 0u) {
        const uint16_t *lns = ctx->code_lines + f->code_base;
        uint32_t runs = 1u;
        for (uint32_t i = 1u; i < code_len; i++) {
          if (lns[i] != lns[i - 1u]) { runs++; }
        }
        uint32_t rle_bytes = runs * 4u;
        uint32_t loff = mw_alloc_raw(ctx->vm, (uint32_t)sizeof(MwObjRawBytes) + rle_bytes);
        if (loff != 0u) {
          MwObjRawBytes *lrb = (MwObjRawBytes *)(ctx->vm->heap_base + loff);
          lrb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, rle_bytes);
          uint8_t *dst = mw_raw_data(lrb);
          uint32_t w = 0u;
          uint32_t i = 0u;
          while (i < code_len) {
            uint16_t cur_ln = lns[i];
            uint32_t cnt = 1u;
            while (i + cnt < code_len && lns[i + cnt] == cur_ln && cnt < 65535u) {
              cnt++;
            }
            dst[w++] = (uint8_t)(cnt & 0xFFu);
            dst[w++] = (uint8_t)((cnt >> 8u) & 0xFFu);
            dst[w++] = (uint8_t)(cur_ln & 0xFFu);
            dst[w++] = (uint8_t)((cur_ln >> 8u) & 0xFFu);
            i += cnt;
          }
          ((MwObjFn *)mw_as_ram_ptr(ctx->vm, fn_val))->debug_lines = mw_ram_val(loff);
        }
      }
#endif
    }
  }
  ctx->code_count = f->code_base;
  ctx->const_count = f->const_base;
  ctx->local_count = f->local_base;
  /* Compact away only this function's upvalue entries (preserving parent/grandparent entries!) */
  uint32_t write_uv = 0u;
  for (uint32_t ui = 0u; ui < ctx->upval_count; ui++) {
    if (ctx->upvals[ui].owner_depth != f->fn_depth) {
      if (write_uv != ui) {
        ctx->upvals[write_uv] = ctx->upvals[ui];
      }
      write_uv++;
    }
  }
  ctx->upval_count = write_uv;
  ctx->fn = f->parent;
  return fn_val;
}

static MwExp compile_closure_literal(MwCompileCtx *ctx);
static void  compile_class_def(MwCompileCtx *ctx, bool is_foreign_class);
static MwExp compile_expr(MwCompileCtx *ctx, int min_prec);
static MwExp compile_expr_from(MwCompileCtx *ctx, MwExp lhs, int min_prec);
static void  compile_statement(MwCompileCtx *ctx);
static void  compile_definition(MwCompileCtx *ctx);

/* ---------------------------------------------------------------------------
 * Unbounded String Literal Unescaping + Raw `"""..."""` Stripping
 * --------------------------------------------------------------------------- */
static int hex_val(char c) {
  if (c >= '0' && c <= '9') { return c - '0'; }
  if (c >= 'a' && c <= 'f') { return 10 + (c - 'a'); }
  if (c >= 'A' && c <= 'F') { return 10 + (c - 'A'); }
  return -1;
}

static bool decode_hex_digits(const char *src, uint32_t len, uint32_t *idx, uint32_t digits,
                              uint32_t *out_val) {
  uint32_t v = 0u;
  for (uint32_t d = 0u; d < digits; d++) {
    if (*idx >= len) {
      return false;
    }
    int hv = hex_val(src[*idx]);
    if (hv < 0) {
      return false;
    }
    v = (v << 4u) | (uint32_t)hv;
    (*idx)++;
  }
  *out_val = v;
  return true;
}

/* Measure or emit decoded string bytes (when dst == NULL, only measures & validates!). */
static bool process_string_bytes(MwCompileCtx *ctx, const MwToken *t, uint8_t *dst,
                                 uint32_t *out_len) {
  const char *src = ctx->lex.source + t->start;
  uint32_t slen = t->length;

  /* Raw triple-quoted string (`"""..."""`, marked by lexer with t->ival == 1) */
  if (t->ival == 1) {
    int32_t skip_start = 0;
    int32_t first_nl = -1;
    int32_t skip_end = -1;
    int32_t last_nl = -1;
    int32_t clean_len = 0;

    for (uint32_t i = 0u; i < slen; i++) {
      char c = src[i];
      if (c == '\r') { continue; }
      if (c == '\n') {
        last_nl = clean_len;
        skip_end = last_nl;
        if (first_nl == -1) { first_nl = clean_len; }
      }
      bool is_ws = (c == ' ' || c == '\t');
      skip_end = (c == '\n' || is_ws) ? skip_end : -1;
      if (skip_start != -1 && is_ws && first_nl == -1) {
        skip_start = clean_len + 1;
      }
      if (first_nl == -1 && !is_ws && c != '\n') {
        skip_start = -1;
      }
      clean_len++;
    }

    int32_t offset = 0;
    int32_t count = clean_len;
    if (first_nl != -1 && skip_start == first_nl) { offset = first_nl + 1; }
    if (last_nl != -1 && skip_end == last_nl) { count = last_nl; }
    count -= (offset > count) ? count : offset;
    *out_len = (uint32_t)count;

    if (dst != NULL && count > 0) {
      int32_t pos = 0;
      uint32_t w = 0u;
      for (uint32_t i = 0u; i < slen; i++) {
        char c = src[i];
        if (c == '\r') { continue; }
        if (pos >= offset && w < (uint32_t)count) {
          dst[w++] = (uint8_t)c;
        }
        pos++;
      }
    }
    return true;
  }

  /* Standard escaped string */
  uint32_t w = 0u;
  uint32_t i = 0u;
  while (i < slen) {
    char c = src[i++];
    if (c != '\\') {
      if (dst != NULL) { dst[w] = (uint8_t)c; }
      w++;
      continue;
    }
    if (i >= slen) {
      comp_error_at(ctx, t->line, "Invalid escape character.");
      return false;
    }
    char esc = src[i++];
    uint8_t ch = 0u;
    switch (esc) {
      case '"':  ch = '"';    break;
      case '\\': ch = '\\';   break;
      case '%':  ch = '%';    break;
      case '0':  ch = '\0';   break;
      case 'a':  ch = '\a';   break;
      case 'b':  ch = '\b';   break;
      case 'e':  ch = 0x1Bu;  break;
      case 'f':  ch = '\f';   break;
      case 'n':  ch = '\n';   break;
      case 'r':  ch = '\r';   break;
      case 't':  ch = '\t';   break;
      case 'v':  ch = '\v';   break;
      case 'x': {
        uint32_t bv = 0u;
        if (!decode_hex_digits(src, slen, &i, 2u, &bv)) {
          comp_error_at(ctx, t->line, "Invalid byte escape.");
          return false;
        }
        ch = (uint8_t)bv;
        break;
      }
      case 'u':
      case 'U': {
        uint32_t digits = (esc == 'u') ? 4u : 8u;
        uint32_t cp = 0u;
        if (!decode_hex_digits(src, slen, &i, digits, &cp)) {
          comp_error_at(ctx, t->line, "Invalid Unicode escape.");
          return false;
        }
        uint8_t u8[4];
        uint32_t n = mw_utf8_encode(cp, u8);
        if (n == 0u) {
          comp_error_at(ctx, t->line, "Unicode escape out of range.");
          return false;
        }
        if (dst != NULL) {
          memcpy(dst + w, u8, n);
        }
        w += n;
        continue;
      }
      default:
        comp_error_at(ctx, t->line, "Invalid escape character.");
        return false;
    }
    if (dst != NULL) { dst[w] = ch; }
    w++;
  }
  *out_len = w;
  return true;
}

static MwValue make_unescaped_string(MwCompileCtx *ctx, const MwToken *t) {
  uint32_t out_len = 0u;
  if (!process_string_bytes(ctx, t, NULL, &out_len)) {
    return MW_VAL_NULL;
  }
  /* Inline immediate canonical fast path (0..3 bytes -> 0 heap allocs!) */
  if (out_len <= 3u) {
    uint8_t small_buf[4];
    (void)process_string_bytes(ctx, t, small_buf, &out_len);
    MwValue sv = MW_VAL_NULL;
    if (!mw_make_string(ctx->vm, small_buf, out_len, &sv)) {
      ctx->lex.has_oom = true;
      return MW_VAL_NULL;
    }
    return sv;
  }
  /* Direct exact-sized heap MwObjString allocation (unbounded length, GC self-sizing exact!) */
  if (out_len > 0x00FFFFF0u) {
    comp_error_at(ctx, t->line, "String literal is too long.");
    return MW_VAL_NULL;
  }
  uint32_t off = mw_alloc_raw(ctx->vm, (uint32_t)sizeof(MwObjString) + out_len + 1u);
  if (off == 0u) {
    ctx->lex.has_oom = true;
    return MW_VAL_NULL;
  }
  MwObjString *s = (MwObjString *)(ctx->vm->heap_base + off);
  uint8_t *dst = mw_str_bytes_mut(s);
  (void)process_string_bytes(ctx, t, dst, &out_len);
  dst[out_len] = 0u;
  bool is_ascii = false;
  uint32_t hash = mw_hash_bytes_ascii(dst, out_len, &is_ascii);
  s->hdr.word = mw_hdr_make(MW_OBJ_STRING, is_ascii ? MW_STR_FLAG_ASCII : 0u, out_len);
  s->hash = hash;
  return mw_ram_val(off);
}

/* ---------------------------------------------------------------------------
 * Method Call Argument Helper (shared by `.method`, `super`, & implicit `this`)
 * --------------------------------------------------------------------------- */
static void parse_call_args_and_block(MwCompileCtx *ctx, uint8_t cb_idx, bool can_assign,
                                      uint8_t *out_kind, uint8_t *out_argc) {
  uint8_t argc = 0u;
  uint8_t kind = 0u; /* 0 = getter, 1 = method, 2 = setter */
  if (match_tok(ctx, MW_TOK_LEFT_PAREN)) {
    kind = 1u;
    ignore_newlines(ctx);
    if (ctx->lex.current.type != MW_TOK_RIGHT_PAREN) {
      do {
        ignore_newlines(ctx);
        if (argc >= MW_MAX_PARAMETERS) {
          comp_error(ctx, "Cannot pass more than 16 arguments.");
        }
        MwExp arg = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
        uint8_t ar = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u + argc));
        if (arg.reg != ar) {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, ar, arg.reg, 0u));
        }
        argc++;
        ctx->fn->next_ref = (uint8_t)(cb_idx + 1u + argc);
        if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
        ignore_newlines(ctx);
      } while (match_tok(ctx, MW_TOK_COMMA));
    }
    consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after arguments.");
  } else if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
    kind = 2u;
    ignore_newlines(ctx);
    MwExp val = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
    uint8_t ar = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u));
    if (val.reg != ar) {
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, ar, val.reg, 0u));
    }
    argc = 1u;
    ctx->fn->next_ref = (uint8_t)(cb_idx + 2u);
    if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
  }

  /* Optional trailing block argument `{ |...| ... }` */
  if (kind != 2u && ctx->lex.current.type == MW_TOK_LEFT_BRACE) {
    kind = 1u;
    if (argc >= MW_MAX_PARAMETERS) {
      comp_error(ctx, "Cannot pass more than 16 arguments.");
    }
    MwExp fn_arg = compile_closure_literal(ctx);
    uint8_t ar = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u + argc));
    if (fn_arg.reg != ar) {
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, ar, fn_arg.reg, 0u));
    }
    argc++;
    ctx->fn->next_ref = (uint8_t)(cb_idx + 1u + argc);
    if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
  }

  *out_kind = kind;
  *out_argc = argc;
}

/* ---------------------------------------------------------------------------
 * Primary & Pratt Expression Compiler
 * --------------------------------------------------------------------------- */
static MwExp compile_primary(MwCompileCtx *ctx, bool can_assign) {
  MwToken t = ctx->lex.current;
  mw_lexer_advance(&ctx->lex);

  if (t.type == MW_TOK_NULL) {
    uint8_t r = alloc_ref_reg(ctx);
    emit_word(ctx, mw_enc_abc(MW_OP_LOAD_NULL, r, 0u, 0u));
    MwExp e = { r, 1u, true, MW_TYPE_ID_NULL };
    return e;
  }
  if (t.type == MW_TOK_TRUE || t.type == MW_TOK_FALSE) {
    if (ctx->lex.is_strict) {
      uint8_t r = alloc_raw_regs(ctx, 1u);
      emit_word(ctx, mw_enc_asd(MW_OP_LOAD_I32_IMM, r, (t.type == MW_TOK_TRUE) ? 1 : 0));
      MwExp e = { r, 1u, true, MW_TYPE_ID_BOOL };
      return e;
    }
    uint8_t r = alloc_ref_reg(ctx);
    emit_word(ctx, mw_enc_abc(MW_OP_LOAD_BOOL, r, (t.type == MW_TOK_TRUE) ? 1u : 0u, 0u));
    MwExp e = { r, 1u, true, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_INT) {
    if (ctx->lex.is_strict && t.ival >= INT32_MIN && t.ival <= INT32_MAX) {
      uint8_t r = alloc_raw_regs(ctx, 1u);
      if (t.ival >= -32768 && t.ival <= 32767) {
        emit_word(ctx, mw_enc_asd(MW_OP_LOAD_I32_IMM, r, (int16_t)t.ival));
      } else {
        emit_word(ctx, mw_enc_ad(MW_OP_LOAD_RAW_AUX, r, 0u));
        emit_word(ctx, (uint32_t)(int32_t)t.ival);
      }
      MwExp e = { r, 1u, true, MW_TYPE_ID_INT };
      return e;
    }
    uint8_t r = alloc_ref_reg(ctx);
    if (t.ival >= -32768 && t.ival <= 32767) {
      emit_word(ctx, mw_enc_asd(MW_OP_LOAD_INT31, r, (int16_t)t.ival));
    } else {
      MwValue nv = MW_VAL_NULL;
      if (t.ival >= 0 && t.ival <= (int64_t)UINT32_MAX) {
        if (!mw_make_u32(ctx->vm, (uint32_t)t.ival, &nv)) { ctx->lex.has_oom = true; }
      } else {
        if (!mw_make_num(ctx->vm, t.fval, &nv)) { ctx->lex.has_oom = true; }
      }
      uint16_t k = add_const(ctx, nv);
      emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, r, k));
    }
    MwExp e = { r, 1u, true, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_FLOAT) {
    if (ctx->lex.is_strict) {
      uint8_t r = alloc_raw_regs(ctx, 1u);
      float f = (float)t.fval;
      uint32_t bits;
      memcpy(&bits, &f, 4u);
      emit_word(ctx, mw_enc_ad(MW_OP_LOAD_RAW_AUX, r, 0u));
      emit_word(ctx, bits);
      MwExp e = { r, 1u, true, MW_TYPE_ID_FLOAT };
      return e;
    }
    uint8_t r = alloc_ref_reg(ctx);
    MwValue nv = MW_VAL_NULL;
    if (!mw_make_num(ctx->vm, t.fval, &nv)) { ctx->lex.has_oom = true; }
    uint16_t k = add_const(ctx, nv);
    emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, r, k));
    MwExp e = { r, 1u, true, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_STRING) {
    MwValue sv = make_unescaped_string(ctx, &t);
    uint8_t r = alloc_ref_reg(ctx);
    uint16_t k = add_const(ctx, sv);
    emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, r, k));
    MwExp e = { r, 1u, true, MW_TYPE_ID_STRING };
    return e;
  }
  if (t.type == MW_TOK_INTERPOLATION) {
    uint8_t base_idx = ctx->fn->next_ref;
    uint8_t start_r = (uint8_t)(MW_REG_REF_BIT | base_idx);
    uint8_t pieces = 0u;
    for (;;) {
      MwValue sv = make_unescaped_string(ctx, &t);
      uint8_t pr = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(base_idx + pieces));
      ctx->fn->next_ref = (uint8_t)(base_idx + pieces + 1u);
      if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
      uint16_t k = add_const(ctx, sv);
      emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, pr, k));
      pieces++;

      ignore_newlines(ctx);
      MwExp expr = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
      ignore_newlines(ctx);
      uint8_t er = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(base_idx + pieces));
      if (expr.reg != er) {
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, er, expr.reg, 0u));
      }
      ctx->fn->next_ref = (uint8_t)(base_idx + pieces + 1u);
      if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
      if (expr.type != MW_TYPE_ID_STRING) {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_0, er, MW_SYM_TO_STRING));
      }
      pieces++;

      t = ctx->lex.current;
      mw_lexer_advance(&ctx->lex);
      if (t.type == MW_TOK_STRING) {
        MwValue tail = make_unescaped_string(ctx, &t);
        uint8_t tr = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(base_idx + pieces));
        ctx->fn->next_ref = (uint8_t)(base_idx + pieces + 1u);
        if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
        uint16_t tk = add_const(ctx, tail);
        emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, tr, tk));
        pieces++;
        break;
      }
      if (t.type != MW_TOK_INTERPOLATION) {
        comp_error(ctx, "Unterminated string interpolation.");
        break;
      }
    }
    emit_word(ctx, mw_enc_abc(MW_OP_STR_INTERP, start_r, start_r, pieces));
    ctx->fn->next_ref = (uint8_t)(base_idx + 1u);
    MwExp e = { start_r, 1u, true, MW_TYPE_ID_STRING };
    return e;
  }
  if (t.type == MW_TOK_LEFT_PAREN) {
    ignore_newlines(ctx);
    MwExp e = compile_expr(ctx, MW_PREC_LOWEST);
    ignore_newlines(ctx);
    consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after expression.");
    return e;
  }
  if (t.type == MW_TOK_LEFT_BRACKET) {
    ignore_newlines(ctx);
    uint8_t base_idx = ctx->fn->next_ref;
    uint8_t start_r = (uint8_t)(MW_REG_REF_BIT | base_idx);
    uint8_t count = 0u;
    bool streaming = false;
    if (ctx->lex.current.type != MW_TOK_RIGHT_BRACKET) {
      do {
        ignore_newlines(ctx);
        if (ctx->lex.current.type == MW_TOK_RIGHT_BRACKET) { break; }
        if (!streaming && count == 16u) {
          /* Materialize first 16 elements into start_r, then stream remaining via LIST_ADD! */
          emit_word(ctx, mw_enc_abc(MW_OP_LIST_NEW, start_r, start_r, count));
          ctx->fn->next_ref = (uint8_t)(base_idx + 1u);
          streaming = true;
        }
        MwExp item = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
        if (streaming) {
          emit_word(ctx, mw_enc_abc(MW_OP_LIST_ADD, start_r, item.reg, 0u));
          free_exp(ctx, item);
        } else {
          uint8_t slot = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(base_idx + count));
          if (item.reg != slot) {
            emit_word(ctx, mw_enc_abc(MW_OP_MOV, slot, item.reg, 0u));
          }
          count++;
          ctx->fn->next_ref = (uint8_t)(base_idx + count);
          if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
        }
      } while (match_tok(ctx, MW_TOK_COMMA));
      ignore_newlines(ctx);
    }
    consume_tok(ctx, MW_TOK_RIGHT_BRACKET, "Expect ']' after list literal.");
    uint8_t dst = start_r;
    if (!streaming) {
      dst = (count == 0u) ? alloc_ref_reg(ctx) : start_r;
      emit_word(ctx, mw_enc_abc(MW_OP_LIST_NEW, dst, start_r, count));
    }
    ctx->fn->next_ref = (uint8_t)((dst & 0x7Fu) + 1u);
    MwExp e = { dst, 1u, true, MW_TYPE_ID_LIST };
    return e;
  }
  if (t.type == MW_TOK_LEFT_BRACE) {
    ignore_newlines(ctx);
    uint8_t mr = alloc_ref_reg(ctx);
    emit_word(ctx, mw_enc_abc(MW_OP_MAP_NEW, mr, 4u, 0u));
    if (ctx->lex.current.type != MW_TOK_RIGHT_BRACE) {
      do {
        ignore_newlines(ctx);
        if (ctx->lex.current.type == MW_TOK_RIGHT_BRACE) { break; }
        /* Wren 0.4: map keys must have unary or higher precedence! */
        MwExp k = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_UNARY));
        consume_tok(ctx, MW_TOK_COLON, "Expect ':' after map key.");
        ignore_newlines(ctx);
        MwExp v = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
        emit_word(ctx, mw_enc_abc(MW_OP_MAP_SET, mr, k.reg, v.reg));
        free_exp(ctx, v);
        free_exp(ctx, k);
        ignore_newlines(ctx);
      } while (match_tok(ctx, MW_TOK_COMMA));
    }
    consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after map literal.");
    MwExp e = { mr, 1u, true, MW_TYPE_ID_MAP };
    return e;
  }
  if (t.type == MW_TOK_MINUS || t.type == MW_TOK_BANG || t.type == MW_TOK_TILDE) {
    ignore_newlines(ctx);
    MwExp rhs = compile_expr(ctx, MW_PREC_UNARY);
    if (t.type == MW_TOK_MINUS) {
      if (rhs.type == MW_TYPE_ID_INT) {
        free_exp(ctx, rhs);
        uint8_t r = alloc_raw_regs(ctx, 1u);
        emit_word(ctx, mw_enc_abc(MW_OP_NEG_I32, r, rhs.reg, 0u));
        MwExp out = { r, 1u, true, MW_TYPE_ID_INT };
        return out;
      }
      if (rhs.type == MW_TYPE_ID_FLOAT) {
        free_exp(ctx, rhs);
        uint8_t r = alloc_raw_regs(ctx, 1u);
        emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, r, rhs.reg, MW_CONV_NEG_F32));
        MwExp out = { r, 1u, true, MW_TYPE_ID_FLOAT };
        return out;
      }
      rhs = coerce_to_tagged(ctx, rhs);
      free_exp(ctx, rhs);
      uint8_t r = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_NEG_DYN, r, rhs.reg, 0u));
      MwExp out = { r, 1u, true, MW_TYPE_ID_ANY };
      return out;
    }
    if (t.type == MW_TOK_BANG) {
      if (rhs.type == MW_TYPE_ID_BOOL) {
        free_exp(ctx, rhs);
        uint8_t r = alloc_raw_regs(ctx, 1u);
        emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, r, rhs.reg, MW_CONV_BOOL_NOT));
        MwExp out = { r, 1u, true, MW_TYPE_ID_BOOL };
        return out;
      }
      rhs = coerce_to_tagged(ctx, rhs);
      free_exp(ctx, rhs);
      uint8_t r = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_NOT_DYN, r, rhs.reg, 0u));
      MwExp out = { r, 1u, true, MW_TYPE_ID_ANY };
      return out;
    }
    /* MW_TOK_TILDE: raw for Int/U32, dynamic CALL_0(MW_SYM_BIT_NOT) otherwise! */
    if (rhs.type == MW_TYPE_ID_INT || rhs.type == MW_TYPE_ID_U32) {
      free_exp(ctx, rhs);
      uint8_t r = alloc_raw_regs(ctx, 1u);
      emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, r, rhs.reg, MW_CONV_BIT_NOT));
      MwExp out = { r, 1u, true, rhs.type };
      return out;
    }
    rhs = coerce_to_tagged(ctx, rhs);
    uint8_t cbase;
    if (rhs.is_temp && ((rhs.reg & 0x7Fu) + 1u == ctx->fn->next_ref)) {
      cbase = rhs.reg;
    } else {
      cbase = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, cbase, rhs.reg, 0u));
      free_exp(ctx, rhs);
    }
    emit_word(ctx, mw_enc_ad(MW_OP_CALL_0, cbase, MW_SYM_BIT_NOT));
    MwExp out = { cbase, 1u, true, MW_TYPE_ID_ANY };
    return out;
  }
  if (t.type == MW_TOK_THIS) {
    uint8_t r = MW_REG_REF_BIT;
    bool is_tmp = false;
    if (!emit_load_this(ctx, &r, &is_tmp)) {
      comp_error_at(ctx, t.line, "Cannot use 'this' outside of a method.");
    }
    MwExp e = { r, 1u, is_tmp, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_FIELD) {
    MwFnState *em = enclosing_method(ctx->fn);
    if (em == NULL || em->class_idx < 0) {
      comp_error_at(ctx, t.line, "Cannot use an instance field outside of a method.");
      MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
      return err;
    }
    if ((em->flags & MW_FN_IS_STATIC) != 0u) {
      comp_error_at(ctx, t.line, "Cannot use an instance field in a static method.");
      MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
      return err;
    }
    if ((ctx->classes[em->class_idx].flags & MW_CLASS_COMP_FOREIGN) != 0u) {
      comp_error_at(ctx, t.line, "Cannot define fields in a foreign class.");
      MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
      return err;
    }
    int32_t fidx = find_or_add_class_field(ctx, em->class_idx, t.start, (uint16_t)t.length);
    if (fidx < 0) {
      MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
      return err;
    }
    if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
      ignore_newlines(ctx);
      MwExp rhs = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
      uint8_t this_r = MW_REG_REF_BIT;
      bool this_tmp = false;
      (void)emit_load_this(ctx, &this_r, &this_tmp);
      emit_word(ctx, mw_enc_abc(MW_OP_SET_FIELD_THIS, rhs.reg, (uint8_t)fidx, this_r));
      if (this_tmp) {
        MwExp te = { this_r, 1u, true, MW_TYPE_ID_ANY };
        free_exp(ctx, te);
      }
      return rhs;
    }
    uint8_t this_r = MW_REG_REF_BIT;
    bool this_tmp = false;
    (void)emit_load_this(ctx, &this_r, &this_tmp);
    uint8_t dst = this_tmp ? this_r : alloc_ref_reg(ctx);
    emit_word(ctx, mw_enc_abc(MW_OP_GET_FIELD_THIS, dst, (uint8_t)fidx, this_r));
    MwExp e = { dst, 1u, true, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_STATIC_FIELD) {
    MwFnState *em = enclosing_method(ctx->fn);
    if (em == NULL || em->class_idx < 0) {
      comp_error_at(ctx, t.line, "Cannot use a static field outside of a class.");
      MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
      return err;
    }
    MwModVarInfo *sv = find_or_add_static_field(ctx, em->class_idx, t.start,
                                                (uint16_t)t.length, t.line);
    if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
      ignore_newlines(ctx);
      MwExp rhs = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
      if (sv != NULL) {
        emit_word(ctx, mw_enc_ad(MW_OP_SET_MODULE, rhs.reg, sv->var_idx));
      }
      return rhs;
    }
    uint8_t dst = alloc_ref_reg(ctx);
    if (sv != NULL) {
      emit_word(ctx, mw_enc_ad(MW_OP_GET_MODULE, dst, sv->var_idx));
    }
    MwExp e = { dst, 1u, true, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_SUPER) {
    MwFnState *em = enclosing_method(ctx->fn);
    if (em == NULL) {
      comp_error_at(ctx, t.line, "Cannot use 'super' outside of a method.");
      MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
      return err;
    }
    uint8_t this_r = MW_REG_REF_BIT;
    bool this_tmp = false;
    (void)emit_load_this(ctx, &this_r, &this_tmp);
    uint8_t call_base;
    if (this_tmp) {
      call_base = this_r;
    } else {
      call_base = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, call_base, this_r, 0u));
    }
    uint8_t cb_idx = (uint8_t)(call_base & 0x7Fu);
    ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
    if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }

    const char *mname = NULL;
    uint32_t mlen = 0u;
    uint8_t argc = 0u;
    uint8_t kind = 0u;
    if (match_tok(ctx, MW_TOK_DOT)) {
      ignore_newlines(ctx);
      MwToken mtok = ctx->lex.current;
      consume_tok(ctx, MW_TOK_NAME, "Expect superclass method name.");
      check_ident_len(ctx, &mtok, "Method name cannot be longer than 64 characters.");
      mname = ctx->lex.source + mtok.start;
      mlen = mtok.length;
      parse_call_args_and_block(ctx, cb_idx, can_assign, &kind, &argc);
    } else {
      /* Implicit method name = enclosing method's name! */
      mname = ctx->lex.source + em->method_name_off;
      mlen = em->method_name_len;
      if ((em->flags & MW_FN_IS_CTOR) != 0u &&
          ctx->lex.current.type != MW_TOK_LEFT_PAREN) {
        comp_error_at(ctx, t.line, "A superclass constructor call must have an argument list.");
      }
      parse_call_args_and_block(ctx, cb_idx, false, &kind, &argc);
    }
    uint16_t sym = intern_method_sig(ctx, mname, mlen, kind, argc);
    emit_word(ctx, mw_enc_ad(MW_OP_CALL_SUPER, call_base, sym));
    ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
    MwExp e = { call_base, 1u, true, MW_TYPE_ID_ANY };
    return e;
  }
  if (t.type == MW_TOK_NAME) {
    check_ident_len(ctx, &t, "Variable name cannot be longer than 64 characters.");
    const char *name = ctx->lex.source + t.start;
    /* 1. Local variable */
    MwCompLocal *loc = find_local(ctx, name, t.length);
    if (loc != NULL) {
      if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
        ignore_newlines(ctx);
        MwExp rhs = coerce_to_type(ctx, compile_expr(ctx, MW_PREC_LOWEST), loc->type);
        if (loc->slots > 1u) {
          emit_word(ctx, mw_enc_abc(MW_OP_STRUCT_COPY, loc->reg, rhs.reg, loc->slots));
        } else {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, loc->reg, rhs.reg, 0u));
        }
        free_exp(ctx, rhs);
      }
      MwExp e = { loc->reg, loc->slots, false, loc->type };
      return e;
    }
    /* 2. Enclosing closure upvalue */
    MwTypeId uv_type = MW_TYPE_ID_ANY;
    int32_t uv_idx = resolve_upvalue_rec(ctx, ctx->fn, name, t.length, &uv_type);
    if (uv_idx >= 0) {
      if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
        ignore_newlines(ctx);
        MwExp rhs = coerce_to_type(ctx, compile_expr(ctx, MW_PREC_LOWEST), uv_type);
        emit_word(ctx, mw_enc_abc(MW_OP_SET_UPVAL, rhs.reg, (uint8_t)uv_idx, 0u));
        return rhs;
      }
      uint8_t r = mw_type_is_raw_scalar(uv_type) ? alloc_raw_regs(ctx, 1u) : alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_GET_UPVAL, r, (uint8_t)uv_idx, 0u));
      MwExp e = { r, 1u, true, uv_type };
      return e;
    }
    /* 3. Implicit `this` call for lowercase names inside any method or closure-in-method! */
    if (is_local_name(name, t.length) && enclosing_method(ctx->fn) != NULL) {
      uint8_t this_r = MW_REG_REF_BIT;
      bool this_tmp = false;
      (void)emit_load_this(ctx, &this_r, &this_tmp);
      uint8_t call_base;
      if (this_tmp) {
        call_base = this_r;
      } else {
        call_base = alloc_ref_reg(ctx);
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, call_base, this_r, 0u));
      }
      uint8_t cb_idx = (uint8_t)(call_base & 0x7Fu);
      ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
      if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
      uint8_t argc = 0u;
      uint8_t kind = 0u;
      parse_call_args_and_block(ctx, cb_idx, can_assign, &kind, &argc);
      uint16_t sym = intern_method_sig(ctx, name, t.length, kind, argc);
      if (argc == 0u) {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_0, call_base, sym));
      } else if (argc == 1u) {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_1, call_base, sym));
      } else {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_N, call_base, sym));
        emit_word(ctx, (uint32_t)argc);
      }
      ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
      MwExp e = { call_base, 1u, true, MW_TYPE_ID_ANY };
      return e;
    }
    /* 4. Built-in core classes (`System`, `Fn`, `Num`, `Object`, etc.) */
    uint16_t core_cid = 0u;
    if (lookup_core_class_id(ctx, &t, &core_cid)) {
#if MW_OPT_TYPED_LISTS
      /* Generic TypedList constructor: `List<Int>.new()` / `List<Float>.new()` / `List<U8>.new()` / `List<U32>.new()` */
      if (core_cid == MW_CLS_LIST && ctx->lex.current.type == MW_TOK_LT) {
        mw_lexer_advance(&ctx->lex);
        MwTypeId elem_t = parse_type_expr(ctx);
        if (ctx->lex.current.type == MW_TOK_GTGT) {
          ctx->lex.current.type = MW_TOK_GT;
        } else {
          consume_tok(ctx, MW_TOK_GT, "Expect '>' after List element type.");
        }
        uint8_t eshift = 2u;
        uint8_t ekind = MW_RAW_I32;
        MwTypeId ltype = MW_TYPE_ID_LIST_I32;
        if (elem_t == MW_TYPE_ID_U8) {
          eshift = 0u; ekind = MW_RAW_U8; ltype = MW_TYPE_ID_LIST_U8;
        } else if (elem_t == MW_TYPE_ID_U32) {
          eshift = 2u; ekind = MW_RAW_U32; ltype = MW_TYPE_ID_LIST_U32;
        } else if (elem_t == MW_TYPE_ID_FLOAT) {
          eshift = 2u; ekind = MW_RAW_F32; ltype = MW_TYPE_ID_LIST_F32;
        }
        consume_tok(ctx, MW_TOK_DOT, "Expect '.new()' after generic List<T>.");
        MwToken cmt = ctx->lex.current;
        consume_tok(ctx, MW_TOK_NAME, "Expect 'new' after 'List<T>.'.");
        consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after 'List<T>.new'.");
        uint16_t init_cap = 0u;
        if (ctx->lex.current.type == MW_TOK_INT) {
          int64_t cap_v = ctx->lex.current.ival;
          if (cap_v > 0 && cap_v <= 65535) { init_cap = (uint16_t)cap_v; }
          mw_lexer_advance(&ctx->lex);
        }
        consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after 'List<T>.new('.");
        MW_UNUSED(cmt);
        uint8_t r = alloc_ref_reg(ctx);
        emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, r, eshift, 2u));
        emit_word(ctx, ((uint32_t)ekind << 16u) | (uint32_t)init_cap);
        MwExp e = { r, 1u, true, ltype };
        return e;
      }
#endif
      MwValue cls = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(ctx->vm, ctx->vm->class_table))[core_cid];
      uint8_t r = alloc_ref_reg(ctx);
      uint16_t k = add_const(ctx, cls);
      emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, r, k));
      MwExp e = { r, 1u, true, MW_TYPE_ID_ANY };
      return e;
    }
    /* 4b. Core HOF helper classes in vm->core_module (`MapEntry`, `StringByteSequence`, etc.) */
    if (!ctx->vm->core_bootstrap && mw_is_obj(ctx->vm->core_module)) {
      const MwObjModule *cmod = (const MwObjModule *)mw_as_obj(ctx->vm, ctx->vm->core_module);
      if (mw_is_obj(cmod->var_names) && mw_is_obj(cmod->variables)) {
        const MwObjArray *narr = (const MwObjArray *)mw_as_obj(ctx->vm, cmod->var_names);
        const MwObjArray *varr = (const MwObjArray *)mw_as_obj(ctx->vm, cmod->variables);
        const MwValue *names = (const MwValue *)(narr + 1);
        const MwValue *vals = (const MwValue *)(varr + 1);
        uint32_t lim = (cmod->var_count < mw_arr_cap(narr)) ? cmod->var_count : mw_arr_cap(narr);
        uint8_t sc[4];
        for (uint32_t i = 0u; i < lim; i++) {
          if (mw_is_string(ctx->vm, names[i])) {
            MwStrSlice sl = mw_str_view(ctx->vm, names[i], sc);
            if (sl.len == t.length && memcmp(sl.ptr, name, t.length) == 0 && !mw_is_null(vals[i])) {
              uint8_t r = alloc_ref_reg(ctx);
              uint16_t k = add_const(ctx, vals[i]);
              emit_word(ctx, mw_enc_ad(MW_OP_LOAD_K, r, k));
              MwExp e = { r, 1u, true, MW_TYPE_ID_ANY };
              return e;
            }
          }
        }
      }
    }
    /* 5. Value Struct constructor `Vec3.new(x, y, z)` (0 heap allocs!) */
    uint32_t sidx = 0u;
    MwStructInfo *si = find_struct(ctx, name, t.length, &sidx);
    if (si != NULL && match_tok(ctx, MW_TOK_DOT)) {
      consume_tok(ctx, MW_TOK_NAME, "Expect struct constructor name.");
      consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after struct constructor.");
      uint8_t dst = alloc_raw_regs(ctx, si->total_slots);
      for (uint32_t i = 0u; i < si->field_count; i++) {
        if (i > 0u) { consume_tok(ctx, MW_TOK_COMMA, "Expect ',' between struct fields."); }
        MwExp arg = coerce_to_type(ctx, compile_expr(ctx, MW_PREC_LOWEST), si->fields[i].type);
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, (uint8_t)(dst + si->fields[i].slot_off), arg.reg, 0u));
        free_exp(ctx, arg);
      }
      consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after struct arguments.");
      MwExp e = { dst, si->total_slots, true, (MwTypeId)(MW_TYPE_ID_STRUCT_BASE + sidx) };
      return e;
    }
    /* 6. Module variable (with Wren 0.4 forward declaration for uppercase identifiers!) */
    MwModVarInfo *mv = find_mod_var(ctx, name, t.length);
    if (mv == NULL && !is_local_name(name, t.length)) {
      mv = add_mod_var(ctx, t.start, (uint16_t)t.length, MW_TYPE_ID_ANY, false, t.line);
    }
    if (mv != NULL) {
      if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
        ignore_newlines(ctx);
        MwExp rhs = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
        emit_word(ctx, mw_enc_ad(MW_OP_SET_MODULE, rhs.reg, mv->var_idx));
        return rhs;
      }
      uint8_t r = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_ad(MW_OP_GET_MODULE, r, mv->var_idx));
      MwExp e = { r, 1u, true, mv->type };
      return e;
    }
    comp_error_at(ctx, t.line, "Undefined variable.");
    MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
    return err;
  }

  comp_error_at(ctx, t.line, "Expect expression.");
  MwExp err = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
  return err;
}

static int infix_prec(MwTokenType t) {
  switch (t) {
    case MW_TOK_QUESTION:     return MW_PREC_ASSIGNMENT;
    case MW_TOK_PIPEPIPE:     return MW_PREC_LOGICAL_OR;
    case MW_TOK_AMPAMP:       return MW_PREC_LOGICAL_AND;
    case MW_TOK_EQEQ:
    case MW_TOK_BANGEQ:       return MW_PREC_EQUALITY;
    case MW_TOK_IS:
    case MW_TOK_AS:           return MW_PREC_IS;
    case MW_TOK_LT:
    case MW_TOK_LTEQ:
    case MW_TOK_GT:
    case MW_TOK_GTEQ:         return MW_PREC_COMPARISON;
    case MW_TOK_PIPE:         return MW_PREC_BITWISE_OR;
    case MW_TOK_CARET:        return MW_PREC_BITWISE_XOR;
    case MW_TOK_AMP:          return MW_PREC_BITWISE_AND;
    case MW_TOK_LTLT:
    case MW_TOK_GTGT:         return MW_PREC_BITWISE_SHIFT;
    case MW_TOK_DOTDOT:
    case MW_TOK_DOTDOTDOT:    return MW_PREC_RANGE;
    case MW_TOK_PLUS:
    case MW_TOK_MINUS:        return MW_PREC_TERM;
    case MW_TOK_STAR:
    case MW_TOK_SLASH:
    case MW_TOK_PERCENT:      return MW_PREC_FACTOR;
    case MW_TOK_DOT:
    case MW_TOK_LEFT_BRACKET: return MW_PREC_CALL;
    default:                  return MW_PREC_NONE;
  }
}

static MwExp compile_expr_from(MwCompileCtx *ctx, MwExp lhs, int min_prec) {
  bool can_assign = (min_prec <= MW_PREC_CONDITIONAL);

  while (!ctx->lex.has_error) {
    /* Allow chained `.method` across newlines: `a\n .b` */
    if (ctx->lex.current.type == MW_TOK_LINE && ctx->lex.next.type == MW_TOK_DOT &&
        MW_PREC_CALL >= min_prec) {
      mw_lexer_advance(&ctx->lex);
    }

    MwTokenType op = ctx->lex.current.type;
    int prec = infix_prec(op);
    if (prec < min_prec) {
      break;
    }
    mw_lexer_advance(&ctx->lex);

    /* Postfix `.member` / `.method(args)` / struct field access */
    if (op == MW_TOK_DOT) {
      ignore_newlines(ctx);
      MwToken mtok = ctx->lex.current;
      consume_tok(ctx, MW_TOK_NAME, "Expect property or method name after '.'.");
      check_ident_len(ctx, &mtok, "Method name cannot be longer than 64 characters.");
      const char *mname = ctx->lex.source + mtok.start;

      /* Zero-instruction struct field read/write, plus companion struct method dispatch! */
      if (mw_type_is_struct(lhs.type)) {
        MwStructInfo *si = &ctx->structs[lhs.type - MW_TYPE_ID_STRUCT_BASE];
        bool found = false;
        for (uint32_t i = 0u; i < si->field_count; i++) {
          if (si->fields[i].name_len == mtok.length &&
              memcmp(ctx->lex.source + si->fields[i].name_off, mname, mtok.length) == 0) {
            uint8_t freg = (uint8_t)(lhs.reg + si->fields[i].slot_off);
            MwTypeId ftype = si->fields[i].type;
            if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
              ignore_newlines(ctx);
              MwExp rhs = coerce_to_type(ctx, compile_expr(ctx, MW_PREC_LOWEST), ftype);
              emit_word(ctx, mw_enc_abc(MW_OP_MOV, freg, rhs.reg, 0u));
              free_exp(ctx, rhs);
            }
            MwExp fe = { freg, 1u, false, ftype };
            lhs = fe;
            found = true;
            break;
          }
        }
        if (!found && si->has_companion) {
          /* Dispatch struct method via hidden companion class: Companion.m(boxed_this, args...) */
          uint8_t call_base = alloc_ref_reg(ctx);
          uint8_t cb_idx = (uint8_t)(call_base & 0x7Fu);
          emit_word(ctx, mw_enc_ad(MW_OP_GET_MODULE, call_base, si->cls_var_idx));
          MwExp boxed_self = coerce_to_tagged(ctx, lhs);
          uint8_t self_slot = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u));
          if (boxed_self.reg != self_slot) {
            emit_word(ctx, mw_enc_abc(MW_OP_MOV, self_slot, boxed_self.reg, 0u));
          }
          ctx->fn->next_ref = (uint8_t)(cb_idx + 2u);
          if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
          uint8_t argc = 0u;
          uint8_t kind = 0u;
          parse_call_args_and_block(ctx, (uint8_t)(cb_idx + 1u), false, &kind, &argc);
          uint8_t total_argc = (uint8_t)(argc + 1u);
          uint16_t sym = intern_method_sig(ctx, mname, mtok.length, 1u, total_argc);
          MwTypeId rtype = MW_TYPE_ID_ANY;
          for (uint32_t mi = 0u; mi < si->method_count; mi++) {
            if (si->methods[mi].sym == sym) {
              rtype = si->methods[mi].ret_type;
              found = true;
              break;
            }
          }
          if (found) {
            if (total_argc == 1u) {
              emit_word(ctx, mw_enc_ad(MW_OP_CALL_1, call_base, sym));
            } else {
              emit_word(ctx, mw_enc_ad(MW_OP_CALL_N, call_base, sym));
              emit_word(ctx, (uint32_t)total_argc);
            }
            ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
            MwExp res = { call_base, 1u, true, MW_TYPE_ID_ANY };
            if (rtype != MW_TYPE_ID_ANY && rtype != MW_TYPE_ID_VOID) {
              res = coerce_to_type(ctx, res, rtype);
            }
            lhs = res;
          }
        }
        if (!found) {
          comp_error(ctx, "Unknown struct field or method.");
        }
        continue;
      }

      /* General method call on receiver — reuse lhs.reg in-place when top temp! */
      lhs = coerce_to_tagged(ctx, lhs);
      uint8_t call_base;
      uint8_t cb_idx;
      if (lhs.is_temp && ((lhs.reg & 0x7Fu) + 1u == ctx->fn->next_ref)) {
        call_base = lhs.reg;
        cb_idx = (uint8_t)(call_base & 0x7Fu);
      } else {
        call_base = alloc_ref_reg(ctx);
        cb_idx = (uint8_t)(call_base & 0x7Fu);
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, call_base, lhs.reg, 0u));
        free_exp(ctx, lhs);
      }
      ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
      if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }

      uint8_t argc = 0u;
      uint8_t kind = 0u;
      parse_call_args_and_block(ctx, cb_idx, can_assign, &kind, &argc);
      uint16_t sym = intern_method_sig(ctx, mname, mtok.length, kind, argc);

      if (argc == 0u) {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_0, call_base, sym));
      } else if (argc == 1u) {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_1, call_base, sym));
      } else {
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_N, call_base, sym));
        emit_word(ctx, (uint32_t)argc);
      }
      ctx->fn->next_ref = (uint8_t)((call_base & 0x7Fu) + 1u);
      MwExp res = { call_base, 1u, true, MW_TYPE_ID_ANY };
      lhs = res;
      continue;
    }

    /* Subscript `a[i]`, `a[i, j]`, `a[i] = v`, `a[i, j] = v` */
    if (op == MW_TOK_LEFT_BRACKET) {
      ignore_newlines(ctx);
      if (ctx->lex.current.type == MW_TOK_RIGHT_BRACKET) {
        comp_error(ctx, "Subscript must have at least one argument.");
        mw_lexer_advance(&ctx->lex);
        continue;
      }
#if MW_OPT_TYPED_LISTS
      /* Zero-boxing fast path for homogeneous TypedList `List<Int/U32/U8/Float>`! */
      if (mw_type_is_typed_list(lhs.type)) {
        MwTypeId elem_t = mw_type_typed_list_elem(lhs.type);
        MwExp idx_raw = coerce_to_type(ctx, compile_expr(ctx, MW_PREC_LOWEST), MW_TYPE_ID_INT);
        ignore_newlines(ctx);
        consume_tok(ctx, MW_TOK_RIGHT_BRACKET, "Expect ']' after typed list subscript.");
        if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
          ignore_newlines(ctx);
          MwExp val_raw = coerce_to_type(ctx, compile_expr(ctx, MW_PREC_LOWEST), elem_t);
          emit_word(ctx, mw_enc_abc(MW_OP_TYPED_ARRAY_SET, lhs.reg, idx_raw.reg, val_raw.reg));
          free_exp(ctx, idx_raw);
          free_exp(ctx, lhs);
          lhs = val_raw;
        } else {
          uint8_t dst_raw = alloc_raw_regs(ctx, 1u);
          emit_word(ctx, mw_enc_abc(MW_OP_TYPED_ARRAY_GET, dst_raw, lhs.reg, idx_raw.reg));
          free_exp(ctx, idx_raw);
          free_exp(ctx, lhs);
          MwExp res = { dst_raw, 1u, true, elem_t };
          lhs = res;
        }
        continue;
      }
#endif
      lhs = coerce_to_tagged(ctx, lhs);
      /* Parse first index; peek `,` to fast-path single-index List/Map vs multi-index call! */
      MwExp idx0 = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
      ignore_newlines(ctx);
      if (ctx->lex.current.type != MW_TOK_COMMA) {
        consume_tok(ctx, MW_TOK_RIGHT_BRACKET, "Expect ']' after subscript.");
        if (can_assign && match_tok(ctx, MW_TOK_EQ)) {
          ignore_newlines(ctx);
          MwExp val = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
          /* Ensure destination val reg is a temp (LIST_SET may overwrite it with setter result!) */
          if (!val.is_temp) {
            uint8_t tmp = alloc_ref_reg(ctx);
            emit_word(ctx, mw_enc_abc(MW_OP_MOV, tmp, val.reg, 0u));
            MwExp te = { tmp, 1u, true, val.type };
            val = te;
          }
          if (lhs.type == MW_TYPE_ID_MAP) {
            emit_word(ctx, mw_enc_abc(MW_OP_MAP_SET, lhs.reg, idx0.reg, val.reg));
          } else {
            emit_word(ctx, mw_enc_abc(MW_OP_LIST_SET, lhs.reg, idx0.reg, val.reg));
          }
          /* Pack result down if lhs/idx0 were temps below val */
          uint8_t vreg = val.reg;
          free_exp(ctx, val);
          free_exp(ctx, idx0);
          free_exp(ctx, lhs);
          uint8_t res_r = alloc_ref_reg(ctx);
          if (res_r != vreg) {
            emit_word(ctx, mw_enc_abc(MW_OP_MOV, res_r, vreg, 0u));
          }
          MwExp res = { res_r, 1u, true, MW_TYPE_ID_ANY };
          lhs = res;
        } else {
          free_exp(ctx, idx0);
          free_exp(ctx, lhs);
          uint8_t dst = alloc_ref_reg(ctx);
          if (lhs.type == MW_TYPE_ID_MAP) {
            emit_word(ctx, mw_enc_abc(MW_OP_MAP_GET, dst, lhs.reg, idx0.reg));
          } else {
            emit_word(ctx, mw_enc_abc(MW_OP_LIST_GET, dst, lhs.reg, idx0.reg));
          }
          MwExp res = { dst, 1u, true, MW_TYPE_ID_ANY };
          lhs = res;
        }
        continue;
      }

      /* Multi-argument subscript `a[i0, i1, ...]` or `a[i0, i1, ...] = val` */
      uint8_t call_base = alloc_ref_reg(ctx);
      uint8_t cb_idx = (uint8_t)(call_base & 0x7Fu);
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, call_base, lhs.reg, 0u));
      uint8_t ar0 = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, ar0, idx0.reg, 0u));
      uint8_t n_idx = 1u;
      ctx->fn->next_ref = (uint8_t)(cb_idx + 2u);
      if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }

      while (match_tok(ctx, MW_TOK_COMMA)) {
        ignore_newlines(ctx);
        if (n_idx >= MW_MAX_PARAMETERS) {
          comp_error(ctx, "Cannot pass more than 16 subscript arguments.");
        }
        MwExp arg = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
        uint8_t ar = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u + n_idx));
        if (arg.reg != ar) {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, ar, arg.reg, 0u));
        }
        n_idx++;
        ctx->fn->next_ref = (uint8_t)(cb_idx + 1u + n_idx);
        if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
        ignore_newlines(ctx);
      }
      consume_tok(ctx, MW_TOK_RIGHT_BRACKET, "Expect ']' after subscript arguments.");

      bool is_set = can_assign && match_tok(ctx, MW_TOK_EQ);
      uint8_t total_args = n_idx;
      if (is_set) {
        if ((uint32_t)n_idx + 1u > MW_MAX_PARAMETERS) {
          comp_error(ctx, "Cannot pass more than 16 arguments to subscript setter.");
        }
        ignore_newlines(ctx);
        MwExp val = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
        uint8_t vr = (uint8_t)(MW_REG_REF_BIT | (uint8_t)(cb_idx + 1u + n_idx));
        if (val.reg != vr) {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, vr, val.reg, 0u));
        }
        total_args = (uint8_t)(n_idx + 1u);
        ctx->fn->next_ref = (uint8_t)(cb_idx + 1u + total_args);
        if (ctx->fn->next_ref > ctx->fn->max_ref) { ctx->fn->max_ref = ctx->fn->next_ref; }
      }
      uint16_t sym = intern_subscript_sig(ctx, n_idx, is_set);
      emit_word(ctx, mw_enc_ad(MW_OP_CALL_N, call_base, sym));
      emit_word(ctx, (uint32_t)total_args);
      /* Reclaim idx0 & lhs temps cleanly if possible */
      ctx->fn->next_ref = (uint8_t)(cb_idx + 1u);
      MwExp res = { call_base, 1u, true, MW_TYPE_ID_ANY };
      lhs = res;
      continue;
    }

    /* `expr as Type` explicit cast */
    if (op == MW_TOK_AS) {
      MwTypeId target = parse_type_expr(ctx);
      lhs = coerce_to_type(ctx, lhs, target);
      continue;
    }

    /* Ternary `cond ? then : else` (Wren 0.4 exact precedence: then = CONDITIONAL, else = ASSIGNMENT) */
    if (op == MW_TOK_QUESTION) {
      ignore_newlines(ctx);
      uint32_t jfalse_pc = 0u;
      if (lhs.type == MW_TYPE_ID_BOOL) {
        jfalse_pc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_RAW_Z, lhs.reg, 0));
      } else {
        lhs = coerce_to_tagged(ctx, lhs);
        jfalse_pc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_FALSE, lhs.reg, 0));
      }
      free_exp(ctx, lhs);
      uint8_t res_reg = alloc_ref_reg(ctx);
      MwExp t_exp = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_CONDITIONAL));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, res_reg, t_exp.reg, 0u));
      free_exp(ctx, t_exp);
      uint32_t jend_pc = emit_word(ctx, mw_enc_se(MW_OP_JMP, 0));
      consume_tok(ctx, MW_TOK_COLON, "Expect ':' after then branch of conditional operator.");
      ignore_newlines(ctx);
      uint32_t else_pc = ctx->code_count - ctx->fn->code_base;
      uint32_t *jf = &ctx->code[ctx->fn->code_base + jfalse_pc];
      *jf = mw_enc_asd((uint8_t)MW_INSN_OP(*jf), (uint8_t)MW_INSN_A(*jf),
                       (int16_t)(else_pc - jfalse_pc - 1u));
      MwExp f_exp = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_ASSIGNMENT));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, res_reg, f_exp.reg, 0u));
      free_exp(ctx, f_exp);
      uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
      ctx->code[ctx->fn->code_base + jend_pc] =
          mw_enc_se(MW_OP_JMP, (int32_t)(end_pc - jend_pc - 1u));
      MwExp out = { res_reg, 1u, true, MW_TYPE_ID_ANY };
      lhs = out;
      continue;
    }

    /* Short-circuit `&&` and `||` (Wren value-preserving semantics!) */
    if (op == MW_TOK_AMPAMP || op == MW_TOK_PIPEPIPE) {
      ignore_newlines(ctx);
      lhs = coerce_to_tagged(ctx, lhs);
      uint8_t dst;
      if (lhs.is_temp && ((lhs.reg & 0x7Fu) + 1u == ctx->fn->next_ref)) {
        dst = lhs.reg;
      } else {
        dst = alloc_ref_reg(ctx);
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, dst, lhs.reg, 0u));
        free_exp(ctx, lhs);
      }
      uint8_t jop = (op == MW_TOK_AMPAMP) ? MW_OP_JMP_FALSE : MW_OP_JMP_TRUE;
      uint32_t jpc = emit_word(ctx, mw_enc_asd(jop, dst, 0));
      MwExp rhs = coerce_to_tagged(ctx, compile_expr(ctx, prec));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, dst, rhs.reg, 0u));
      free_exp(ctx, rhs);
      uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
      ctx->code[ctx->fn->code_base + jpc] =
          mw_enc_asd(jop, dst, (int16_t)(end_pc - jpc - 1u));
      MwExp out = { dst, 1u, true, MW_TYPE_ID_ANY };
      lhs = out;
      continue;
    }

    /* Binary operators — peek small integer immediate for 1-instruction ADD_DYN_K / ADD_I32_IMM! */
    ignore_newlines(ctx);
    if ((op == MW_TOK_PLUS || op == MW_TOK_MINUS) &&
        ctx->lex.current.type == MW_TOK_INT &&
        infix_prec(ctx->lex.next.type) <= prec) {
      int64_t imm = (op == MW_TOK_PLUS) ? ctx->lex.current.ival : -ctx->lex.current.ival;
      if (imm >= -128 && imm <= 127) {
        if (lhs.type == MW_TYPE_ID_INT) {
          mw_lexer_advance(&ctx->lex);
          free_exp(ctx, lhs);
          uint8_t dst = alloc_raw_regs(ctx, 1u);
          emit_word(ctx, mw_enc_absc(MW_OP_ADD_I32_IMM, dst, lhs.reg, (int8_t)imm));
          MwExp out = { dst, 1u, true, MW_TYPE_ID_INT };
          lhs = out;
          continue;
        }
        if (lhs.type == MW_TYPE_ID_ANY || lhs.type == MW_TYPE_ID_NUM) {
          mw_lexer_advance(&ctx->lex);
          lhs = coerce_to_tagged(ctx, lhs);
          free_exp(ctx, lhs);
          uint8_t dst = alloc_ref_reg(ctx);
          emit_word(ctx, mw_enc_absc(MW_OP_ADD_DYN_K, dst, lhs.reg, (int8_t)imm));
          MwExp out = { dst, 1u, true, MW_TYPE_ID_ANY };
          lhs = out;
          continue;
        }
      }
    }

#if MW_OPT_COMPILER_PEEP
    /* Immediate bit shift `x << k` / `x >> k` -> single BIT_SHIFT_IMM (ARM/Xtensa/RV32 fast path!) */
    if ((op == MW_TOK_LTLT || op == MW_TOK_GTGT) &&
        (lhs.type == MW_TYPE_ID_INT || lhs.type == MW_TYPE_ID_U32 || lhs.type == MW_TYPE_ID_U8) &&
        ctx->lex.current.type == MW_TOK_INT &&
        infix_prec(ctx->lex.next.type) <= prec) {
      int64_t sh = ctx->lex.current.ival;
      if (sh >= 0 && sh <= 31) {
        mw_lexer_advance(&ctx->lex);
        free_exp(ctx, lhs);
        uint8_t dst = alloc_raw_regs(ctx, 1u);
        uint8_t mode = (op == MW_TOK_LTLT) ? 0u : 1u;
        uint8_t c_enc = (uint8_t)(((uint32_t)mode << 5u) | ((uint32_t)sh & 31u));
        emit_word(ctx, mw_enc_abc(MW_OP_BIT_SHIFT_IMM, dst, lhs.reg, c_enc));
        MwExp out = { dst, 1u, true, lhs.type };
        lhs = out;
        continue;
      }
    }
#endif

    MwExp rhs = compile_expr(ctx, prec + 1);

    /* Fast unboxed Int/U32 path when BOTH operands are matching raw integer scalars! */
    if ((lhs.type == MW_TYPE_ID_INT && rhs.type == MW_TYPE_ID_INT) ||
        (lhs.type == MW_TYPE_ID_U32 && rhs.type == MW_TYPE_ID_U32)) {
      bool is_u32 = (lhs.type == MW_TYPE_ID_U32);
      free_exp(ctx, rhs);
      free_exp(ctx, lhs);
      uint8_t dst = alloc_raw_regs(ctx, 1u);
      MwTypeId rtype = lhs.type;
      switch (op) {
        case MW_TOK_PLUS:    emit_word(ctx, mw_enc_abc(MW_OP_ADD_I32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_MINUS:   emit_word(ctx, mw_enc_abc(MW_OP_SUB_I32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_STAR:    emit_word(ctx, mw_enc_abc(MW_OP_MUL_I32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_SLASH:   emit_word(ctx, mw_enc_abc(MW_OP_DIV_I32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_PERCENT: emit_word(ctx, mw_enc_abc(MW_OP_MOD_I32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_AMP:     emit_word(ctx, mw_enc_abc(MW_OP_BIT_AND, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_PIPE:    emit_word(ctx, mw_enc_abc(MW_OP_BIT_OR,  dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_CARET:   emit_word(ctx, mw_enc_abc(MW_OP_BIT_XOR, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_LTLT:    emit_word(ctx, mw_enc_abc(MW_OP_BIT_SHL, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_GTGT:    emit_word(ctx, mw_enc_abc(MW_OP_BIT_SHR, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_EQEQ:
        case MW_TOK_BANGEQ:
        case MW_TOK_LT:
        case MW_TOK_LTEQ:
        case MW_TOK_GT:
        case MW_TOK_GTEQ: {
          rtype = MW_TYPE_ID_BOOL;
          uint8_t a_r = lhs.reg, b_r = rhs.reg;
          uint32_t kind = MW_CMP_EQ_I32;
          if (op == MW_TOK_BANGEQ)    { kind = MW_CMP_NE_I32; }
          else if (op == MW_TOK_LT)   { kind = is_u32 ? MW_CMP_LT_U32 : MW_CMP_LT_I32; }
          else if (op == MW_TOK_LTEQ) { kind = is_u32 ? MW_CMP_LE_U32 : MW_CMP_LE_I32; }
          else if (op == MW_TOK_GT)   { kind = is_u32 ? MW_CMP_LT_U32 : MW_CMP_LT_I32; a_r = rhs.reg; b_r = lhs.reg; }
          else if (op == MW_TOK_GTEQ) { kind = is_u32 ? MW_CMP_LE_U32 : MW_CMP_LE_I32; a_r = rhs.reg; b_r = lhs.reg; }
          emit_word(ctx, mw_enc_abc(MW_OP_CMP_RAW, dst, a_r, b_r));
          emit_word(ctx, kind);
          break;
        }
        default:
          comp_error(ctx, "Unsupported operator on Int/U32.");
          break;
      }
      MwExp out = { dst, 1u, true, rtype };
      lhs = out;
      continue;
    }

    if (lhs.type == MW_TYPE_ID_FLOAT && rhs.type == MW_TYPE_ID_FLOAT) {
      free_exp(ctx, rhs);
      free_exp(ctx, lhs);
      uint8_t dst = alloc_raw_regs(ctx, 1u);
      MwTypeId rtype = MW_TYPE_ID_FLOAT;
      switch (op) {
        case MW_TOK_PLUS:  emit_word(ctx, mw_enc_abc(MW_OP_ADD_F32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_MINUS: emit_word(ctx, mw_enc_abc(MW_OP_SUB_F32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_STAR:  emit_word(ctx, mw_enc_abc(MW_OP_MUL_F32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_SLASH: emit_word(ctx, mw_enc_abc(MW_OP_DIV_F32, dst, lhs.reg, rhs.reg)); break;
        case MW_TOK_EQEQ:
        case MW_TOK_BANGEQ:
        case MW_TOK_LT:
        case MW_TOK_LTEQ:
        case MW_TOK_GT:
        case MW_TOK_GTEQ: {
          rtype = MW_TYPE_ID_BOOL;
          uint8_t a_r = lhs.reg, b_r = rhs.reg;
          uint32_t kind = MW_CMP_EQ_F32;
          if (op == MW_TOK_LT)        { kind = MW_CMP_LT_F32; }
          else if (op == MW_TOK_LTEQ) { kind = MW_CMP_LE_F32; }
          else if (op == MW_TOK_GT)   { kind = MW_CMP_LT_F32; a_r = rhs.reg; b_r = lhs.reg; }
          else if (op == MW_TOK_GTEQ) { kind = MW_CMP_LE_F32; a_r = rhs.reg; b_r = lhs.reg; }
          emit_word(ctx, mw_enc_abc(MW_OP_CMP_RAW, dst, a_r, b_r));
          emit_word(ctx, kind);
          if (op == MW_TOK_BANGEQ) {
            emit_word(ctx, mw_enc_abc(MW_OP_CONV_RAW, dst, dst, MW_CONV_BOOL_NOT));
          }
          break;
        }
        default:
          comp_error(ctx, "Unsupported operator on Float.");
          break;
      }
      MwExp out = { dst, 1u, true, rtype };
      lhs = out;
      continue;
    }

    /* Dynamic tagged Wren 0.4 path */
    lhs = coerce_to_tagged(ctx, lhs);
    rhs = coerce_to_tagged(ctx, rhs);

    /* Operators that dispatch via CALL_1 or RANGE_NEW allocate a contiguous 2-reg window */
    if (op == MW_TOK_AMP || op == MW_TOK_PIPE || op == MW_TOK_CARET ||
        op == MW_TOK_LTLT || op == MW_TOK_GTGT ||
        op == MW_TOK_BANGEQ || op == MW_TOK_LT || op == MW_TOK_LTEQ ||
        op == MW_TOK_GT || op == MW_TOK_GTEQ ||
        op == MW_TOK_DOTDOT || op == MW_TOK_DOTDOTDOT ||
        (op == MW_TOK_PLUS && lhs.type == MW_TYPE_ID_STRING)) {
      uint8_t saved_next = ctx->fn->next_ref;
      uint8_t cbase = alloc_ref_reg(ctx);
      uint8_t carg = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, cbase, lhs.reg, 0u));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, carg, rhs.reg, 0u));
      if (op == MW_TOK_DOTDOT || op == MW_TOK_DOTDOTDOT) {
        emit_word(ctx, mw_enc_abc(MW_OP_RANGE_NEW, cbase, cbase, (op == MW_TOK_DOTDOT) ? 1u : 0u));
      } else {
        uint16_t sym = MW_SYM_ADD;
        if (op == MW_TOK_AMP)         { sym = MW_SYM_BIT_AND; }
        else if (op == MW_TOK_PIPE)   { sym = MW_SYM_BIT_OR; }
        else if (op == MW_TOK_CARET)  { sym = MW_SYM_BIT_XOR; }
        else if (op == MW_TOK_LTLT)   { sym = MW_SYM_BIT_SHL; }
        else if (op == MW_TOK_GTGT)   { sym = MW_SYM_BIT_SHR; }
        else if (op == MW_TOK_BANGEQ) { sym = MW_SYM_NEQ; }
        else if (op == MW_TOK_LT)     { sym = MW_SYM_LT; }
        else if (op == MW_TOK_LTEQ)   { sym = MW_SYM_LE; }
        else if (op == MW_TOK_GT)     { sym = MW_SYM_GT; }
        else if (op == MW_TOK_GTEQ)   { sym = MW_SYM_GE; }
        emit_word(ctx, mw_enc_ad(MW_OP_CALL_1, cbase, sym));
      }
      ctx->fn->next_ref = saved_next;
      free_exp(ctx, rhs);
      free_exp(ctx, lhs);
      uint8_t dst = alloc_ref_reg(ctx);
      if (dst != cbase) {
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, dst, cbase, 0u));
      }
      MwExp out = { dst, 1u, true, MW_TYPE_ID_ANY };
      lhs = out;
      continue;
    }

    /* Direct 3-address dynamic ops: reclaim temp regs immediately (safe: B & C read before A written) */
    free_exp(ctx, rhs);
    free_exp(ctx, lhs);
    uint8_t dst = alloc_ref_reg(ctx);
    switch (op) {
      case MW_TOK_PLUS:    emit_word(ctx, mw_enc_abc(MW_OP_ADD_DYN, dst, lhs.reg, rhs.reg)); break;
      case MW_TOK_MINUS:   emit_word(ctx, mw_enc_abc(MW_OP_SUB_DYN, dst, lhs.reg, rhs.reg)); break;
      case MW_TOK_STAR:    emit_word(ctx, mw_enc_abc(MW_OP_MUL_DYN, dst, lhs.reg, rhs.reg)); break;
      case MW_TOK_SLASH:   emit_word(ctx, mw_enc_abc(MW_OP_DIV_DYN, dst, lhs.reg, rhs.reg)); break;
      case MW_TOK_PERCENT: emit_word(ctx, mw_enc_abc(MW_OP_MOD_DYN, dst, lhs.reg, rhs.reg)); break;
      case MW_TOK_EQEQ:    emit_word(ctx, mw_enc_abc(MW_OP_EQ_DYN,  dst, lhs.reg, rhs.reg)); break;
      case MW_TOK_IS:
        emit_word(ctx, mw_enc_abc(MW_OP_IS_TYPE, dst, lhs.reg, rhs.reg));
        break;
      default:
        comp_error(ctx, "Unsupported binary operator.");
        break;
    }
    MwExp out = { dst, 1u, true, MW_TYPE_ID_ANY };
    lhs = out;
  }

  return lhs;
}

static MwExp compile_expr(MwCompileCtx *ctx, int min_prec) {
  if (++ctx->parse_depth > MW_MAX_PARSE_DEPTH) {
    comp_error(ctx, "Expression nesting too deep.");
    ctx->parse_depth--;
    MwExp e = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
    return e;
  }

  bool can_assign = (min_prec <= MW_PREC_CONDITIONAL);
  MwExp lhs = compile_primary(ctx, can_assign);
  lhs = compile_expr_from(ctx, lhs, min_prec);

  ctx->parse_depth--;
  return lhs;
}

/* ---------------------------------------------------------------------------
 * Statements, Control Flow, Fast-Range `for`, `var`, `struct` & `import`
 * --------------------------------------------------------------------------- */
static void compile_block(MwCompileCtx *ctx) {
  ctx->fn->scope_depth++;
  if (match_tok(ctx, MW_TOK_RIGHT_BRACE)) {
    pop_scope(ctx);
    return;
  }
  if (!match_tok(ctx, MW_TOK_LINE)) {
    /* Single-line block `{ stmt }` — NO newline allowed before `}` */
    if (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
        ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
      compile_definition(ctx);
    }
    consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' at end of block.");
    pop_scope(ctx);
    return;
  }
  ignore_newlines(ctx);
  while (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
         ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
    compile_definition(ctx);
    if (!ctx->lex.has_error) {
      consume_line(ctx, "Expect newline after statement.");
    }
  }
  consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after block.");
  pop_scope(ctx);
}

static void patch_jump_chain(MwCompileCtx *ctx, int32_t head, uint32_t target_pc) {
  while (head >= 0) {
    uint32_t *slot = &ctx->code[ctx->fn->code_base + (uint32_t)head];
    int32_t prev = MW_INSN_SE(*slot);
    *slot = mw_enc_se(MW_OP_JMP, (int32_t)target_pc - head - 1);
    head = prev;
  }
}

/* Emit fused jump-if-false for `if (cond)` / `while (cond)`:
 * turns `if (n < 2)` into a SINGLE `JMP_NLT_DYN_K` (1 insn instead of 5!) */
static uint32_t compile_cond_jmp_false(MwCompileCtx *ctx, bool *out_is_sc8) {
  *out_is_sc8 = false;
  MwExp cond = compile_expr(ctx, MW_PREC_LOWEST);

  /* Peephole fuse dynamic comparison CALL_1 (`<`, `<=`, `>`, `>=`) emitted by compile_expr! */
  uint32_t n = ctx->code_count - ctx->fn->code_base;
  if (n >= 3u) {
    uint32_t *c = ctx->code + ctx->fn->code_base;
    uint32_t strip = 0u;
    uint8_t want_base = cond.reg;
    if (MW_INSN_OP(c[n - 1u]) == MW_OP_MOV && MW_INSN_A(c[n - 1u]) == cond.reg) {
      want_base = (uint8_t)MW_INSN_B(c[n - 1u]);
      strip = 1u;
    }
    uint32_t ce = n - strip;
    if (ce >= 3u) {
      uint32_t i_m1 = c[ce - 3u];
      uint32_t i_m2 = c[ce - 2u];
      uint32_t i_cl = c[ce - 1u];
      if (MW_INSN_OP(i_cl) == MW_OP_CALL_1 && MW_INSN_A(i_cl) == want_base &&
          MW_INSN_OP(i_m1) == MW_OP_MOV && MW_INSN_A(i_m1) == want_base &&
          MW_INSN_OP(i_m2) == MW_OP_MOV && MW_INSN_A(i_m2) == (uint8_t)(want_base + 1u)) {
        uint16_t sym = (uint16_t)MW_INSN_D(i_cl);
        if (sym == MW_SYM_LT || sym == MW_SYM_LE || sym == MW_SYM_GT || sym == MW_SYM_GE) {
          uint8_t lhs_r = (uint8_t)MW_INSN_B(i_m1);
          uint8_t rhs_r = (uint8_t)MW_INSN_B(i_m2);
          /* Fuse preceding temp `LOAD_INT31 rhs_r, k` into SINGLE `JMP_NLT_DYN_K`! */
          if (sym == MW_SYM_LT && ce >= 4u &&
              rhs_r != lhs_r && (rhs_r & 0x7Fu) >= (cond.reg & 0x7Fu) &&
              MW_INSN_OP(c[ce - 4u]) == MW_OP_LOAD_INT31 && MW_INSN_A(c[ce - 4u]) == rhs_r) {
            int32_t k = MW_INSN_SD(c[ce - 4u]);
            if (k >= -128 && k <= 127) {
              ctx->code_count -= (4u + strip);
              free_exp(ctx, cond);
              *out_is_sc8 = true;
              return emit_word(ctx, mw_enc_asbsc(MW_OP_JMP_NLT_DYN_K, lhs_r, (int8_t)k, 0));
            }
          }
          uint8_t a_r = lhs_r, b_r = rhs_r;
          uint8_t jop = MW_OP_JMP_NLT_DYN;
          if (sym == MW_SYM_LE)      { jop = MW_OP_JMP_NLE_DYN; }
          else if (sym == MW_SYM_GT) { jop = MW_OP_JMP_NLT_DYN; a_r = rhs_r; b_r = lhs_r; }
          else if (sym == MW_SYM_GE) { jop = MW_OP_JMP_NLE_DYN; a_r = rhs_r; b_r = lhs_r; }
          ctx->code_count -= (3u + strip);
          free_exp(ctx, cond);
          *out_is_sc8 = true;
          return emit_word(ctx, mw_enc_absc(jop, a_r, b_r, 0));
        }
      }
    }
  }

  uint32_t jpc;
  if (cond.type == MW_TYPE_ID_BOOL) {
    jpc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_RAW_Z, cond.reg, 0));
  } else {
    cond = coerce_to_tagged(ctx, cond);
    jpc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_FALSE, cond.reg, 0));
  }
  free_exp(ctx, cond);
  return jpc;
}

static void patch_cond_jmp(MwCompileCtx *ctx, uint32_t jpc, bool is_sc8, uint32_t target_pc) {
  uint32_t *jf = &ctx->code[ctx->fn->code_base + jpc];
  int32_t rel = (int32_t)target_pc - (int32_t)jpc - 1;
  if (is_sc8) {
    if (rel >= -128 && rel <= 127) {
      *jf = mw_enc_absc((uint8_t)MW_INSN_OP(*jf), (uint8_t)MW_INSN_A(*jf),
                        (uint8_t)MW_INSN_B(*jf), (int8_t)rel);
    } else {
      comp_error(ctx, "Branch target out of 8-bit jump range.");
    }
  } else {
    if (rel < -32768 || rel > 32767) {
      comp_error(ctx, "Jump offset out of range.");
    } else {
      *jf = mw_enc_asd((uint8_t)MW_INSN_OP(*jf), (uint8_t)MW_INSN_A(*jf), (int16_t)rel);
    }
  }
}

static void compile_statement(MwCompileCtx *ctx) {
  if (match_tok(ctx, MW_TOK_LEFT_BRACE)) {
    compile_block(ctx);
    return;
  }
  if (match_tok(ctx, MW_TOK_IF)) {
    consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after 'if'.");
    ignore_newlines(ctx);
    bool is_sc8 = false;
    uint32_t jfalse_pc = compile_cond_jmp_false(ctx, &is_sc8);
    ignore_newlines(ctx);
    consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after condition.");

    compile_statement(ctx);
    if (match_tok(ctx, MW_TOK_ELSE)) {
      uint32_t jend_pc = emit_word(ctx, mw_enc_se(MW_OP_JMP, 0));
      uint32_t else_pc = ctx->code_count - ctx->fn->code_base;
      patch_cond_jmp(ctx, jfalse_pc, is_sc8, else_pc);
      compile_statement(ctx);
      uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
      ctx->code[ctx->fn->code_base + jend_pc] =
          mw_enc_se(MW_OP_JMP, (int32_t)(end_pc - jend_pc - 1u));
    } else {
      uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
      patch_cond_jmp(ctx, jfalse_pc, is_sc8, end_pc);
    }
    return;
  }
  if (match_tok(ctx, MW_TOK_WHILE)) {
    int32_t saved_start = ctx->fn->loop_start_pc;
    int32_t saved_breaks = ctx->fn->break_head;
    int32_t saved_conts = ctx->fn->continue_head;
    int8_t saved_depth = ctx->fn->loop_depth;
    uint8_t saved_is_for = (uint8_t)(ctx->fn->flags & MW_FN_LOOP_IS_FOR);

    uint32_t start_pc = ctx->code_count - ctx->fn->code_base;
    ctx->fn->loop_start_pc = (int32_t)start_pc;
    ctx->fn->break_head = -1;
    ctx->fn->continue_head = -1;
    ctx->fn->loop_depth = ctx->fn->scope_depth;
    ctx->fn->flags &= (uint8_t)~MW_FN_LOOP_IS_FOR;

    consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after 'while'.");
    ignore_newlines(ctx);
    bool is_sc8 = false;
    uint32_t jexit_pc = compile_cond_jmp_false(ctx, &is_sc8);
    ignore_newlines(ctx);
    consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after condition.");

    compile_statement(ctx);
    uint32_t back_pc = ctx->code_count - ctx->fn->code_base;
    emit_word(ctx, mw_enc_se(MW_OP_JMP, (int32_t)start_pc - (int32_t)back_pc - 1));

    uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
    patch_cond_jmp(ctx, jexit_pc, is_sc8, end_pc);
    patch_jump_chain(ctx, ctx->fn->break_head, end_pc);

    ctx->fn->loop_start_pc = saved_start;
    ctx->fn->break_head = saved_breaks;
    ctx->fn->continue_head = saved_conts;
    ctx->fn->loop_depth = saved_depth;
    ctx->fn->flags = (uint8_t)((ctx->fn->flags & ~MW_FN_LOOP_IS_FOR) | saved_is_for);
    return;
  }
  if (match_tok(ctx, MW_TOK_FOR)) {
    /* Fast-range fusion for `for (i in start...end)` / `for (i in start..end)` */
    int32_t saved_start = ctx->fn->loop_start_pc;
    int32_t saved_breaks = ctx->fn->break_head;
    int32_t saved_conts = ctx->fn->continue_head;
    int8_t saved_depth = ctx->fn->loop_depth;
    uint8_t saved_is_for = (uint8_t)(ctx->fn->flags & MW_FN_LOOP_IS_FOR);

    /* Outer hidden scope owns loop regs; inner scope owns loop variable `i` */
    ctx->fn->scope_depth++;
    int8_t outer_loop_depth = ctx->fn->scope_depth;
    uint8_t saved_next_raw = ctx->fn->next_raw;
    uint8_t saved_next_ref = ctx->fn->next_ref;

    consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after 'for'.");
    MwToken var_tok = ctx->lex.current;
    consume_tok(ctx, MW_TOK_NAME, "Expect loop variable name.");
    check_ident_len(ctx, &var_tok, "Variable name cannot be longer than 64 characters.");
    MwTypeId var_type = ctx->lex.is_strict ? MW_TYPE_ID_INT : MW_TYPE_ID_ANY;
    if (match_tok(ctx, MW_TOK_COLON)) {
      var_type = parse_type_expr(ctx);
    }
    consume_tok(ctx, MW_TOK_IN, "Expect 'in' after loop variable.");
    ignore_newlines(ctx);

    bool start_is_int_lit = (ctx->lex.current.type == MW_TOK_INT);
    MwExp start_e = compile_expr(ctx, MW_PREC_TERM); /* Parse above `..`/`...` (MW_PREC_RANGE) */
    bool can_fast_range =
        (ctx->lex.current.type == MW_TOK_DOTDOT || ctx->lex.current.type == MW_TOK_DOTDOTDOT) &&
        (var_type == MW_TYPE_ID_INT ||
         (start_is_int_lit && ctx->lex.next.type == MW_TOK_INT));
    if (can_fast_range) {
      bool incl = (ctx->lex.current.type == MW_TOK_DOTDOT);
      mw_lexer_advance(&ctx->lex);
      ignore_newlines(ctx);
      MwExp end_e = compile_expr(ctx, MW_PREC_TERM);
      ignore_newlines(ctx);
      consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after for clause.");

      ctx->fn->scope_depth++;
      if (var_type == MW_TYPE_ID_INT || (start_e.type == MW_TYPE_ID_INT && end_e.type == MW_TYPE_ID_INT)) {
        /* ZERO-ALLOC raw i32 FOR_I32_INC loop! */
        uint8_t ir = alloc_raw_regs(ctx, 2u); /* ir = i, ir+1 = limit */
        MwExp s_i32 = coerce_to_type(ctx, start_e, MW_TYPE_ID_INT);
        MwExp e_i32 = coerce_to_type(ctx, end_e, MW_TYPE_ID_INT);
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, ir, s_i32.reg, 0u));
        if (incl) {
          emit_word(ctx, mw_enc_absc(MW_OP_ADD_I32_IMM, (uint8_t)(ir + 1u), e_i32.reg, 1));
        } else {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, (uint8_t)(ir + 1u), e_i32.reg, 0u));
        }
        free_exp(ctx, e_i32);
        free_exp(ctx, s_i32);

        uint32_t lv_idx = ctx->local_count;
        MwCompLocal *l = &ctx->locals[ctx->local_count++];
        l->name_off = var_tok.start;
        l->name_len = (uint16_t)var_tok.length;
        l->type = MW_TYPE_ID_INT;
        l->reg = ir;
        l->slots = 1u;
        l->depth = ctx->fn->scope_depth;
        l->flags = 0u;

        uint32_t jskip = emit_word(ctx, mw_enc_absc(MW_OP_JMP_LE_I32, (uint8_t)(ir + 1u), ir, 0));
        uint32_t body_pc = ctx->code_count - ctx->fn->code_base;
        ctx->fn->loop_start_pc = (int32_t)body_pc;
        ctx->fn->break_head = -1;
        ctx->fn->continue_head = -1;
        ctx->fn->loop_depth = outer_loop_depth;
        ctx->fn->flags |= MW_FN_LOOP_IS_FOR;

        compile_statement(ctx);
        uint32_t step_pc = ctx->code_count - ctx->fn->code_base;
        patch_jump_chain(ctx, ctx->fn->continue_head, step_pc);
        if ((ctx->locals[lv_idx].flags & MW_LOCAL_FLAG_CAPTURED) != 0u) {
          emit_word(ctx, mw_enc_abc(MW_OP_CLOSE_UPVALS, ir, 0u, 0u));
        }
        uint32_t inc_pc = ctx->code_count - ctx->fn->code_base;
        emit_word(ctx, mw_enc_asd(MW_OP_FOR_I32_INC, ir,
                                  (int16_t)((int32_t)body_pc - (int32_t)inc_pc - 1)));
        uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
        int32_t skip_rel = (int32_t)end_pc - (int32_t)jskip - 1;
        if (skip_rel >= -128 && skip_rel <= 127) {
          ctx->code[ctx->fn->code_base + jskip] =
              mw_enc_absc(MW_OP_JMP_LE_I32, (uint8_t)(ir + 1u), ir, (int8_t)skip_rel);
        } else {
          comp_error(ctx, "For loop body exceeds 8-bit skip jump range.");
        }
        patch_jump_chain(ctx, ctx->fn->break_head, end_pc);
      } else {
        /* Dynamic zero-alloc int31 FOR_NUM_PREP + FOR_INT31_INC loop! */
        uint8_t ir = alloc_ref_reg(ctx);
        uint8_t lr = alloc_ref_reg(ctx);
        MwExp st = coerce_to_tagged(ctx, start_e);
        MwExp en = coerce_to_tagged(ctx, end_e);
        emit_word(ctx, mw_enc_abc(MW_OP_MOV, ir, st.reg, 0u));
        if (incl) {
          emit_word(ctx, mw_enc_absc(MW_OP_ADD_DYN_K, lr, en.reg, 1));
        } else {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, lr, en.reg, 0u));
        }
        free_exp(ctx, en);
        free_exp(ctx, st);

        uint32_t lv_idx = ctx->local_count;
        MwCompLocal *l = &ctx->locals[ctx->local_count++];
        l->name_off = var_tok.start;
        l->name_len = (uint16_t)var_tok.length;
        l->type = MW_TYPE_ID_ANY;
        l->reg = ir;
        l->slots = 1u;
        l->depth = ctx->fn->scope_depth;
        l->flags = 0u;

        uint32_t prep_pc = emit_word(ctx, mw_enc_asd(MW_OP_FOR_NUM_PREP, ir, 0));
        uint32_t body_pc = ctx->code_count - ctx->fn->code_base;
        ctx->fn->loop_start_pc = (int32_t)body_pc;
        ctx->fn->break_head = -1;
        ctx->fn->continue_head = -1;
        ctx->fn->loop_depth = outer_loop_depth;
        ctx->fn->flags |= MW_FN_LOOP_IS_FOR;

        compile_statement(ctx);
        uint32_t step_pc = ctx->code_count - ctx->fn->code_base;
        patch_jump_chain(ctx, ctx->fn->continue_head, step_pc);
        if ((ctx->locals[lv_idx].flags & MW_LOCAL_FLAG_CAPTURED) != 0u) {
          emit_word(ctx, mw_enc_abc(MW_OP_CLOSE_UPVALS, ir, 0u, 0u));
        }
        uint32_t inc_pc = ctx->code_count - ctx->fn->code_base;
        emit_word(ctx, mw_enc_asd(MW_OP_FOR_INT31_INC, ir,
                                  (int16_t)((int32_t)body_pc - (int32_t)inc_pc - 1)));
        uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
        ctx->code[ctx->fn->code_base + prep_pc] =
            mw_enc_asd(MW_OP_FOR_NUM_PREP, ir, (int16_t)(end_pc - prep_pc - 1u));
        patch_jump_chain(ctx, ctx->fn->break_head, end_pc);
      }
      pop_scope(ctx); /* pops loop var scope (also closes on break!) */
    } else {
      /* Finish parsing general sequence expression (e.g. `cond ? a : b`)! */
      MwExp seq_e = compile_expr_from(ctx, start_e, MW_PREC_LOWEST);
      ignore_newlines(ctx);
      consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after for clause.");

      ctx->fn->scope_depth++;
      uint8_t seq_r = alloc_ref_reg(ctx);
      uint8_t iter_r = alloc_ref_reg(ctx);
      uint8_t val_r = alloc_ref_reg(ctx);
      MwExp se = coerce_to_tagged(ctx, seq_e);
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, seq_r, se.reg, 0u));
      free_exp(ctx, se);
      emit_word(ctx, mw_enc_abc(MW_OP_LOAD_NULL, iter_r, 0u, 0u));

      uint32_t lv_idx = ctx->local_count;
      MwCompLocal *l = &ctx->locals[ctx->local_count++];
      l->name_off = var_tok.start;
      l->name_len = (uint16_t)var_tok.length;
      l->type = MW_TYPE_ID_ANY;
      l->reg = val_r;
      l->slots = 1u;
      l->depth = ctx->fn->scope_depth;
      l->flags = 0u;

      uint32_t iter_pc = ctx->code_count - ctx->fn->code_base;
      uint8_t c0 = alloc_ref_reg(ctx);
      uint8_t c1 = alloc_ref_reg(ctx);
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, c0, seq_r, 0u));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, c1, iter_r, 0u));
      emit_word(ctx, mw_enc_ad(MW_OP_CALL_1, c0, MW_SYM_ITERATE));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, iter_r, c0, 0u));
      uint32_t jexit_pc = emit_word(ctx, mw_enc_asd(MW_OP_JMP_FALSE, iter_r, 0));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, c0, seq_r, 0u));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, c1, iter_r, 0u));
      emit_word(ctx, mw_enc_ad(MW_OP_CALL_1, c0, MW_SYM_ITERATOR_VALUE));
      emit_word(ctx, mw_enc_abc(MW_OP_MOV, val_r, c0, 0u));
      ctx->fn->next_ref = (uint8_t)(c0 & 0x7Fu);

      ctx->fn->loop_start_pc = (int32_t)iter_pc;
      ctx->fn->break_head = -1;
      ctx->fn->continue_head = -1;
      ctx->fn->loop_depth = outer_loop_depth;
      ctx->fn->flags |= MW_FN_LOOP_IS_FOR;

      compile_statement(ctx);
      uint32_t step_pc = ctx->code_count - ctx->fn->code_base;
      patch_jump_chain(ctx, ctx->fn->continue_head, step_pc);
      if ((ctx->locals[lv_idx].flags & MW_LOCAL_FLAG_CAPTURED) != 0u) {
        emit_word(ctx, mw_enc_abc(MW_OP_CLOSE_UPVALS, val_r, 0u, 0u));
      }
      uint32_t back_pc = ctx->code_count - ctx->fn->code_base;
      emit_word(ctx, mw_enc_se(MW_OP_JMP, (int32_t)iter_pc - (int32_t)back_pc - 1));
      uint32_t end_pc = ctx->code_count - ctx->fn->code_base;
      ctx->code[ctx->fn->code_base + jexit_pc] =
          mw_enc_asd(MW_OP_JMP_FALSE, iter_r, (int16_t)(end_pc - jexit_pc - 1u));
      patch_jump_chain(ctx, ctx->fn->break_head, end_pc);
      pop_scope(ctx); /* pops loop var scope */
    }

    pop_scope(ctx); /* pops outer hidden scope */
    ctx->fn->next_raw = saved_next_raw;
    ctx->fn->next_ref = saved_next_ref;
    ctx->fn->loop_start_pc = saved_start;
    ctx->fn->break_head = saved_breaks;
    ctx->fn->continue_head = saved_conts;
    ctx->fn->loop_depth = saved_depth;
    ctx->fn->flags = (uint8_t)((ctx->fn->flags & ~MW_FN_LOOP_IS_FOR) | saved_is_for);
    return;
  }
  if (match_tok(ctx, MW_TOK_BREAK)) {
    if (ctx->fn->loop_start_pc < 0) {
      comp_error(ctx, "Cannot use 'break' outside of a loop.");
      return;
    }
    close_captured_locals_above(ctx, ctx->fn->loop_depth);
    uint32_t bpc = emit_word(ctx, mw_enc_se(MW_OP_JMP, ctx->fn->break_head));
    ctx->fn->break_head = (int32_t)bpc;
    return;
  }
  if (match_tok(ctx, MW_TOK_CONTINUE)) {
    if (ctx->fn->loop_start_pc < 0) {
      comp_error(ctx, "Cannot use 'continue' outside of a loop.");
      return;
    }
    close_captured_locals_above(ctx, ctx->fn->loop_depth);
    if ((ctx->fn->flags & MW_FN_LOOP_IS_FOR) != 0u) {
      uint32_t cpc = emit_word(ctx, mw_enc_se(MW_OP_JMP, ctx->fn->continue_head));
      ctx->fn->continue_head = (int32_t)cpc;
    } else {
      uint32_t cpc = ctx->code_count - ctx->fn->code_base;
      emit_word(ctx, mw_enc_se(MW_OP_JMP, ctx->fn->loop_start_pc - (int32_t)cpc - 1));
    }
    return;
  }
  if (match_tok(ctx, MW_TOK_RETURN)) {
    bool is_ctor = (ctx->fn->flags & MW_FN_IS_CTOR) != 0u;
    if (ctx->lex.current.type == MW_TOK_LINE || ctx->lex.current.type == MW_TOK_RIGHT_BRACE ||
        ctx->lex.current.type == MW_TOK_EOF) {
      emit_word(ctx, mw_enc_abc(is_ctor ? MW_OP_RETURN_THIS : MW_OP_RETURN_NULL, 0u, 0u, 0u));
      return;
    }
    if (is_ctor) {
      comp_error(ctx, "A constructor cannot return a value.");
      return;
    }
    MwExp e = compile_expr(ctx, MW_PREC_LOWEST);
    if ((ctx->fn->flags & MW_FN_DYNAMIC) != 0u) {
      if (ctx->fn->ret_type != MW_TYPE_ID_ANY && ctx->fn->ret_type != MW_TYPE_ID_VOID) {
        e = coerce_to_type(ctx, e, ctx->fn->ret_type);
      }
      e = coerce_to_tagged(ctx, e);
      emit_word(ctx, mw_enc_abc(MW_OP_RETURN, e.reg, 0u, 0u));
    } else if (mw_type_is_struct(e.type)) {
      emit_word(ctx, mw_enc_abc(MW_OP_RETURN_STRUCT, e.reg, e.slots, 0u));
    } else if (mw_type_is_raw_scalar(e.type)) {
      emit_word(ctx, mw_enc_abc(MW_OP_RETURN_RAW, e.reg, 0u, 0u));
    } else {
      e = coerce_to_tagged(ctx, e);
      emit_word(ctx, mw_enc_abc(MW_OP_RETURN, e.reg, 0u, 0u));
    }
    free_exp(ctx, e);
    return;
  }

  MwExp e = compile_expr(ctx, MW_PREC_LOWEST);
  free_exp(ctx, e);
}

/* ---------------------------------------------------------------------------
 * Attributes (`#attr`, `#!attr`, `#group(k=v, ...)`) & `import`
 * --------------------------------------------------------------------------- */
static void skip_attr_literal(MwCompileCtx *ctx) {
  if (match_tok(ctx, MW_TOK_MINUS)) {
    if (ctx->lex.current.type == MW_TOK_INT || ctx->lex.current.type == MW_TOK_FLOAT) {
      mw_lexer_advance(&ctx->lex);
      return;
    }
    comp_error(ctx, "Expect number after '-' in attribute.");
    return;
  }
  MwTokenType tt = ctx->lex.current.type;
  if (tt == MW_TOK_NAME || tt == MW_TOK_STRING || tt == MW_TOK_INT ||
      tt == MW_TOK_FLOAT || tt == MW_TOK_TRUE || tt == MW_TOK_FALSE || tt == MW_TOK_NULL) {
    mw_lexer_advance(&ctx->lex);
  } else {
    comp_error(ctx, "Expect attribute value literal.");
  }
}

static bool skip_attributes(MwCompileCtx *ctx) {
  bool saw_any = false;
  while (match_tok(ctx, MW_TOK_HASH)) {
    saw_any = true;
    (void)match_tok(ctx, MW_TOK_BANG);
    MwToken ktok = ctx->lex.current;
    consume_tok(ctx, MW_TOK_NAME, "Expect attribute name.");
    check_ident_len(ctx, &ktok, "Attribute name cannot be longer than 64 characters.");
    if (match_tok(ctx, MW_TOK_LEFT_PAREN)) {
      ignore_newlines(ctx);
      if (ctx->lex.current.type != MW_TOK_RIGHT_PAREN) {
        do {
          ignore_newlines(ctx);
          consume_tok(ctx, MW_TOK_NAME, "Expect attribute key name.");
          if (match_tok(ctx, MW_TOK_EQ)) {
            skip_attr_literal(ctx);
          }
          ignore_newlines(ctx);
        } while (match_tok(ctx, MW_TOK_COMMA));
      }
      consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after attribute group.");
    } else if (match_tok(ctx, MW_TOK_EQ)) {
      skip_attr_literal(ctx);
    }
    consume_line(ctx, "Expect newline after attribute.");
  }
  return saw_any;
}

static void compile_import(MwCompileCtx *ctx) {
  mw_lexer_advance(&ctx->lex); /* consume 'import' */
  ignore_newlines(ctx);
  if (ctx->lex.current.type != MW_TOK_STRING) {
    comp_error(ctx, "Expect a string after 'import'.");
    return;
  }
  MwToken mod_tok = ctx->lex.current;
  mw_lexer_advance(&ctx->lex);

  MwValue mod_str = make_unescaped_string(ctx, &mod_tok);
  uint16_t mod_k = add_const(ctx, mod_str);
  uint8_t mod_reg = alloc_ref_reg(ctx);
  /* META_DEF sub-op c = 3 (META_DEF_IMPORT): a = dst_mod_reg, b = 0, aux = mod_name_kidx */
  emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, mod_reg, 0u, 3u));
  emit_word(ctx, (uint32_t)mod_k);

  bool is_top = (ctx->fn->parent == NULL && ctx->fn->scope_depth == 0);
  if (match_tok(ctx, MW_TOK_FOR)) {
    ignore_newlines(ctx);
    do {
      ignore_newlines(ctx);
      MwToken src_tok = ctx->lex.current;
      consume_tok(ctx, MW_TOK_NAME, "Expect variable name to import.");
      check_ident_len(ctx, &src_tok, "Variable name cannot be longer than 64 characters.");
      MwToken alias_tok = src_tok;
      if (match_tok(ctx, MW_TOK_AS)) {
        alias_tok = ctx->lex.current;
        consume_tok(ctx, MW_TOK_NAME, "Expect alias name after 'as'.");
        check_ident_len(ctx, &alias_tok, "Variable name cannot be longer than 64 characters.");
      }

      MwValue var_str = MW_VAL_NULL;
      if (!mw_make_string(ctx->vm, (const uint8_t *)(ctx->lex.source + src_tok.start),
                          src_tok.length, &var_str)) {
        ctx->lex.has_oom = true;
      }
      uint16_t var_k = add_const(ctx, var_str);

      if (is_top) {
        MwModVarInfo *mv = add_mod_var(ctx, alias_tok.start, (uint16_t)alias_tok.length,
                                       MW_TYPE_ID_ANY, true, alias_tok.line);
        uint8_t dst_reg = alloc_ref_reg(ctx);
        /* META_DEF sub-op c = 4 (META_DEF_IMPORT_VAR): a = dst, b = mod_reg, aux = var_name_kidx */
        emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, dst_reg, mod_reg, 4u));
        emit_word(ctx, (uint32_t)var_k);
        if (mv != NULL) {
          emit_word(ctx, mw_enc_ad(MW_OP_SET_MODULE, dst_reg, mv->var_idx));
        }
        MwExp de = { dst_reg, 1u, true, MW_TYPE_ID_ANY };
        free_exp(ctx, de);
      } else {
        uint8_t dst_reg = add_local(ctx, alias_tok.start, (uint16_t)alias_tok.length, MW_TYPE_ID_ANY);
        emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, dst_reg, mod_reg, 4u));
        emit_word(ctx, (uint32_t)var_k);
      }
    } while (match_tok(ctx, MW_TOK_COMMA));
  }

  MwExp me = { mod_reg, 1u, true, MW_TYPE_ID_ANY };
  free_exp(ctx, me);
}

static void add_param_local(MwCompileCtx *ctx, const MwToken *pt, MwTypeId ptype);

static void compile_struct_def(MwCompileCtx *ctx) {
#if !MW_OPT_STRUCTS
  comp_error(ctx, "Value structs are disabled (MW_OPT_STRUCTS=0).");
  return;
#endif
  mw_lexer_advance(&ctx->lex); /* consume contextual 'struct' */
  MwToken name_tok = ctx->lex.current;
  consume_tok(ctx, MW_TOK_NAME, "Expect struct name.");
  check_ident_len(ctx, &name_tok, "Struct name cannot be longer than 64 characters.");
  consume_tok(ctx, MW_TOK_LEFT_BRACE, "Expect '{' before struct body.");
  ignore_newlines(ctx);

  if (ctx->struct_count >= MW_MAX_STRUCT_TYPES) {
    comp_error(ctx, "Too many struct types.");
    return;
  }
  uint32_t sidx = ctx->struct_count++;
  MwStructInfo *si = &ctx->structs[sidx];
  memset(si, 0, sizeof(*si));
  si->name_off = name_tok.start;
  si->name_len = (uint16_t)name_tok.length;
  MwTypeId self_type = (MwTypeId)(MW_TYPE_ID_STRUCT_BASE + sidx);
  uint8_t cls_reg = MW_REG_REF_BIT;

  while (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
         ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
    if (match_tok(ctx, MW_TOK_VAR)) {
      MwToken ftok = ctx->lex.current;
      if (ftok.type == MW_TOK_NAME || ftok.type == MW_TOK_FIELD) {
        mw_lexer_advance(&ctx->lex);
      } else {
        comp_error(ctx, "Expect field name in struct.");
        break;
      }
      consume_tok(ctx, MW_TOK_COLON, "Expect ': Type' on struct field.");
      MwTypeId ftype = parse_type_expr(ctx);
      if (si->field_count >= MW_MAX_STRUCT_FIELDS) {
        comp_error(ctx, "Too many fields in struct.");
        break;
      }
      MwStructFieldInfo *fi = &si->fields[si->field_count++];
      fi->name_off = ftok.start;
      fi->name_len = (uint16_t)ftok.length;
      fi->type = ftype;
      fi->slot_off = si->total_slots;
      si->total_slots = (uint8_t)(si->total_slots + type_slots(ctx, ftype));
      ignore_newlines(ctx);
    } else if (ctx->lex.current.type == MW_TOK_NAME) {
      /* Value struct method: compiled as static method on a hidden companion class! */
      if (!si->has_companion) {
        MwValue sname = MW_VAL_NULL;
        if (!mw_make_string(ctx->vm, (const uint8_t *)(ctx->lex.source + name_tok.start),
                            name_tok.length, &sname)) {
          ctx->lex.has_oom = true;
        }
        uint16_t nk = add_const(ctx, sname);
        cls_reg = alloc_ref_reg(ctx);
        emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, cls_reg, 0xFFu, 0u));
        emit_word(ctx, (uint32_t)nk);
        MwModVarInfo *mv = add_mod_var(ctx, name_tok.start, (uint16_t)name_tok.length,
                                       MW_TYPE_ID_ANY, true, name_tok.line);
        if (mv != NULL) {
          emit_word(ctx, mw_enc_ad(MW_OP_SET_MODULE, cls_reg, mv->var_idx));
          si->cls_var_idx = mv->var_idx;
          si->has_companion = 1u;
        }
      }
      MwToken mtok = ctx->lex.current;
      mw_lexer_advance(&ctx->lex);
      MwFnState mfn;
      memset(&mfn, 0, sizeof(mfn));
      mfn.parent = ctx->fn;
      mfn.local_base = ctx->local_count;
      mfn.code_base = ctx->code_count;
      mfn.const_base = ctx->const_count;
      mfn.upval_base = ctx->upval_count;
      mfn.scope_depth = 1;
      mfn.flags = MW_FN_DYNAMIC;
      mfn.loop_start_pc = -1;
      mfn.break_head = -1;
      mfn.continue_head = -1;
      mfn.class_idx = -1;
      mfn.fn_depth = (uint8_t)(ctx->fn->fn_depth + 1u);
      mfn.method_name_off = mtok.start;
      mfn.method_name_len = (uint16_t)mtok.length;
      ctx->fn = &mfn;

      /* ref_0 = companion class receiver; param 0 (ref_1) = boxed struct -> unboxed raw slots */
      (void)alloc_ref_reg(ctx);
      uint8_t self_preg = alloc_ref_reg(ctx);
      mfn.arity = 1u;
      uint8_t self_raw = alloc_raw_regs(ctx, si->total_slots);
      uint8_t skind = (uint8_t)(0x80u | ((si->total_slots - 1u) & 0x7Fu));
      emit_word(ctx, mw_enc_abc(MW_OP_GUARD_NUM, self_raw, self_preg, skind));

      /* Expose each struct field as a direct zero-cost local inside the struct method! */
      for (uint32_t fi = 0u; fi < si->field_count; fi++) {
        if (ctx->local_count < MW_MAX_LOCALS) {
          MwCompLocal *fl = &ctx->locals[ctx->local_count++];
          fl->name_off = si->fields[fi].name_off;
          fl->name_len = si->fields[fi].name_len;
          fl->type = si->fields[fi].type;
          fl->reg = (uint8_t)(self_raw + si->fields[fi].slot_off);
          fl->slots = 1u;
          fl->depth = 1;
          fl->flags = 0u;
        }
      }

      uint8_t mkind = 0u;
      if (match_tok(ctx, MW_TOK_LEFT_PAREN)) {
        mkind = 1u;
        ignore_newlines(ctx);
        if (ctx->lex.current.type != MW_TOK_RIGHT_PAREN) {
          do {
            ignore_newlines(ctx);
            MwToken pt = ctx->lex.current;
            consume_tok(ctx, MW_TOK_NAME, "Expect parameter name.");
            MwTypeId ptype = MW_TYPE_ID_ANY;
            if (match_tok(ctx, MW_TOK_COLON)) { ptype = parse_type_expr(ctx); }
            add_param_local(ctx, &pt, ptype);
            ignore_newlines(ctx);
          } while (match_tok(ctx, MW_TOK_COMMA));
        }
        consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after struct method parameters.");
      }
      if (match_tok(ctx, MW_TOK_ARROW)) {
        mfn.ret_type = parse_type_expr(ctx);
      }
      uint16_t sym = intern_method_sig(ctx, ctx->lex.source + mtok.start, mtok.length, 1u, mfn.arity);
      if (si->method_count < MW_MAX_STRUCT_METHODS) {
        MwStructMethodInfo *smi = &si->methods[si->method_count++];
        smi->name_off = mtok.start;
        smi->name_len = (uint16_t)mtok.length;
        smi->sym = sym;
        smi->ret_type = mfn.ret_type;
        smi->arity = (uint8_t)(mfn.arity - 1u);
        smi->kind = mkind;
      }
      consume_tok(ctx, MW_TOK_LEFT_BRACE, "Expect '{' before struct method body.");
      if (!match_tok(ctx, MW_TOK_RIGHT_BRACE)) {
        if (match_tok(ctx, MW_TOK_LINE)) {
          ignore_newlines(ctx);
          while (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
                 ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
            compile_definition(ctx);
            if (!ctx->lex.has_error && ctx->lex.current.type != MW_TOK_RIGHT_BRACE) {
              consume_line(ctx, "Expect newline after statement.");
            }
          }
        } else if (ctx->lex.current.type == MW_TOK_RETURN ||
                   ctx->lex.current.type == MW_TOK_IF ||
                   ctx->lex.current.type == MW_TOK_WHILE ||
                   ctx->lex.current.type == MW_TOK_FOR ||
                   ctx->lex.current.type == MW_TOK_VAR) {
          compile_definition(ctx);
        } else {
          MwExp body = compile_expr(ctx, MW_PREC_LOWEST);
          if (mfn.ret_type != MW_TYPE_ID_ANY && mfn.ret_type != MW_TYPE_ID_VOID) {
            body = coerce_to_type(ctx, body, mfn.ret_type);
          }
          body = coerce_to_tagged(ctx, body);
          emit_word(ctx, mw_enc_abc(MW_OP_RETURN, body.reg, 0u, 0u));
          free_exp(ctx, body);
        }
        consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after struct method body.");
      }
      MwValue mfn_val = finish_fn_state(ctx, &mfn, false);
      uint16_t fk = add_const_raw(ctx, mfn_val);
      emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, cls_reg, 1u, 1u));
      emit_word(ctx, ((uint32_t)fk << 16u) | (uint32_t)sym);
      ignore_newlines(ctx);
    } else {
      comp_error(ctx, "Expect 'var' field or method declaration in struct.");
      break;
    }
  }
  if (si->has_companion) {
    MwExp ce = { cls_reg, 1u, true, MW_TYPE_ID_ANY };
    free_exp(ctx, ce);
  }
  MW_UNUSED(self_type);
  consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after struct body.");
}

static void add_param_local(MwCompileCtx *ctx, const MwToken *pt, MwTypeId ptype) {
  check_ident_len(ctx, pt, "Parameter name cannot be longer than 64 characters.");
  if (has_local_in_current_scope(ctx, ctx->lex.source + pt->start, pt->length)) {
    comp_error_at(ctx, pt->line, "Duplicate parameter name.");
    return;
  }
  if (ctx->fn->arity >= MW_MAX_PARAMETERS) {
    comp_error_at(ctx, pt->line, "Cannot have more than 16 parameters.");
    return;
  }
  uint8_t preg = alloc_ref_reg(ctx);
  ctx->fn->arity++;
  if (mw_type_is_struct(ptype)) {
    uint8_t raw_r = add_local(ctx, pt->start, (uint16_t)pt->length, ptype);
    uint8_t slots = type_slots(ctx, ptype);
    uint8_t kind = (uint8_t)(0x80u | ((slots - 1u) & 0x7Fu));
    emit_word(ctx, mw_enc_abc(MW_OP_GUARD_NUM, raw_r, preg, kind));
  } else if (mw_type_is_raw_scalar(ptype)) {
    uint8_t raw_r = add_local(ctx, pt->start, (uint16_t)pt->length, ptype);
    uint8_t kind = MW_RAW_I32;
    if (ptype == MW_TYPE_ID_U32)        { kind = MW_RAW_U32; }
    else if (ptype == MW_TYPE_ID_U8)    { kind = MW_RAW_U8; }
    else if (ptype == MW_TYPE_ID_FLOAT) { kind = MW_RAW_F32; }
    else if (ptype == MW_TYPE_ID_BOOL)  { kind = MW_RAW_BOOL; }
    emit_word(ctx, mw_enc_abc(MW_OP_GUARD_NUM, raw_r, preg, kind));
  } else {
    emit_ref_type_guard(ctx, preg, ptype);
    if (ctx->local_count >= MW_MAX_LOCALS) {
      comp_error_at(ctx, pt->line, "Too many local variables.");
      return;
    }
    MwCompLocal *l = &ctx->locals[ctx->local_count++];
    l->name_off = pt->start;
    l->name_len = (uint16_t)pt->length;
    l->type = ptype;
    l->reg = preg;
    l->slots = 1u;
    l->depth = ctx->fn->scope_depth;
    l->flags = 0u;
  }
}

static MwExp compile_closure_literal(MwCompileCtx *ctx) {
  consume_tok(ctx, MW_TOK_LEFT_BRACE, "Expect '{' to start closure.");

  MwFnState child;
  memset(&child, 0, sizeof(child));
  child.parent = ctx->fn;
  child.local_base = ctx->local_count;
  child.code_base = ctx->code_count;
  child.const_base = ctx->const_count;
  child.upval_base = ctx->upval_count;
  child.scope_depth = 1;
  child.flags = (uint8_t)(MW_FN_DYNAMIC | MW_FN_IS_CLOSURE);
  child.loop_start_pc = -1;
  child.break_head = -1;
  child.continue_head = -1;
  child.class_idx = ctx->fn->class_idx;
  child.fn_depth = (uint8_t)(ctx->fn->fn_depth + 1u);
  ctx->fn = &child;

  /* Slot ref_0 is receiver (closure object) */
  (void)alloc_ref_reg(ctx);

  /* Optional `|a, b|` parameter list (`||` with 0 params is a Wren compile error!) */
  if (ctx->lex.current.type == MW_TOK_PIPEPIPE) {
    comp_error(ctx, "Expect parameter name after '|'.");
  } else if (match_tok(ctx, MW_TOK_PIPE)) {
    ignore_newlines(ctx);
    do {
      ignore_newlines(ctx);
      MwToken pt = ctx->lex.current;
      consume_tok(ctx, MW_TOK_NAME, "Expect parameter name.");
      MwTypeId ptype = MW_TYPE_ID_ANY;
      if (match_tok(ctx, MW_TOK_COLON)) {
        ptype = parse_type_expr(ctx);
      }
      add_param_local(ctx, &pt, ptype);
      ignore_newlines(ctx);
    } while (match_tok(ctx, MW_TOK_COMMA));
    consume_tok(ctx, MW_TOK_PIPE, "Expect '|' after closure parameters.");
  }

  /* Single-line `{ |x| expr }` implicitly returns `expr` (NO newline allowed before `}`);
   * multi-line `{\n ... \n}` requires newline after every statement before `}`! */
  if (match_tok(ctx, MW_TOK_RIGHT_BRACE)) {
    /* Empty closure body `{}` */
  } else if (!match_tok(ctx, MW_TOK_LINE)) {
    if (ctx->lex.current.type == MW_TOK_VAR || ctx->lex.current.type == MW_TOK_IF ||
        ctx->lex.current.type == MW_TOK_WHILE || ctx->lex.current.type == MW_TOK_FOR ||
        ctx->lex.current.type == MW_TOK_RETURN) {
      compile_definition(ctx);
    } else {
      MwExp e = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_LOWEST));
      emit_word(ctx, mw_enc_abc(MW_OP_RETURN, e.reg, 0u, 0u));
      free_exp(ctx, e);
    }
    consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after closure body.");
  } else {
    ignore_newlines(ctx);
    while (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
           ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
      compile_definition(ctx);
      if (!ctx->lex.has_error) {
        consume_line(ctx, "Expect newline after statement.");
      }
    }
    consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after closure body.");
  }

  /* Capture child's upvalue descriptors BEFORE finish_fn_state resets upval_count! */
  uint8_t nuv = child.upval_count;
  MwValue uv_desc_val = MW_VAL_NULL;
  if (nuv > 0u && !ctx->lex.has_error && !ctx->lex.has_oom) {
    uint32_t uoff = mw_alloc_raw(ctx->vm, (uint32_t)sizeof(MwObjRawBytes) + (uint32_t)nuv * 2u);
    if (uoff == 0u) {
      ctx->lex.has_oom = true;
    } else {
      MwObjRawBytes *rb = (MwObjRawBytes *)(ctx->vm->heap_base + uoff);
      rb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES, (uint32_t)nuv * 2u);
      uint8_t *dst = mw_raw_data(rb);
      for (uint32_t i = 0u; i < ctx->upval_count; i++) {
        MwCompUpval *u = &ctx->upvals[i];
        if (u->owner_depth != child.fn_depth) {
          continue;
        }
        bool is_loc = (u->flags & 1u) != 0u;
        bool is_raw = (u->flags & 2u) != 0u;
        uint16_t d = (uint16_t)((is_loc ? 0x8000u : 0u) |
                                (is_raw ? 0x4000u : 0u) |
                                (uint16_t)u->index);
        memcpy(dst + (uint32_t)u->uv_slot * 2u, &d, 2u);
      }
      uv_desc_val = mw_ram_val(uoff);
    }
  }

  MwValue fn_val = finish_fn_state(ctx, &child, false);

  /* Emit CLOSURE in parent function (kpool[k] = fn_val, kpool[k+1] = uv_desc_val if nuv > 0) */
  uint16_t fk = add_const_raw(ctx, fn_val);
  if (nuv > 0u) {
    (void)add_const_raw(ctx, uv_desc_val);
  }
  uint8_t dst_r = alloc_ref_reg(ctx);
  emit_word(ctx, mw_enc_ad(MW_OP_CLOSURE, dst_r, fk));
  MwExp out = { dst_r, 1u, true, MW_TYPE_ID_FN };
  return out;
}

static bool is_infix_op_method_tok(MwTokenType tt) {
  return tt == MW_TOK_PLUS || tt == MW_TOK_STAR || tt == MW_TOK_SLASH ||
         tt == MW_TOK_PERCENT || tt == MW_TOK_LT || tt == MW_TOK_LTEQ ||
         tt == MW_TOK_GT || tt == MW_TOK_GTEQ || tt == MW_TOK_EQEQ ||
         tt == MW_TOK_BANGEQ || tt == MW_TOK_AMP || tt == MW_TOK_PIPE ||
         tt == MW_TOK_CARET || tt == MW_TOK_LTLT || tt == MW_TOK_GTGT ||
         tt == MW_TOK_DOTDOT || tt == MW_TOK_DOTDOTDOT || tt == MW_TOK_IS;
}

static void compile_class_def(MwCompileCtx *ctx, bool is_foreign_class) {
  mw_lexer_advance(&ctx->lex); /* consume 'class' */
  MwToken name_tok = ctx->lex.current;
  consume_tok(ctx, MW_TOK_NAME, "Expect class name.");
  check_ident_len(ctx, &name_tok, "Class name cannot be longer than 64 characters.");

  if (ctx->class_count >= MW_MAX_CLASSES) {
    comp_error(ctx, "Too many classes.");
    return;
  }
  int8_t cls_idx = (int8_t)ctx->class_count++;
  MwClassCompInfo *ci = &ctx->classes[cls_idx];
  memset(ci, 0, sizeof(*ci));
  ci->name_off = name_tok.start;
  ci->name_len = (uint16_t)name_tok.length;
  ci->flags = is_foreign_class ? MW_CLASS_COMP_FOREIGN : 0u;

  uint8_t super_reg = 0xFFu;
  MwExp super_exp = { MW_REG_REF_BIT, 1u, false, MW_TYPE_ID_ANY };
  if (match_tok(ctx, MW_TOK_IS)) {
    super_exp = coerce_to_tagged(ctx, compile_expr(ctx, MW_PREC_CALL));
    super_reg = super_exp.reg;
  }

  /* Bind class variable in module scope (top-level) or local scope */
  bool is_top = (ctx->fn->parent == NULL && ctx->fn->scope_depth == 0);
  MwModVarInfo *mv = NULL;
  uint8_t cls_reg = 0u;
  if (is_top) {
    mv = add_mod_var(ctx, name_tok.start, (uint16_t)name_tok.length, MW_TYPE_ID_ANY,
                     true, name_tok.line);
    cls_reg = alloc_ref_reg(ctx);
  } else {
    cls_reg = add_local(ctx, name_tok.start, (uint16_t)name_tok.length, MW_TYPE_ID_ANY);
  }

  /* Emit placeholder META_DEF_CLASS (num_fields patched after parsing all methods!) */
  MwValue name_str = MW_VAL_NULL;
  if (!mw_make_string(ctx->vm, (const uint8_t *)(ctx->lex.source + name_tok.start),
                      name_tok.length, &name_str)) {
    ctx->lex.has_oom = true;
  }
  uint16_t name_k = add_const(ctx, name_str);
  emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, cls_reg, super_reg, 0u));
  uint32_t cls_aux_pc = emit_word(ctx, (uint32_t)name_k);
  if (super_reg != 0xFFu) {
    free_exp(ctx, super_exp);
  }
  if (is_top && mv != NULL) {
    emit_word(ctx, mw_enc_ad(MW_OP_SET_MODULE, cls_reg, mv->var_idx));
  }

  consume_tok(ctx, MW_TOK_LEFT_BRACE, "Expect '{' before class body.");
  ignore_newlines(ctx);

  while (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
         ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
    (void)skip_attributes(ctx);
    if (ctx->lex.current.type == MW_TOK_RIGHT_BRACE) {
      comp_error(ctx, "Expect method definition after attribute.");
      break;
    }

    bool is_foreign = match_tok(ctx, MW_TOK_FOREIGN);
    bool is_static = match_tok(ctx, MW_TOK_STATIC);
    bool is_ctor = match_tok(ctx, MW_TOK_CONSTRUCT);

    if (is_ctor) {
      if (is_static) {
        comp_error(ctx, "A constructor cannot be static.");
        break;
      }
      if (is_foreign) {
        comp_error(ctx, "A constructor cannot be foreign.");
        break;
      }
      if (ctx->lex.current.type == MW_TOK_STATIC) {
        comp_error(ctx, "A constructor cannot be static.");
        break;
      }
    }

    MwFnState mfn;
    memset(&mfn, 0, sizeof(mfn));
    mfn.parent = ctx->fn;
    mfn.local_base = ctx->local_count;
    mfn.code_base = ctx->code_count;
    mfn.const_base = ctx->const_count;
    mfn.upval_base = ctx->upval_count;
    mfn.scope_depth = 1;
    mfn.flags = (uint8_t)(MW_FN_DYNAMIC | MW_FN_IS_CLASS_METHOD |
                          (is_ctor ? MW_FN_IS_CTOR : 0u) |
                          (is_static ? MW_FN_IS_STATIC : 0u));
    mfn.loop_start_pc = -1;
    mfn.break_head = -1;
    mfn.continue_head = -1;
    mfn.class_idx = cls_idx;
    mfn.fn_depth = (uint8_t)(ctx->fn->fn_depth + 1u);
    ctx->fn = &mfn;

    /* ref_0 = synthetic `this` local (capturable by closures inside methods!) */
    uint8_t this_reg = alloc_ref_reg(ctx);
    if (ctx->local_count < MW_MAX_LOCALS) {
      MwCompLocal *tl = &ctx->locals[ctx->local_count++];
      tl->name_off = 0u;
      tl->name_len = 0u;
      tl->type = MW_TYPE_ID_ANY;
      tl->reg = this_reg;
      tl->slots = 1u;
      tl->depth = 0;
      tl->flags = MW_LOCAL_FLAG_SYNTH_THIS;
    }

    MwToken mtok = ctx->lex.current;
    uint16_t sym = 0u;

    if (mtok.type == MW_TOK_LEFT_BRACKET) {
      /* Subscript getter `[a, ...]` or setter `[a, ...]=(val)` */
      if (is_ctor) {
        comp_error(ctx, "A constructor cannot be a subscript operator.");
      }
      mw_lexer_advance(&ctx->lex);
      ignore_newlines(ctx);
      if (ctx->lex.current.type == MW_TOK_RIGHT_BRACKET) {
        comp_error(ctx, "Subscript operator must have at least one parameter.");
        mw_lexer_advance(&ctx->lex);
      } else {
        uint8_t n_idx = 0u;
        do {
          ignore_newlines(ctx);
          MwToken pt = ctx->lex.current;
          consume_tok(ctx, MW_TOK_NAME, "Expect parameter name.");
          MwTypeId ptype = MW_TYPE_ID_ANY;
          if (match_tok(ctx, MW_TOK_COLON)) {
            ptype = parse_type_expr(ctx);
          }
          add_param_local(ctx, &pt, ptype);
          n_idx++;
          ignore_newlines(ctx);
        } while (match_tok(ctx, MW_TOK_COMMA));
        consume_tok(ctx, MW_TOK_RIGHT_BRACKET, "Expect ']' after subscript parameters.");
        bool is_set = match_tok(ctx, MW_TOK_EQ);
        if (is_set) {
          consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after '=' in subscript setter.");
          ignore_newlines(ctx);
          MwToken vt = ctx->lex.current;
          consume_tok(ctx, MW_TOK_NAME, "Expect setter value parameter.");
          MwTypeId vtype = MW_TYPE_ID_ANY;
          if (match_tok(ctx, MW_TOK_COLON)) {
            vtype = parse_type_expr(ctx);
          }
          add_param_local(ctx, &vt, vtype);
          ignore_newlines(ctx);
          consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after subscript setter parameter.");
        }
        sym = intern_subscript_sig(ctx, n_idx, is_set);
      }
    } else if (mtok.type == MW_TOK_BANG || mtok.type == MW_TOK_TILDE) {
      /* Prefix-only unary operator (`!` or `~`) */
      if (is_ctor) {
        comp_error(ctx, "A constructor cannot be a unary operator.");
      }
      mw_lexer_advance(&ctx->lex);
      mfn.method_name_off = mtok.start;
      mfn.method_name_len = (uint16_t)mtok.length;
      sym = (mtok.type == MW_TOK_BANG) ? MW_SYM_NOT : MW_SYM_BIT_NOT;
    } else if (mtok.type == MW_TOK_MINUS) {
      /* Unary `-` OR infix `-(other)` */
      if (is_ctor) {
        comp_error(ctx, "A constructor cannot be an operator.");
      }
      mw_lexer_advance(&ctx->lex);
      mfn.method_name_off = mtok.start;
      mfn.method_name_len = (uint16_t)mtok.length;
      if (match_tok(ctx, MW_TOK_LEFT_PAREN)) {
        ignore_newlines(ctx);
        MwToken pt = ctx->lex.current;
        consume_tok(ctx, MW_TOK_NAME, "Expect parameter name for '-' operator.");
        MwTypeId ptype = MW_TYPE_ID_ANY;
        if (match_tok(ctx, MW_TOK_COLON)) { ptype = parse_type_expr(ctx); }
        add_param_local(ctx, &pt, ptype);
        ignore_newlines(ctx);
        consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after operator parameter.");
        sym = MW_SYM_SUB;
      } else {
        sym = MW_SYM_NEG;
      }
    } else if (is_infix_op_method_tok(mtok.type)) {
      /* Infix binary operator `+(other)`, `&(other)`, `is(other)`, etc. */
      if (is_ctor) {
        comp_error(ctx, "A constructor cannot be an infix operator.");
      }
      mw_lexer_advance(&ctx->lex);
      mfn.method_name_off = mtok.start;
      mfn.method_name_len = (uint16_t)mtok.length;
      consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after operator name.");
      ignore_newlines(ctx);
      MwToken pt = ctx->lex.current;
      consume_tok(ctx, MW_TOK_NAME, "Expect parameter name for infix operator.");
      MwTypeId ptype = MW_TYPE_ID_ANY;
      if (match_tok(ctx, MW_TOK_COLON)) { ptype = parse_type_expr(ctx); }
      add_param_local(ctx, &pt, ptype);
      ignore_newlines(ctx);
      consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after operator parameter.");
      sym = intern_method_sig(ctx, ctx->lex.source + mtok.start, mtok.length, 1u, 1u);
    } else if (mtok.type == MW_TOK_NAME) {
      mw_lexer_advance(&ctx->lex);
      check_ident_len(ctx, &mtok, "Method name cannot be longer than 64 characters.");
      mfn.method_name_off = mtok.start;
      mfn.method_name_len = (uint16_t)mtok.length;
      uint8_t mkind = 0u;
      if (match_tok(ctx, MW_TOK_EQ)) {
        if (is_ctor) {
          comp_error(ctx, "A constructor cannot be a setter.");
        }
        mkind = 2u;
        consume_tok(ctx, MW_TOK_LEFT_PAREN, "Expect '(' after '=' in setter.");
        ignore_newlines(ctx);
        MwToken pt = ctx->lex.current;
        consume_tok(ctx, MW_TOK_NAME, "Expect setter parameter name.");
        MwTypeId ptype = MW_TYPE_ID_ANY;
        if (match_tok(ctx, MW_TOK_COLON)) { ptype = parse_type_expr(ctx); }
        add_param_local(ctx, &pt, ptype);
        ignore_newlines(ctx);
        consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after setter parameter.");
      } else if (match_tok(ctx, MW_TOK_LEFT_PAREN)) {
        mkind = 1u;
        ignore_newlines(ctx);
        if (ctx->lex.current.type != MW_TOK_RIGHT_PAREN) {
          do {
            ignore_newlines(ctx);
            MwToken pt = ctx->lex.current;
            consume_tok(ctx, MW_TOK_NAME, "Expect parameter name.");
            MwTypeId ptype = MW_TYPE_ID_ANY;
            if (match_tok(ctx, MW_TOK_COLON)) {
              ptype = parse_type_expr(ctx);
            } else if (ctx->lex.is_strict) {
              comp_error_at(ctx, pt.line, "#!strict requires explicit type annotation on parameter.");
            }
            add_param_local(ctx, &pt, ptype);
            ignore_newlines(ctx);
          } while (match_tok(ctx, MW_TOK_COMMA));
        }
        consume_tok(ctx, MW_TOK_RIGHT_PAREN, "Expect ')' after parameters.");
      } else if (is_ctor) {
        comp_error(ctx, "A constructor must have a parameter list.");
      }
      mfn.method_kind = mkind;
      sym = intern_method_sig(ctx, ctx->lex.source + mtok.start, mtok.length, mkind, mfn.arity);
    } else {
      comp_error(ctx, "Expect method name in class body.");
      (void)finish_fn_state(ctx, &mfn, false);
      break;
    }

    if (match_tok(ctx, MW_TOK_ARROW)) {
      mfn.ret_type = parse_type_expr(ctx);
    }

    register_class_method(ctx, cls_idx, sym, is_static || is_ctor);

    if (is_foreign) {
      /* Foreign method has NO `{ ... }` body! Emit META_DEF foreign-method bind check! */
      (void)finish_fn_state(ctx, &mfn, false);
      uint8_t fmode = is_static ? 4u : 3u;
      emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, cls_reg, fmode, 1u));
      emit_word(ctx, (uint32_t)sym);
      ignore_newlines(ctx);
      continue;
    }

    consume_tok(ctx, MW_TOK_LEFT_BRACE, "Expect '{' before method body.");
    if (match_tok(ctx, MW_TOK_RIGHT_BRACE)) {
      /* Empty method body `{}` */
    } else if (!match_tok(ctx, MW_TOK_LINE)) {
      if (ctx->lex.current.type == MW_TOK_VAR || ctx->lex.current.type == MW_TOK_IF ||
          ctx->lex.current.type == MW_TOK_WHILE || ctx->lex.current.type == MW_TOK_FOR ||
          ctx->lex.current.type == MW_TOK_RETURN) {
        compile_definition(ctx);
      } else {
        MwExp e = compile_expr(ctx, MW_PREC_LOWEST);
        if (!is_ctor) {
          if (mfn.ret_type != MW_TYPE_ID_ANY && mfn.ret_type != MW_TYPE_ID_VOID) {
            e = coerce_to_type(ctx, e, mfn.ret_type);
          }
          e = coerce_to_tagged(ctx, e);
          emit_word(ctx, mw_enc_abc(MW_OP_RETURN, e.reg, 0u, 0u));
        }
        free_exp(ctx, e);
      }
      consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after method body.");
    } else {
      ignore_newlines(ctx);
      while (ctx->lex.current.type != MW_TOK_RIGHT_BRACE &&
             ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error) {
        compile_definition(ctx);
        if (!ctx->lex.has_error) {
          consume_line(ctx, "Expect newline after statement.");
        }
      }
      consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after method body.");
    }

    MwValue mfn_val = finish_fn_state(ctx, &mfn, is_ctor);

    uint16_t fk = add_const_raw(ctx, mfn_val);
    uint8_t bind_mode = is_ctor ? 2u : (is_static ? 1u : 0u);
    emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, cls_reg, bind_mode, 1u));
    emit_word(ctx, ((uint32_t)fk << 16u) | (uint32_t)sym);
    ignore_newlines(ctx);
  }
  consume_tok(ctx, MW_TOK_RIGHT_BRACE, "Expect '}' after class body.");

  /* Patch is_foreign_class (bit 24) + num_fields (bits 23..16) + name_k (bits 15..0)! */
  ctx->code[ctx->fn->code_base + cls_aux_pc] =
      ((uint32_t)(is_foreign_class ? 1u : 0u) << 24u) |
      ((uint32_t)ci->num_fields << 16u) |
      (uint32_t)name_k;

  if (is_top) {
    MwExp ce = { cls_reg, 1u, true, MW_TYPE_ID_ANY };
    free_exp(ctx, ce);
  }
}

static void compile_definition(MwCompileCtx *ctx) {
  if (ctx->lex.current.type == MW_TOK_HASH) {
    (void)skip_attributes(ctx);
    if (ctx->lex.current.type == MW_TOK_FOREIGN) {
      mw_lexer_advance(&ctx->lex);
      if (ctx->lex.current.type != MW_TOK_CLASS) {
        comp_error(ctx, "Expect 'class' after 'foreign'.");
        return;
      }
      compile_class_def(ctx, true);
      return;
    }
    if (ctx->lex.current.type == MW_TOK_CLASS) {
      compile_class_def(ctx, false);
      return;
    }
    comp_error(ctx, "Attributes can only be applied to classes and methods.");
    return;
  }

  if (match_tok(ctx, MW_TOK_FOREIGN)) {
    if (ctx->lex.current.type != MW_TOK_CLASS) {
      comp_error(ctx, "Expect 'class' after 'foreign'.");
      return;
    }
    compile_class_def(ctx, true);
    return;
  }

  if (ctx->lex.current.type == MW_TOK_CLASS) {
    compile_class_def(ctx, false);
    return;
  }

  if (ctx->lex.current.type == MW_TOK_IMPORT) {
    compile_import(ctx);
    return;
  }

  /* Contextual `struct Name { ... }` — LL(1) disjoint from `var struct = 1`! */
  if (ctx->lex.current.type == MW_TOK_NAME && tok_eq_cstr(ctx, &ctx->lex.current, "struct") &&
      ctx->lex.next.type == MW_TOK_NAME) {
    compile_struct_def(ctx);
    return;
  }

  if (match_tok(ctx, MW_TOK_VAR)) {
    MwToken name_tok = ctx->lex.current;
    consume_tok(ctx, MW_TOK_NAME, "Expect variable name.");
    check_ident_len(ctx, &name_tok, "Variable name cannot be longer than 64 characters.");
    MwTypeId decl_type = MW_TYPE_ID_ANY;
    bool has_explicit_type = false;
    if (match_tok(ctx, MW_TOK_COLON)) {
      decl_type = parse_type_expr(ctx);
      has_explicit_type = true;
    }
    bool has_init = match_tok(ctx, MW_TOK_EQ);
    if (ctx->lex.is_strict && !has_explicit_type && !has_init) {
      comp_error(ctx, "#!strict requires explicit type or initializer for 'var'.");
      return;
    }

    if (has_init) {
      ignore_newlines(ctx);
      MwExp init;
#if MW_OPT_TYPED_LISTS
      /* `var xs: List<Int> = []` directly creates a homogeneous TypedList! */
      if (mw_type_is_typed_list(decl_type) &&
          ctx->lex.current.type == MW_TOK_LEFT_BRACKET &&
          ctx->lex.next.type == MW_TOK_RIGHT_BRACKET) {
        mw_lexer_advance(&ctx->lex);
        mw_lexer_advance(&ctx->lex);
        uint8_t eshift = (decl_type == MW_TYPE_ID_LIST_U8) ? 0u : 2u;
        uint8_t ekind = MW_RAW_I32;
        if (decl_type == MW_TYPE_ID_LIST_U8)       { ekind = MW_RAW_U8; }
        else if (decl_type == MW_TYPE_ID_LIST_U32) { ekind = MW_RAW_U32; }
        else if (decl_type == MW_TYPE_ID_LIST_F32) { ekind = MW_RAW_F32; }
        uint8_t lr = alloc_ref_reg(ctx);
        emit_word(ctx, mw_enc_abc(MW_OP_META_DEF, lr, eshift, 2u));
        emit_word(ctx, ((uint32_t)ekind << 16u));
        init.reg = lr;
        init.slots = 1u;
        init.is_temp = true;
        init.type = decl_type;
      } else
#endif
      {
        init = compile_expr(ctx, MW_PREC_LOWEST);
      }
      if (!has_explicit_type) {
        if (ctx->lex.is_strict) {
          if (init.type == MW_TYPE_ID_NULL || init.type == MW_TYPE_ID_ANY) {
            comp_error(ctx, "#!strict cannot infer concrete type from null/Any.");
            free_exp(ctx, init);
            return;
          }
          decl_type = init.type;
        } else if (mw_type_is_struct(init.type) || mw_type_is_typed_list(init.type)) {
          decl_type = init.type;
        }
      }
      init = coerce_to_type(ctx, init, decl_type);
      bool use_mod = (ctx->fn->parent == NULL && ctx->fn->scope_depth == 0 &&
                      !mw_type_is_raw_scalar(decl_type) && !mw_type_is_struct(decl_type) &&
                      !ctx->lex.is_strict);
      if (use_mod) {
        MwModVarInfo *mv = add_mod_var(ctx, name_tok.start, (uint16_t)name_tok.length,
                                       decl_type, true, name_tok.line);
        if (mv != NULL) {
          emit_word(ctx, mw_enc_ad(MW_OP_SET_MODULE, init.reg, mv->var_idx));
        }
        free_exp(ctx, init);
      } else {
        uint8_t reg = add_local(ctx, name_tok.start, (uint16_t)name_tok.length, decl_type);
        if (type_slots(ctx, decl_type) > 1u) {
          emit_word(ctx, mw_enc_abc(MW_OP_STRUCT_COPY, reg, init.reg, type_slots(ctx, decl_type)));
        } else {
          emit_word(ctx, mw_enc_abc(MW_OP_MOV, reg, init.reg, 0u));
        }
        free_exp(ctx, init);
      }
    } else {
      bool use_mod = (ctx->fn->parent == NULL && ctx->fn->scope_depth == 0 &&
                      !mw_type_is_raw_scalar(decl_type) && !mw_type_is_struct(decl_type) &&
                      !ctx->lex.is_strict);
      if (use_mod) {
        (void)add_mod_var(ctx, name_tok.start, (uint16_t)name_tok.length,
                          decl_type, true, name_tok.line);
      } else {
        uint8_t reg = add_local(ctx, name_tok.start, (uint16_t)name_tok.length, decl_type);
        if (mw_type_is_raw_scalar(decl_type)) {
          emit_word(ctx, mw_enc_asd(MW_OP_LOAD_I32_IMM, reg, 0));
        } else {
          emit_word(ctx, mw_enc_abc(MW_OP_LOAD_NULL, reg, 0u, 0u));
        }
      }
    }
    return;
  }

  compile_statement(ctx);
}

/* ===========================================================================
 * Public Compilation Entrypoints
 * =========================================================================== */
MwResult mw_compile_source(MwVM *vm, const char *module_name,
                           const char *source, size_t len, MwValue *out_fn) {
  if (vm == NULL || source == NULL || out_fn == NULL) {
    return MW_RESULT_COMPILE_ERROR;
  }

  MwRootScope outer = mw_roots_enter(vm);

  /* Allocate MwObjModule for top-level classes & module variables BEFORE inhibiting GC */
  MwValue mod_name_val = MW_VAL_NULL;
  if (!mw_make_cstring(vm, (module_name != NULL) ? module_name : "main", &mod_name_val)) {
    mw_roots_leave(&outer);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwRoot rmn = mw_root_push(&outer, mod_name_val);
  MwValue mod_val = MW_VAL_NULL;
  if (!mw_new_module(vm, mw_root_get(&outer, rmn), &mod_val)) {
    mw_roots_leave(&outer);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwRoot rmod = mw_root_push(&outer, mod_val);

  /* Allocate MwCompileCtx inside arena scratch (0 malloc, 8-byte aligned, <128B on C stack!) */
  uint32_t ctx_alloc = (uint32_t)sizeof(MwObjRawBytes) + (uint32_t)sizeof(MwCompileCtx) + 8u;
  uint32_t ctx_off = mw_alloc_raw(vm, ctx_alloc);
  if (ctx_off == 0u) {
    mw_roots_leave(&outer);
    return MW_RESULT_OUT_OF_MEMORY;
  }
  MwObjRawBytes *ctx_rb = (MwObjRawBytes *)(vm->heap_base + ctx_off);
  ctx_rb->hdr.word = mw_hdr_make(MW_OBJ_RAW_BYTES, MW_RAW_FLAG_BYTES,
                                 (uint32_t)sizeof(MwCompileCtx) + 8u);
  MwRoot rctx = mw_root_push(&outer, mw_ram_val(ctx_off));

  bool prev_inhibit = vm->heap.gc_inhibit;
  vm->heap.gc_inhibit = true;

  uintptr_t raw_addr = (uintptr_t)mw_raw_data(ctx_rb);
  MwCompileCtx *ctx = (MwCompileCtx *)((raw_addr + 7u) & ~(uintptr_t)7u);
  memset(ctx, 0, sizeof(*ctx));
  ctx->vm = vm;
  ctx->module_val = mw_root_get(&outer, rmod);

  mw_lexer_init(&ctx->lex, vm, module_name, source, len);

  MwFnState top_fn;
  memset(&top_fn, 0, sizeof(top_fn));
  top_fn.loop_start_pc = -1;
  top_fn.break_head = -1;
  top_fn.continue_head = -1;
  top_fn.class_idx = -1;
  ctx->fn = &top_fn;

  ignore_newlines(ctx);

  /* Module-prolog `#!strict` directive (disambiguated cleanly from `#!/` shebang & `#!attr`!) */
  if (ctx->lex.current.type == MW_TOK_HASH && ctx->lex.next.type == MW_TOK_BANG) {
    const char *p = ctx->lex.source + ctx->lex.next.start + ctx->lex.next.length;
    const char *end = ctx->lex.source + ctx->lex.source_len;
    while (p < end && (*p == ' ' || *p == '\t')) { p++; }
    if ((size_t)(end - p) >= 6u && memcmp(p, "strict", 6u) == 0 &&
        (p + 6u == end || p[6] == '\n' || p[6] == '\r' || p[6] == ' ' || p[6] == '\t' || p[6] == '/')) {
      mw_lexer_advance(&ctx->lex); /* # */
      mw_lexer_advance(&ctx->lex); /* ! */
      mw_lexer_advance(&ctx->lex); /* strict */
      ctx->lex.is_strict = true;
      ignore_newlines(ctx);
    }
  }

  while (ctx->lex.current.type != MW_TOK_EOF && !ctx->lex.has_error && !ctx->lex.has_oom) {
    compile_definition(ctx);
    if (!ctx->lex.has_error && ctx->lex.current.type != MW_TOK_EOF) {
      consume_line(ctx, "Expect newline after statement.");
    }
  }

  /* Verify all forward-referenced uppercase module variables were actually defined! */
  if (!ctx->lex.has_error && !ctx->lex.has_oom) {
    for (uint32_t i = 0u; i < ctx->mod_var_count; i++) {
      const MwModVarInfo *mv = &ctx->mod_vars[i];
      if (mv->static_cls_idx < 0 && (mv->flags & MW_MODVAR_DEFINED) == 0u) {
        comp_error_at(ctx, (int)mv->first_use_line, "Variable is used but not defined.");
        break;
      }
    }
  }

  MwValue fn_val = finish_fn_state(ctx, &top_fn, false);
  bool had_err = ctx->lex.has_error;
  bool had_oom = ctx->lex.has_oom;

  vm->heap.gc_inhibit = prev_inhibit;
  MW_UNUSED(rctx);
  mw_roots_leave(&outer);

  if (had_oom) {
    return MW_RESULT_OUT_OF_MEMORY;
  }
  if (had_err) {
    return MW_RESULT_COMPILE_ERROR;
  }
  *out_fn = fn_val;
  return MW_RESULT_OK;
}

MwResult mw_interpret(MwVM *vm, const char *module, const char *source, size_t length) {
  if (vm == NULL || source == NULL) {
    return MW_RESULT_COMPILE_ERROR;
  }
  if (length == 0u) {
    length = strlen(source);
  }
  MwValue fn = MW_VAL_NULL;
  MwResult cr = mw_compile_source(vm, module, source, length, &fn);
  if (cr != MW_RESULT_OK) {
    return cr;
  }
  /* Register compiled module in vm->modules so mw_has_module / mw_get_variable / Meta find it */
  if (mw_is_ram_obj(fn) && mw_is_ram_obj(vm->modules)) {
    MwRootScope rs = mw_roots_enter(vm);
    MwRoot rfn = mw_root_push(&rs, fn);
    MwValue mod_v = ((const MwObjFn *)mw_as_obj(vm, fn))->module;
    if (mw_is_ram_obj(mod_v)) {
      MwValue mname = ((const MwObjModule *)mw_as_obj(vm, mod_v))->name;
      (void)mw_map_set(vm, vm->modules, mname, mod_v);
    }
    fn = mw_root_get(&rs, rfn);
    mw_roots_leave(&rs);
  }
  return mw_vm_exec_fn(vm, fn, NULL);
}

#else
typedef int mw_compiler_iso_c99_nonempty_tu_;
#endif /* MW_OPT_COMPILER */
