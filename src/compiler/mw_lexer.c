#include "compiler/mw_compiler.h"

#if MW_OPT_COMPILER

static char lex_peek(const MwLexer *lex) {
  return (lex->pos < lex->source_len) ? lex->source[lex->pos] : '\0';
}

static char lex_peek_next(const MwLexer *lex) {
  return (lex->pos < lex->source_len && (lex->source_len - lex->pos) > 1u)
             ? lex->source[lex->pos + 1u]
             : '\0';
}

static char lex_next_char(MwLexer *lex) {
  if (lex->pos >= lex->source_len) {
    return '\0';
  }
  char c = lex->source[lex->pos++];
  if (c == '\n') {
    lex->line++;
  }
  return c;
}

static bool lex_match_char(MwLexer *lex, char expected) {
  if (lex_peek(lex) != expected) {
    return false;
  }
  (void)lex_next_char(lex);
  return true;
}

static bool is_ident_start(char c) {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z') || c == '_';
}

static bool is_ident_char(char c) {
  return is_ident_start(c) || (c >= '0' && c <= '9');
}

static bool is_digit(char c) {
  return c >= '0' && c <= '9';
}

static bool is_hex_digit(char c) {
  return is_digit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

void mw_lexer_error(MwLexer *lex, int line, const char *msg) {
  lex->has_error = true;
  if (lex->vm != NULL && lex->vm->config.error_fn != NULL) {
    lex->vm->config.error_fn(lex->vm, MW_ERROR_COMPILE,
                             lex->module_name != NULL ? lex->module_name : "<script>",
                             line, msg);
  }
}

static MwTokenType match_keyword(const char *s, uint32_t len) {
  switch (len) {
    case 2u:
      if (s[0] == 'a' && s[1] == 's') return MW_TOK_AS;
      if (s[0] == 'i' && s[1] == 'f') return MW_TOK_IF;
      if (s[0] == 'i' && s[1] == 'n') return MW_TOK_IN;
      if (s[0] == 'i' && s[1] == 's') return MW_TOK_IS;
      break;
    case 3u:
      if (memcmp(s, "for", 3u) == 0) return MW_TOK_FOR;
      if (memcmp(s, "var", 3u) == 0) return MW_TOK_VAR;
      break;
    case 4u:
      if (memcmp(s, "else", 4u) == 0) return MW_TOK_ELSE;
      if (memcmp(s, "null", 4u) == 0) return MW_TOK_NULL;
      if (memcmp(s, "this", 4u) == 0) return MW_TOK_THIS;
      if (memcmp(s, "true", 4u) == 0) return MW_TOK_TRUE;
      break;
    case 5u:
      if (memcmp(s, "break", 5u) == 0) return MW_TOK_BREAK;
      if (memcmp(s, "class", 5u) == 0) return MW_TOK_CLASS;
      if (memcmp(s, "false", 5u) == 0) return MW_TOK_FALSE;
      if (memcmp(s, "super", 5u) == 0) return MW_TOK_SUPER;
      if (memcmp(s, "while", 5u) == 0) return MW_TOK_WHILE;
      break;
    case 6u:
      if (memcmp(s, "import", 6u) == 0) return MW_TOK_IMPORT;
      if (memcmp(s, "return", 6u) == 0) return MW_TOK_RETURN;
      if (memcmp(s, "static", 6u) == 0) return MW_TOK_STATIC;
      break;
    case 7u:
      if (memcmp(s, "foreign", 7u) == 0) return MW_TOK_FOREIGN;
      break;
    case 8u:
      if (memcmp(s, "continue", 8u) == 0) return MW_TOK_CONTINUE;
      break;
    case 9u:
      if (memcmp(s, "construct", 9u) == 0) return MW_TOK_CONSTRUCT;
      break;
    default:
      break;
  }
  return MW_TOK_NAME;
}

static void skip_line_comment(MwLexer *lex) {
  while (lex_peek(lex) != '\n' && lex_peek(lex) != '\0') {
    (void)lex_next_char(lex);
  }
}

static void skip_block_comment(MwLexer *lex) {
  int nesting = 1;
  while (nesting > 0) {
    if (lex_peek(lex) == '\0') {
      mw_lexer_error(lex, lex->line, "Unterminated block comment.");
      return;
    }
    if (lex_peek(lex) == '/' && lex_peek_next(lex) == '*') {
      (void)lex_next_char(lex);
      (void)lex_next_char(lex);
      nesting++;
    } else if (lex_peek(lex) == '*' && lex_peek_next(lex) == '/') {
      (void)lex_next_char(lex);
      (void)lex_next_char(lex);
      nesting--;
    } else {
      (void)lex_next_char(lex);
    }
  }
}

static MwToken make_tok(MwTokenType type, uint32_t start, uint32_t len, int line) {
  MwToken t;
  memset(&t, 0, sizeof(t));
  t.type = type;
  t.start = start;
  t.length = len;
  t.line = line;
  return t;
}

static int hex_digit_val(char c) {
  if (c >= '0' && c <= '9') {
    return (int)(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return (int)(c - 'a') + 10;
  }
  if (c >= 'A' && c <= 'F') {
    return (int)(c - 'A') + 10;
  }
  return -1;
}

static bool validate_hex_escape(MwLexer *lex, uint32_t digits, bool is_byte, uint32_t *out_val) {
  uint32_t val = 0u;
  for (uint32_t i = 0u; i < digits; i++) {
    char p = lex_peek(lex);
    if (p == '"' || p == '\0') {
      mw_lexer_error(lex, lex->line,
                     is_byte ? "Incomplete byte escape sequence."
                             : "Incomplete Unicode escape sequence.");
      return false;
    }
    int d = hex_digit_val(p);
    if (d < 0) {
      mw_lexer_error(lex, lex->line,
                     is_byte ? "Invalid byte escape sequence."
                             : "Invalid Unicode escape sequence.");
      return false;
    }
    (void)lex_next_char(lex);
    val = (val << 4u) | (uint32_t)d;
  }
  *out_val = val;
  return true;
}

static MwToken read_raw_string(MwLexer *lex) {
  int start_line = lex->line;
  /* Consume the 2nd and 3rd opening `"` */
  (void)lex_next_char(lex);
  (void)lex_next_char(lex);

  uint32_t raw_start = (uint32_t)lex->pos;
  bool has_first_nl = false;
  uint32_t first_nl_pos = 0u;
  bool leading_only_ws = true;

  bool has_last_nl = false;
  uint32_t last_nl_pos = 0u;
  bool trailing_only_ws = false;

  uint32_t close_pos = raw_start;

  for (;;) {
    uint32_t char_pos = (uint32_t)lex->pos;
    char c = lex_next_char(lex);
    char c1 = lex_peek(lex);
    char c2 = lex_peek_next(lex);

    if (c == '\r') {
      continue;
    }

    if (c == '\n') {
      if (!has_first_nl) {
        has_first_nl = true;
        first_nl_pos = char_pos;
      }
      has_last_nl = true;
      last_nl_pos = char_pos;
      trailing_only_ws = true;
    }

    if (c == '"' && c1 == '"' && c2 == '"') {
      close_pos = char_pos;
      (void)lex_next_char(lex);
      (void)lex_next_char(lex);
      break;
    }

    bool is_ws = (c == ' ' || c == '\t');
    if (c != '\n' && !is_ws) {
      trailing_only_ws = false;
      if (!has_first_nl) {
        leading_only_ws = false;
      }
    }

    if (c == '\0' || c1 == '\0' || c2 == '\0') {
      mw_lexer_error(lex, lex->line, "Unterminated raw string.");
      lex->pos = lex->source_len;
      return make_tok(MW_TOK_ERROR, raw_start, 0u, lex->line);
    }
  }

  uint32_t content_start = (has_first_nl && leading_only_ws) ? (first_nl_pos + 1u) : raw_start;
  uint32_t content_end = (has_last_nl && trailing_only_ws) ? last_nl_pos : close_pos;
  if (has_last_nl && trailing_only_ws && content_end > content_start &&
      lex->source[content_end - 1u] == '\r') {
    content_end--;
  }

  uint32_t content_len = 0u;
  if (content_end > content_start) {
    content_len = content_end - content_start;
  } else {
    content_start = raw_start;
  }

  MwToken t = make_tok(MW_TOK_STRING, content_start, content_len, start_line);
  t.ival = 1; /* Raw triple-quoted string: compiler MUST NOT unescape! */
  return t;
}

static MwToken read_string(MwLexer *lex) {
  uint32_t content_start = (uint32_t)lex->pos;
  int start_line = lex->line;
  bool had_error = false;

  for (;;) {
    char c = lex_next_char(lex);
    if (c == '\0') {
      if (!had_error) {
        mw_lexer_error(lex, lex->line, "Unterminated string.");
      }
      return make_tok(MW_TOK_ERROR, content_start, 0u, lex->line);
    }
    if (c == '"') {
      uint32_t content_len = (uint32_t)(lex->pos - 1u) - content_start;
      if (had_error) {
        return make_tok(MW_TOK_ERROR, content_start, content_len, start_line);
      }
      MwToken t = make_tok(MW_TOK_STRING, content_start, content_len, start_line);
      t.ival = 0; /* Normal string: compiler unescapes */
      return t;
    }
    if (c == '\\') {
      int esc_line = lex->line;
      if (lex_peek(lex) == '\0') {
        if (!had_error) {
          mw_lexer_error(lex, esc_line, "Unterminated string.");
        }
        return make_tok(MW_TOK_ERROR, content_start, 0u, esc_line);
      }
      char esc = lex_next_char(lex);
      switch (esc) {
        case '"':
        case '\\':
        case '%':
        case '0':
        case 'a':
        case 'b':
        case 'e':
        case 'f':
        case 'n':
        case 'r':
        case 't':
        case 'v':
          break;
        case 'x': {
          uint32_t v = 0u;
          if (!validate_hex_escape(lex, 2u, true, &v)) {
            had_error = true;
          }
          break;
        }
        case 'u': {
          uint32_t v = 0u;
          if (!validate_hex_escape(lex, 4u, false, &v)) {
            had_error = true;
          }
          break;
        }
        case 'U': {
          uint32_t v = 0u;
          if (!validate_hex_escape(lex, 8u, false, &v)) {
            had_error = true;
          } else if (v > 0x10FFFFu) {
            mw_lexer_error(lex, esc_line, "Invalid Unicode escape sequence.");
            had_error = true;
          }
          break;
        }
        default:
          mw_lexer_error(lex, esc_line, "Invalid escape character.");
          had_error = true;
          break;
      }
    } else if (c == '%') {
      if (lex->num_parens >= MW_MAX_INTERP_NESTING) {
        mw_lexer_error(lex, lex->line, "Interpolation may only nest 8 levels deep.");
        return make_tok(MW_TOK_ERROR, content_start, 0u, lex->line);
      }
      if (!lex_match_char(lex, '(')) {
        mw_lexer_error(lex, lex->line, "Expect '(' after '%'.");
        had_error = true;
        continue;
      }
      lex->parens[lex->num_parens++] = 1;
      uint32_t content_len = (uint32_t)(lex->pos - 2u) - content_start;
      if (had_error) {
        return make_tok(MW_TOK_ERROR, content_start, content_len, start_line);
      }
      MwToken t = make_tok(MW_TOK_INTERPOLATION, content_start, content_len, start_line);
      t.ival = 0;
      return t;
    }
  }
}

static MwToken read_number(MwLexer *lex, uint32_t start, int start_line) {
  bool is_hex = false;
  bool is_float = false;

  if (lex->source[start] == '0' && lex_peek(lex) == 'x') {
    is_hex = true;
    (void)lex_next_char(lex);
    uint32_t hex_digits = 0u;
    while (is_hex_digit(lex_peek(lex))) {
      (void)lex_next_char(lex);
      hex_digits++;
    }
    if (hex_digits == 0u || is_ident_char(lex_peek(lex))) {
      while (is_ident_char(lex_peek(lex))) {
        (void)lex_next_char(lex);
      }
      mw_lexer_error(lex, start_line, "Invalid hex literal.");
      return make_tok(MW_TOK_ERROR, start, (uint32_t)lex->pos - start, start_line);
    }
  } else {
    while (is_digit(lex_peek(lex))) {
      (void)lex_next_char(lex);
    }
    if (lex_peek(lex) == '.' && is_digit(lex_peek_next(lex))) {
      is_float = true;
      (void)lex_next_char(lex);
      while (is_digit(lex_peek(lex))) {
        (void)lex_next_char(lex);
      }
    }
    if (lex_peek(lex) == 'e' || lex_peek(lex) == 'E') {
      is_float = true;
      (void)lex_next_char(lex);
      if (lex_peek(lex) == '+' || lex_peek(lex) == '-') {
        (void)lex_next_char(lex);
      }
      if (!is_digit(lex_peek(lex))) {
        mw_lexer_error(lex, start_line, "Unterminated scientific notation.");
        return make_tok(MW_TOK_ERROR, start, (uint32_t)lex->pos - start, start_line);
      }
      while (is_digit(lex_peek(lex))) {
        (void)lex_next_char(lex);
      }
    }
  }

  uint32_t len = (uint32_t)lex->pos - start;
  if (is_hex) {
    uint64_t hv = 0u;
    bool ovf = false;
    if (!mw_hex_to_u64((const uint8_t *)(lex->source + start + 2u), len - 2u, &hv, &ovf) ||
        ovf || hv > (uint64_t)INT64_MAX) {
      mw_lexer_error(lex, start_line,
                     (ovf || hv > (uint64_t)INT64_MAX) ? "Number literal is too large."
                                                       : "Invalid hex literal.");
      return make_tok(MW_TOK_ERROR, start, len, start_line);
    }
    MwToken t = make_tok(MW_TOK_INT, start, len, start_line);
    t.ival = (int64_t)hv;
    t.fval = (MwFloat)hv;
    return t;
  }

  if (!is_float) {
    uint64_t acc = 0u;
    bool fits_i64 = true;
    for (uint32_t i = 0u; i < len; i++) {
      uint32_t d = (uint32_t)(lex->source[start + i] - '0');
      if (acc > (uint64_t)(INT64_MAX / 10)) {
        fits_i64 = false;
        break;
      }
      acc = acc * 10u + d;
    }
    if (fits_i64 && acc <= (uint64_t)INT64_MAX) {
      MwToken t = make_tok(MW_TOK_INT, start, len, start_line);
      t.ival = (int64_t)acc;
      t.fval = (MwFloat)acc;
      return t;
    }
  }

  MwFloat fv = MW_F(0.0);
  bool ovf = false;
  if (!mw_str_to_num((const uint8_t *)(lex->source + start), len, &fv, &ovf)) {
    mw_lexer_error(lex, start_line, ovf ? "Number literal is too large." : "Invalid number literal.");
    return make_tok(MW_TOK_ERROR, start, len, start_line);
  }
  MwToken t = make_tok(MW_TOK_FLOAT, start, len, start_line);
  t.fval = fv;
  return t;
}

static MwToken scan_token(MwLexer *lex) {
  for (;;) {
    uint32_t start = (uint32_t)lex->pos;
    int start_line = lex->line;
    char c = lex_next_char(lex);

    switch (c) {
      case '\0':
        if (lex->num_parens > 0u) {
          lex->num_parens = 0u;
          if (!lex->has_error) {
            mw_lexer_error(lex, start_line, "Unterminated string interpolation.");
          }
        }
        return make_tok(MW_TOK_EOF, start, 0u, start_line);
      case ' ':
      case '\r':
      case '\t':
        continue;
      case '\n':
        return make_tok(MW_TOK_LINE, start, 1u, start_line);
      case '(':
        if (lex->num_parens > 0u) {
          lex->parens[lex->num_parens - 1u]++;
        }
        return make_tok(MW_TOK_LEFT_PAREN, start, 1u, start_line);
      case ')':
        if (lex->num_parens > 0u && --lex->parens[lex->num_parens - 1u] == 0) {
          lex->num_parens--;
          return read_string(lex);
        }
        return make_tok(MW_TOK_RIGHT_PAREN, start, 1u, start_line);
      case '[': return make_tok(MW_TOK_LEFT_BRACKET, start, 1u, start_line);
      case ']': return make_tok(MW_TOK_RIGHT_BRACKET, start, 1u, start_line);
      case '{': return make_tok(MW_TOK_LEFT_BRACE, start, 1u, start_line);
      case '}': return make_tok(MW_TOK_RIGHT_BRACE, start, 1u, start_line);
      case ':': return make_tok(MW_TOK_COLON, start, 1u, start_line);
      case ',': return make_tok(MW_TOK_COMMA, start, 1u, start_line);
      case '*': return make_tok(MW_TOK_STAR, start, 1u, start_line);
      case '%': return make_tok(MW_TOK_PERCENT, start, 1u, start_line);
      case '^': return make_tok(MW_TOK_CARET, start, 1u, start_line);
      case '+': return make_tok(MW_TOK_PLUS, start, 1u, start_line);
      case '~': return make_tok(MW_TOK_TILDE, start, 1u, start_line);
      case '?': return make_tok(MW_TOK_QUESTION, start, 1u, start_line);
      case '#':
        /* Ignore line-1 shebang `#!/...` (preserving `#!strict` and `#!attr`!) */
        if (start_line == 1 && lex_peek(lex) == '!' && lex_peek_next(lex) == '/') {
          skip_line_comment(lex);
          continue;
        }
        return make_tok(MW_TOK_HASH, start, 1u, start_line);
      case '-':
        if (lex_match_char(lex, '>')) {
          return make_tok(MW_TOK_ARROW, start, 2u, start_line);
        }
        return make_tok(MW_TOK_MINUS, start, 1u, start_line);
      case '.':
        if (lex_match_char(lex, '.')) {
          if (lex_match_char(lex, '.')) {
            return make_tok(MW_TOK_DOTDOTDOT, start, 3u, start_line);
          }
          return make_tok(MW_TOK_DOTDOT, start, 2u, start_line);
        }
        return make_tok(MW_TOK_DOT, start, 1u, start_line);
      case '/':
        if (lex_match_char(lex, '/')) {
          skip_line_comment(lex);
          continue;
        }
        if (lex_match_char(lex, '*')) {
          skip_block_comment(lex);
          continue;
        }
        return make_tok(MW_TOK_SLASH, start, 1u, start_line);
      case '|':
        return lex_match_char(lex, '|') ? make_tok(MW_TOK_PIPEPIPE, start, 2u, start_line)
                                        : make_tok(MW_TOK_PIPE, start, 1u, start_line);
      case '&':
        return lex_match_char(lex, '&') ? make_tok(MW_TOK_AMPAMP, start, 2u, start_line)
                                        : make_tok(MW_TOK_AMP, start, 1u, start_line);
      case '=':
        return lex_match_char(lex, '=') ? make_tok(MW_TOK_EQEQ, start, 2u, start_line)
                                        : make_tok(MW_TOK_EQ, start, 1u, start_line);
      case '!':
        return lex_match_char(lex, '=') ? make_tok(MW_TOK_BANGEQ, start, 2u, start_line)
                                        : make_tok(MW_TOK_BANG, start, 1u, start_line);
      case '<':
        if (lex_match_char(lex, '<')) { return make_tok(MW_TOK_LTLT, start, 2u, start_line); }
        if (lex_match_char(lex, '=')) { return make_tok(MW_TOK_LTEQ, start, 2u, start_line); }
        return make_tok(MW_TOK_LT, start, 1u, start_line);
      case '>':
        if (lex_match_char(lex, '>')) { return make_tok(MW_TOK_GTGT, start, 2u, start_line); }
        if (lex_match_char(lex, '=')) { return make_tok(MW_TOK_GTEQ, start, 2u, start_line); }
        return make_tok(MW_TOK_GT, start, 1u, start_line);
      case '"':
        if (lex_peek(lex) == '"' && lex_peek_next(lex) == '"') {
          return read_raw_string(lex);
        }
        return read_string(lex);
      default:
        if (is_digit(c)) {
          return read_number(lex, start, start_line);
        }
        if (c == '_') {
          MwTokenType ftype = lex_match_char(lex, '_') ? MW_TOK_STATIC_FIELD : MW_TOK_FIELD;
          while (is_ident_char(lex_peek(lex))) {
            (void)lex_next_char(lex);
          }
          return make_tok(ftype, start, (uint32_t)lex->pos - start, start_line);
        }
        if (is_ident_start(c)) {
          while (is_ident_char(lex_peek(lex))) {
            (void)lex_next_char(lex);
          }
          uint32_t len = (uint32_t)lex->pos - start;
          MwTokenType kw = match_keyword(lex->source + start, len);
          return make_tok(kw, start, len, start_line);
        }
        mw_lexer_error(lex, start_line, "Unexpected character.");
        return make_tok(MW_TOK_ERROR, start, 1u, start_line);
    }
  }
}

void mw_lexer_init(MwLexer *lex, MwVM *vm, const char *module_name,
                   const char *source, size_t len) {
  memset(lex, 0, sizeof(*lex));
  lex->source = source;
  lex->source_len = len;
  lex->module_name = module_name;
  lex->line = 1;
  lex->vm = vm;

  /* Strip optional UTF-8 BOM */
  if (len >= 3u && (uint8_t)source[0] == 0xEFu && (uint8_t)source[1] == 0xBBu &&
      (uint8_t)source[2] == 0xBFu) {
    lex->pos = 3u;
  }

  lex->next = scan_token(lex);
  mw_lexer_advance(lex);
}

void mw_lexer_advance(MwLexer *lex) {
  lex->previous = lex->current;
  lex->current = lex->next;
  if (lex->current.type != MW_TOK_EOF) {
    lex->next = scan_token(lex);
  }
}

#else
typedef int mw_lexer_iso_c99_nonempty_tu_;
#endif /* MW_OPT_COMPILER */
