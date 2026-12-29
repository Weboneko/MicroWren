#ifndef MW_COMPILER_H
#define MW_COMPILER_H

#include "core/mw_core.h"

#if MW_OPT_COMPILER

/* ===========================================================================
 * Layer-1 On-Target Single-Pass Register Compiler (Wren 0.4 + Gradual Types)
 *
 * Design invariants:
 *   - Zero AST allocation, zero <stdio.h>, zero <stdlib.h>
 *   - < 1 KB peak C stack: MwCompiler <= 128 B; locals/upvalues live in flat
 *     arena-backed scratch arrays inside MwCompileCtx
 *   - 100% Wren 0.4 backward compatible: 1 new token (`->`), 0 new reserved
 *     keywords (`struct` contextual, reuses `as`, module-prolog `#!strict`)
 * =========================================================================== */

#define MW_MAX_INTERP_NESTING 8u
#define MW_MAX_PARSE_DEPTH    64u
#define MW_MAX_LOCALS         256u
#define MW_MAX_STRUCT_FIELDS  16u
#define MW_MAX_STRUCT_TYPES   32u
#define MW_MAX_MOD_VARS       1024u
#define MW_MAX_PARAMETERS     16u
#define MW_MAX_IDENT_LEN      64u
#define MW_MAX_CLASS_FIELDS   255u

/* Compact 16-bit Gradual Type ID */
typedef uint16_t MwTypeId;

enum {
  MW_TYPE_ID_ANY      = 0x0000u,
  MW_TYPE_ID_VOID     = 0x0001u,
  MW_TYPE_ID_NULL     = 0x0002u,
  MW_TYPE_ID_BOOL     = 0x0003u,
  MW_TYPE_ID_INT      = 0x0004u, /* Raw unboxed signed int32_t */
  MW_TYPE_ID_U32      = 0x0005u, /* Raw unboxed unsigned uint32_t */
  MW_TYPE_ID_U8       = 0x0006u, /* Raw unboxed uint8_t */
  MW_TYPE_ID_FLOAT    = 0x0007u, /* Raw unboxed float32 */
  MW_TYPE_ID_NUM      = 0x0008u, /* Dynamic Wren Num */
  MW_TYPE_ID_STRING   = 0x0009u,
  MW_TYPE_ID_LIST     = 0x000Au,
  MW_TYPE_ID_MAP      = 0x000Bu,
  MW_TYPE_ID_RANGE    = 0x000Cu,
  MW_TYPE_ID_BYTEBUF  = 0x000Du,
  MW_TYPE_ID_FN       = 0x000Eu,
  MW_TYPE_ID_LIST_I32 = 0x0010u,
  MW_TYPE_ID_LIST_U32 = 0x0011u,
  MW_TYPE_ID_LIST_U8  = 0x0012u,
  MW_TYPE_ID_LIST_F32 = 0x0013u,
  MW_TYPE_ID_CLASS_BASE  = 0x0100u,
  MW_TYPE_ID_STRUCT_BASE = 0x4000u,
  MW_TYPE_FLAG_NULLABLE  = 0x8000u
};

static inline bool mw_type_is_raw_scalar(MwTypeId t) {
  return t == MW_TYPE_ID_INT || t == MW_TYPE_ID_U32 || t == MW_TYPE_ID_U8 ||
         t == MW_TYPE_ID_FLOAT || t == MW_TYPE_ID_BOOL;
}

static inline bool mw_type_is_typed_list(MwTypeId t) {
  MwTypeId b = (MwTypeId)(t & ~MW_TYPE_FLAG_NULLABLE);
  return b >= MW_TYPE_ID_LIST_I32 && b <= MW_TYPE_ID_LIST_F32;
}

static inline MwTypeId mw_type_typed_list_elem(MwTypeId t) {
  MwTypeId b = (MwTypeId)(t & ~MW_TYPE_FLAG_NULLABLE);
  if (b == MW_TYPE_ID_LIST_I32) { return MW_TYPE_ID_INT; }
  if (b == MW_TYPE_ID_LIST_U32) { return MW_TYPE_ID_U32; }
  if (b == MW_TYPE_ID_LIST_U8)  { return MW_TYPE_ID_U8; }
  if (b == MW_TYPE_ID_LIST_F32) { return MW_TYPE_ID_FLOAT; }
  return MW_TYPE_ID_ANY;
}

static inline bool mw_type_is_user_class(MwTypeId t) {
  MwTypeId b = (MwTypeId)(t & ~MW_TYPE_FLAG_NULLABLE);
  return b >= MW_TYPE_ID_CLASS_BASE && b < MW_TYPE_ID_STRUCT_BASE;
}

static inline bool mw_type_is_struct(MwTypeId t) {
  return (t & MW_TYPE_FLAG_NULLABLE) == 0u &&
         t >= MW_TYPE_ID_STRUCT_BASE && t < (MW_TYPE_ID_STRUCT_BASE + MW_MAX_STRUCT_TYPES);
}

/* Lexer Tokens (Wren 0.4 + TOKEN_ARROW `->`) */
typedef enum {
  MW_TOK_LEFT_PAREN = 0,
  MW_TOK_RIGHT_PAREN,
  MW_TOK_LEFT_BRACKET,
  MW_TOK_RIGHT_BRACKET,
  MW_TOK_LEFT_BRACE,
  MW_TOK_RIGHT_BRACE,
  MW_TOK_COLON,
  MW_TOK_DOT,
  MW_TOK_DOTDOT,
  MW_TOK_DOTDOTDOT,
  MW_TOK_COMMA,
  MW_TOK_STAR,
  MW_TOK_SLASH,
  MW_TOK_PERCENT,
  MW_TOK_HASH,
  MW_TOK_PLUS,
  MW_TOK_MINUS,
  MW_TOK_ARROW,        /* `->` (only new token!) */
  MW_TOK_LTLT,
  MW_TOK_GTGT,
  MW_TOK_PIPE,
  MW_TOK_PIPEPIPE,
  MW_TOK_CARET,
  MW_TOK_AMP,
  MW_TOK_AMPAMP,
  MW_TOK_BANG,
  MW_TOK_TILDE,
  MW_TOK_QUESTION,
  MW_TOK_EQ,
  MW_TOK_LT,
  MW_TOK_GT,
  MW_TOK_LTEQ,
  MW_TOK_GTEQ,
  MW_TOK_EQEQ,
  MW_TOK_BANGEQ,

  /* Keywords (100% Wren 0.4 exact — zero new reserved keywords!) */
  MW_TOK_AS,
  MW_TOK_BREAK,
  MW_TOK_CLASS,
  MW_TOK_CONSTRUCT,
  MW_TOK_CONTINUE,
  MW_TOK_ELSE,
  MW_TOK_FALSE,
  MW_TOK_FOR,
  MW_TOK_FOREIGN,
  MW_TOK_IF,
  MW_TOK_IMPORT,
  MW_TOK_IN,
  MW_TOK_IS,
  MW_TOK_NULL,
  MW_TOK_RETURN,
  MW_TOK_STATIC,
  MW_TOK_SUPER,
  MW_TOK_THIS,
  MW_TOK_TRUE,
  MW_TOK_VAR,
  MW_TOK_WHILE,

  /* Identifiers, Fields & Literals */
  MW_TOK_FIELD,        /* _name */
  MW_TOK_STATIC_FIELD, /* __name */
  MW_TOK_NAME,
  MW_TOK_INT,          /* Exact integer literal */
  MW_TOK_FLOAT,        /* Floating-point literal */
  MW_TOK_STRING,
  MW_TOK_INTERPOLATION,
  MW_TOK_LINE,
  MW_TOK_EOF,
  MW_TOK_ERROR
} MwTokenType;

typedef struct {
  MwTokenType type;
  uint32_t    start;   /* Byte offset into source (zero heap alloc!) */
  uint32_t    length;
  int         line;
  int64_t     ival;    /* For MW_TOK_INT */
  MwFloat     fval;    /* For MW_TOK_FLOAT */
} MwToken;

typedef struct {
  const char *source;
  size_t      source_len;
  const char *module_name;
  size_t      pos;
  int         line;
  int         parens[MW_MAX_INTERP_NESTING];
  uint32_t    num_parens;
  MwToken     previous;
  MwToken     current;
  MwToken     next;
  bool        has_error;
  bool        has_oom;
  bool        is_strict;
  MwVM       *vm;
} MwLexer;

void mw_lexer_init(MwLexer *lex, MwVM *vm, const char *module_name,
                   const char *source, size_t len);
void mw_lexer_advance(MwLexer *lex);
void mw_lexer_error(MwLexer *lex, int line, const char *msg);

/* Compile source into an executable MwObjFn (placed in *out_fn). */
MwResult mw_compile_source(MwVM *vm, const char *module_name,
                           const char *source, size_t len, MwValue *out_fn);

#endif /* MW_OPT_COMPILER */

#endif /* MW_COMPILER_H */
