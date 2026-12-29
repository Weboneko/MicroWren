#include "core/mw_core.h"
#include "core/mw_core_ext.h"
#include "core/mw_fiber.h"
#include "vm/mw_mwb.h"
#ifndef MW_SKIP_CORE_ROM_BOOT
#include "core/mw_core_rom.inc"
#endif

/* ===========================================================================
 * 1. Freestanding snprintf-Free Formatters & strtod-Free Number Parsers
 * =========================================================================== */

size_t mw_u32_to_str(uint32_t v, char buf[16]) {
  char tmp[12];
  size_t n = 0u;
  if (v == 0u) {
    buf[0] = '0';
    buf[1] = '\0';
    return 1u;
  }
  while (v > 0u) {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  for (size_t i = 0u; i < n; i++) {
    buf[i] = tmp[n - 1u - i];
  }
  buf[n] = '\0';
  return n;
}

size_t mw_i32_to_str(int32_t v, char buf[16]) {
  if (v < 0) {
    buf[0] = '-';
    uint32_t mag = 0u - (uint32_t)v; /* Zero signed-overflow UB on INT32_MIN */
    return 1u + mw_u32_to_str(mag, buf + 1);
  }
  return mw_u32_to_str((uint32_t)v, buf);
}

size_t mw_u64_to_str(uint64_t v, char buf[24]) {
  char tmp[22];
  size_t n = 0u;
  if (v == 0u) {
    buf[0] = '0';
    buf[1] = '\0';
    return 1u;
  }
  while (v > 0u) {
    tmp[n++] = (char)('0' + (v % 10u));
    v /= 10u;
  }
  for (size_t i = 0u; i < n; i++) {
    buf[i] = tmp[n - 1u - i];
  }
  buf[n] = '\0';
  return n;
}

/* Powers-of-10 scaling table for snprintf-free %.*g float formatting */
static MwFloat scale_pow10(MwFloat x, int exp10) {
#if MW_OPT_FLOAT64
  static const double k_pos[9] = {
    1e1, 1e2, 1e4, 1e8, 1e16, 1e32, 1e64, 1e128, 1e256
  };
  static const double k_neg[9] = {
    1e-1, 1e-2, 1e-4, 1e-8, 1e-16, 1e-32, 1e-64, 1e-128, 1e-256
  };
  const int max_bit = 9;
#else
  static const float k_pos[6] = {
    1e1f, 1e2f, 1e4f, 1e8f, 1e16f, 1e32f
  };
  static const float k_neg[6] = {
    1e-1f, 1e-2f, 1e-4f, 1e-8f, 1e-16f, 1e-32f
  };
  const int max_bit = 6;
#endif
  if (exp10 > 0) {
    uint32_t e = (uint32_t)exp10;
    for (int i = 0; i < max_bit && e != 0u; i++) {
      if ((e & 1u) != 0u) {
        x *= k_pos[i];
      }
      e >>= 1u;
    }
  } else if (exp10 < 0) {
    uint32_t e = (uint32_t)(-exp10);
    for (int i = 0; i < max_bit && e != 0u; i++) {
      if ((e & 1u) != 0u) {
        x *= k_neg[i];
      }
      e >>= 1u;
    }
  }
  return x;
}

size_t mw_float_to_str(MwFloat d, char buf[32]) {
  if (isnan(d)) {
    memcpy(buf, "nan", 4u);
    return 3u;
  }
  if (isinf(d)) {
    if (d < MW_F(0.0)) {
      memcpy(buf, "-infinity", 10u);
      return 9u;
    }
    memcpy(buf, "infinity", 9u);
    return 8u;
  }
  if (d == MW_F(0.0)) {
    if (signbit(d) != 0) {
      memcpy(buf, "-0", 3u);
      return 2u;
    }
    memcpy(buf, "0", 2u);
    return 1u;
  }

  size_t pos = 0u;
  if (d < MW_F(0.0)) {
    buf[pos++] = '-';
    d = -d;
  }

  /* Fast exact integer path (no scientific notation below 10^MW_FMT_PREC) */
#if MW_OPT_FLOAT64
  const MwFloat max_int_f = 99999999999999.0; /* 10^14 - 1 */
  const uint64_t pow_prec = 100000000000000ULL;
  const uint64_t pow_prec_m1 = 10000000000000ULL;
#else
  const MwFloat max_int_f = 9999999.0f; /* 10^7 - 1 */
  const uint64_t pow_prec = 10000000ULL;
  const uint64_t pow_prec_m1 = 1000000ULL;
#endif
  if (d <= max_int_f) {
    uint64_t iv = (uint64_t)d;
    if ((MwFloat)iv == d) {
      return pos + mw_u64_to_str(iv, buf + pos);
    }
  }

  /* Estimate base-10 exponent e10 so scaled in [1.0, 10.0) */
  int e10 = 0;
  MwFloat s = d;
#if MW_OPT_FLOAT64
  if (s >= 1e256) { s *= 1e-256; e10 += 256; }
  if (s >= 1e128) { s *= 1e-128; e10 += 128; }
  if (s >= 1e64)  { s *= 1e-64;  e10 += 64;  }
  if (s < 1e-255) { s *= 1e256;  e10 -= 256; }
  if (s < 1e-127) { s *= 1e128;  e10 -= 128; }
  if (s < 1e-63)  { s *= 1e64;   e10 -= 64;  }
#endif
  if (s >= MW_F(1e32))  { s *= MW_F(1e-32); e10 += 32; }
  if (s >= MW_F(1e16))  { s *= MW_F(1e-16); e10 += 16; }
  if (s >= MW_F(1e8))   { s *= MW_F(1e-8);  e10 += 8;  }
  if (s >= MW_F(1e4))   { s *= MW_F(1e-4);  e10 += 4;  }
  if (s >= MW_F(1e2))   { s *= MW_F(1e-2);  e10 += 2;  }
  if (s >= MW_F(1e1))   { s *= MW_F(1e-1);  e10 += 1;  }
  if (s < MW_F(1e-31))  { s *= MW_F(1e32);  e10 -= 32; }
  if (s < MW_F(1e-15))  { s *= MW_F(1e16);  e10 -= 16; }
  if (s < MW_F(1e-7))   { s *= MW_F(1e8);   e10 -= 8;  }
  if (s < MW_F(1e-3))   { s *= MW_F(1e4);   e10 -= 4;  }
  if (s < MW_F(1e-1))   { s *= MW_F(1e2);   e10 -= 2;  }
  if (s < MW_F(1.0))    { s *= MW_F(10.0);  e10 -= 1;  }
  while (s >= MW_F(10.0)) { s *= MW_F(0.1); e10++; }
  while (s < MW_F(1.0))   { s *= MW_F(10.0); e10--; }

  /* Scale to MW_FMT_PREC significant digits and round */
  MwFloat scaled = s * (MwFloat)pow_prec_m1 + MW_F(0.5);
  uint64_t mant = (uint64_t)scaled;
  if (mant >= pow_prec) {
    mant /= 10u;
    e10++;
  }

  char digs[24];
  size_t nd = mw_u64_to_str(mant, digs);
  /* Strip trailing zeros */
  while (nd > 1u && digs[nd - 1u] == '0') {
    nd--;
  }

  /* Match printf %.*g rule: fixed-point if -4 <= e10 < MW_FMT_PREC, else scientific */
  if (e10 >= -4 && e10 < MW_FMT_PREC) {
    if (e10 < 0) {
      buf[pos++] = '0';
      buf[pos++] = '.';
      for (int z = -1; z > e10; z--) {
        buf[pos++] = '0';
      }
      memcpy(buf + pos, digs, nd);
      pos += nd;
    } else {
      size_t int_digits = (size_t)e10 + 1u;
      if (int_digits >= nd) {
        memcpy(buf + pos, digs, nd);
        pos += nd;
        for (size_t z = nd; z < int_digits; z++) {
          buf[pos++] = '0';
        }
      } else {
        memcpy(buf + pos, digs, int_digits);
        pos += int_digits;
        buf[pos++] = '.';
        memcpy(buf + pos, digs + int_digits, nd - int_digits);
        pos += nd - int_digits;
      }
    }
  } else {
    buf[pos++] = digs[0];
    if (nd > 1u) {
      buf[pos++] = '.';
      memcpy(buf + pos, digs + 1u, nd - 1u);
      pos += nd - 1u;
    }
    buf[pos++] = 'e';
    if (e10 < 0) {
      buf[pos++] = '-';
      e10 = -e10;
    } else {
      buf[pos++] = '+';
    }
    if (e10 < 10) {
      buf[pos++] = '0';
    }
    pos += mw_u32_to_str((uint32_t)e10, buf + pos);
  }
  buf[pos] = '\0';
  return pos;
}

static bool is_ascii_ws(uint8_t c) {
  return c == ' ' || c == '\t' || c == '\n' || c == '\r' || c == '\v' || c == '\f';
}

bool mw_hex_to_u64(const uint8_t *s, size_t len, uint64_t *out, bool *out_overflow) {
  if (out_overflow != NULL) { *out_overflow = false; }
  if (len == 0u) {
    return false;
  }
  uint64_t acc = 0u;
  for (size_t i = 0u; i < len; i++) {
    uint8_t c = s[i];
    uint32_t d;
    if (c >= '0' && c <= '9') {
      d = (uint32_t)(c - '0');
    } else if (c >= 'a' && c <= 'f') {
      d = (uint32_t)(c - 'a' + 10);
    } else if (c >= 'A' && c <= 'F') {
      d = (uint32_t)(c - 'A' + 10);
    } else {
      return false;
    }
    if (acc > (UINT64_MAX >> 4u)) {
      if (out_overflow != NULL) { *out_overflow = true; }
      return false;
    }
    acc = (acc << 4u) | d;
  }
  *out = acc;
  return true;
}

bool mw_str_to_num(const uint8_t *s, size_t len, MwFloat *out, bool *out_overflow) {
  if (out_overflow != NULL) { *out_overflow = false; }
  size_t i = 0u;
  while (i < len && is_ascii_ws(s[i])) {
    i++;
  }
  if (i >= len) {
    return false;
  }

  bool neg = false;
  if (s[i] == '-') {
    neg = true;
    i++;
  } else if (s[i] == '+') {
    i++;
  }
  if (i >= len) {
    return false;
  }

  /* Optional hex literal 0x... */
  if (i + 2u <= len && s[i] == '0' && (s[i + 1u] == 'x' || s[i + 1u] == 'X')) {
    size_t start = i + 2u;
    size_t end = start;
    while (end < len && !is_ascii_ws(s[end])) {
      end++;
    }
    size_t trail = end;
    while (trail < len && is_ascii_ws(s[trail])) {
      trail++;
    }
    if (trail != len) {
      return false;
    }
    uint64_t hv = 0u;
    if (!mw_hex_to_u64(s + start, end - start, &hv, out_overflow)) {
      return false;
    }
    MwFloat fv = (MwFloat)hv;
    *out = neg ? -fv : fv;
    return true;
  }

  uint64_t mant = 0u;
  int sig_digits = 0;
  int exp10 = 0;
  bool any_digit = false;
  const int max_sig = 18;

  while (i < len && s[i] >= '0' && s[i] <= '9') {
    any_digit = true;
    uint32_t d = (uint32_t)(s[i] - '0');
    if (mant != 0u || d != 0u) {
      if (sig_digits < max_sig) {
        mant = mant * 10u + d;
        sig_digits++;
      } else {
        exp10++;
      }
    }
    i++;
  }

  if (i < len && s[i] == '.') {
    i++;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
      any_digit = true;
      uint32_t d = (uint32_t)(s[i] - '0');
      if (mant != 0u || d != 0u) {
        if (sig_digits < max_sig) {
          mant = mant * 10u + d;
          sig_digits++;
          exp10--;
        }
      } else {
        exp10--;
      }
      i++;
    }
  }

  if (!any_digit) {
    return false;
  }

  if (i < len && (s[i] == 'e' || s[i] == 'E')) {
    i++;
    bool eneg = false;
    if (i < len && (s[i] == '-' || s[i] == '+')) {
      eneg = (s[i] == '-');
      i++;
    }
    if (i >= len || s[i] < '0' || s[i] > '9') {
      return false;
    }
    int epart = 0;
    while (i < len && s[i] >= '0' && s[i] <= '9') {
      if (epart < 10000) {
        epart = epart * 10 + (int)(s[i] - '0');
      }
      i++;
    }
    exp10 += eneg ? -epart : epart;
  }

  while (i < len && is_ascii_ws(s[i])) {
    i++;
  }
  if (i != len) {
    return false;
  }

  if (mant == 0u) {
    *out = neg ? -MW_F(0.0) : MW_F(0.0);
    return true;
  }

#if MW_OPT_FLOAT64
  if (exp10 + sig_digits > 310) {
    if (out_overflow != NULL) { *out_overflow = true; }
    return false;
  }
  if (exp10 + sig_digits < -326) {
    *out = neg ? -MW_F(0.0) : MW_F(0.0);
    return true;
  }
#else
  if (exp10 + sig_digits > 40) {
    if (out_overflow != NULL) { *out_overflow = true; }
    return false;
  }
  if (exp10 + sig_digits < -48) {
    *out = neg ? -MW_F(0.0) : MW_F(0.0);
    return true;
  }
#endif

  MwFloat val = scale_pow10((MwFloat)mant, exp10);
  if (isinf(val)) {
    if (out_overflow != NULL) { *out_overflow = true; }
    return false;
  }
  *out = neg ? -val : val;
  return true;
}

/* ===========================================================================
 * 2. SWAR UTF-8 & O(1)-Stack Substring Search (Replaces Upstream 1KB Stack!)
 * =========================================================================== */

int32_t mw_utf8_decode(const uint8_t *bytes, uint32_t len, uint32_t *out_bytes_read) {
  if (len == 0u) {
    if (out_bytes_read != NULL) { *out_bytes_read = 0u; }
    return -1;
  }
  uint8_t b0 = bytes[0];
  if (b0 <= 0x7Fu) {
    if (out_bytes_read != NULL) { *out_bytes_read = 1u; }
    return (int32_t)b0;
  }
  uint32_t need = 0u;
  uint32_t cp = 0u;
  uint32_t min_cp = 0u;
  if ((b0 & 0xE0u) == 0xC0u) {
    need = 2u; cp = b0 & 0x1Fu; min_cp = 0x80u;
  } else if ((b0 & 0xF0u) == 0xE0u) {
    need = 3u; cp = b0 & 0x0Fu; min_cp = 0x800u;
  } else if ((b0 & 0xF8u) == 0xF0u) {
    need = 4u; cp = b0 & 0x07u; min_cp = 0x10000u;
  } else {
    if (out_bytes_read != NULL) { *out_bytes_read = 1u; }
    return -1;
  }
  if (need > len) {
    if (out_bytes_read != NULL) { *out_bytes_read = 1u; }
    return -1;
  }
  for (uint32_t i = 1u; i < need; i++) {
    if ((bytes[i] & 0xC0u) != 0x80u) {
      if (out_bytes_read != NULL) { *out_bytes_read = 1u; }
      return -1;
    }
    cp = (cp << 6u) | (bytes[i] & 0x3Fu);
  }
  if (cp < min_cp || cp > 0x10FFFFu || (cp >= 0xD800u && cp <= 0xDFFFu)) {
    if (out_bytes_read != NULL) { *out_bytes_read = 1u; }
    return -1;
  }
  if (out_bytes_read != NULL) { *out_bytes_read = need; }
  return (int32_t)cp;
}

uint32_t mw_utf8_encode(uint32_t cp, uint8_t out[4]) {
  if (cp <= 0x7Fu) {
    out[0] = (uint8_t)cp;
    return 1u;
  }
  if (cp <= 0x7FFu) {
    out[0] = (uint8_t)(0xC0u | (cp >> 6u));
    out[1] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 2u;
  }
  if (cp <= 0xFFFFu) {
    out[0] = (uint8_t)(0xE0u | (cp >> 12u));
    out[1] = (uint8_t)(0x80u | ((cp >> 6u) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 3u;
  }
  if (cp <= 0x10FFFFu) {
    out[0] = (uint8_t)(0xF0u | (cp >> 18u));
    out[1] = (uint8_t)(0x80u | ((cp >> 12u) & 0x3Fu));
    out[2] = (uint8_t)(0x80u | ((cp >> 6u) & 0x3Fu));
    out[3] = (uint8_t)(0x80u | (cp & 0x3Fu));
    return 4u;
  }
  return 0u;
}

uint32_t mw_utf8_count(const uint8_t *bytes, uint32_t len, bool is_ascii) {
  if (is_ascii) {
    return len; /* O(1) fast path unlocked by MW_STR_FLAG_ASCII! */
  }
  uint32_t count = 0u;
  uint32_t i = 0u;
  while (i < len) {
    /* SWAR 4-byte ASCII run skipper */
    while (i + 4u <= len && (mw_read_u32_le(bytes + i) & 0x80808080u) == 0u) {
      i += 4u;
      count += 4u;
    }
    if (i >= len) {
      break;
    }
    uint32_t step = 1u;
    (void)mw_utf8_decode(bytes + i, len - i, &step);
    i += step;
    count++;
  }
  return count;
}

/* O(1)-stack substring search (memchr + memcmp; 0 KB stack vs upstream 1,020 B!) */
int32_t mw_bytes_find(const uint8_t *hay, uint32_t hay_len, const uint8_t *needle,
                      uint32_t needle_len, uint32_t start) {
  if (start > hay_len) {
    return -1;
  }
  if (needle_len == 0u) {
    return (int32_t)start;
  }
  if (needle_len > hay_len - start) {
    return -1;
  }
  uint8_t first = needle[0];
  uint32_t last_pos = hay_len - needle_len;
  uint32_t pos = start;
  while (pos <= last_pos) {
    const uint8_t *hit = (const uint8_t *)memchr(hay + pos, (int)first, (size_t)(last_pos - pos + 1u));
    if (hit == NULL) {
      return -1;
    }
    uint32_t idx = (uint32_t)(hit - hay);
    if (needle_len == 1u || memcmp(hit + 1u, needle + 1u, needle_len - 1u) == 0) {
      return (int32_t)idx;
    }
    pos = idx + 1u;
  }
  return -1;
}

/* ===========================================================================
 * 3. ByteBuffer Alignment-Safe Endian Helpers (Zero-Copy DMA & Slice Support)
 * =========================================================================== */

static const uint8_t *bb_ptr_const(const MwVM *vm, const MwObjByteBuf *bb) {
  uint32_t mode = mw_hdr_flags(bb->hdr);
  if (mode == MW_BB_MODE_DETACHED) {
    return NULL;
  }
  if (mode == MW_BB_MODE_OWNED) {
    if (!mw_is_obj(bb->backing)) {
      return NULL;
    }
    const MwObjRawBytes *rb = (const MwObjRawBytes *)mw_as_obj(vm, bb->backing);
    return mw_raw_data_const(rb) + bb->offset;
  }
  return bb->ext_ptr;
}

static uint8_t *bb_ptr_mut(const MwVM *vm, MwObjByteBuf *bb) {
  uint32_t mode = mw_hdr_flags(bb->hdr);
  if (mode == MW_BB_MODE_DETACHED || mode == MW_BB_MODE_VIEW_RO) {
    return NULL;
  }
  if (mode == MW_BB_MODE_OWNED) {
    if (!mw_is_ram_obj(bb->backing)) {
      return NULL;
    }
    MwObjRawBytes *rb = (MwObjRawBytes *)mw_as_ram_ptr(vm, bb->backing);
    return mw_raw_data(rb) + bb->offset;
  }
  return bb->ext_ptr;
}

bool mw_bb_read_int(const MwVM *vm, MwValue bb_val, uint32_t offset, uint8_t width,
                    bool is_signed, bool is_be, int32_t *out_i32, uint32_t *out_u32) {
  if (!mw_is_obj(bb_val)) { return false; }
  const MwObjByteBuf *bb = (const MwObjByteBuf *)mw_as_obj(vm, bb_val);
  if (mw_hdr_type(bb->hdr) != MW_OBJ_BYTEBUF || width == 0u || width > 4u ||
      width > bb->length || offset > bb->length - width) {
    return false;
  }
  const uint8_t *p = bb_ptr_const(vm, bb);
  if (p == NULL) {
    return false;
  }
  p += offset;
  uint32_t u = 0u;
  if (width == 1u) {
    u = p[0];
  } else if (width == 2u) {
    u = is_be ? (((uint32_t)p[0] << 8u) | p[1]) : (((uint32_t)p[1] << 8u) | p[0]);
  } else {
    u = is_be ? (((uint32_t)p[0] << 24u) | ((uint32_t)p[1] << 16u) |
                 ((uint32_t)p[2] << 8u) | p[3])
              : (((uint32_t)p[3] << 24u) | ((uint32_t)p[2] << 16u) |
                 ((uint32_t)p[1] << 8u) | p[0]);
  }
  if (out_u32 != NULL) { *out_u32 = u; }
  if (out_i32 != NULL) {
    if (is_signed) {
      if (width == 1u) {
        *out_i32 = (int32_t)(u & 0x7Fu) - (int32_t)(u & 0x80u);
      } else if (width == 2u) {
        *out_i32 = (int32_t)(u & 0x7FFFu) - (int32_t)(u & 0x8000u);
      } else {
        memcpy(out_i32, &u, 4u);
      }
    } else {
      memcpy(out_i32, &u, 4u);
    }
  }
  return true;
}

bool mw_bb_write_int(MwVM *vm, MwValue bb_val, uint32_t offset, uint8_t width,
                     bool is_be, uint32_t raw_val) {
  if (!mw_is_ram_obj(bb_val)) { return false; }
  MwObjByteBuf *bb = (MwObjByteBuf *)mw_as_ram_ptr(vm, bb_val);
  if (mw_hdr_type(bb->hdr) != MW_OBJ_BYTEBUF || width == 0u || width > 4u ||
      width > bb->length || offset > bb->length - width) {
    return false;
  }
  uint8_t *p = bb_ptr_mut(vm, bb);
  if (p == NULL) {
    return false;
  }
  p += offset;
  if (width == 1u) {
    p[0] = (uint8_t)(raw_val & 0xFFu);
  } else if (width == 2u) {
    if (is_be) {
      p[0] = (uint8_t)((raw_val >> 8u) & 0xFFu);
      p[1] = (uint8_t)(raw_val & 0xFFu);
    } else {
      p[0] = (uint8_t)(raw_val & 0xFFu);
      p[1] = (uint8_t)((raw_val >> 8u) & 0xFFu);
    }
  } else {
    if (is_be) {
      p[0] = (uint8_t)((raw_val >> 24u) & 0xFFu);
      p[1] = (uint8_t)((raw_val >> 16u) & 0xFFu);
      p[2] = (uint8_t)((raw_val >> 8u) & 0xFFu);
      p[3] = (uint8_t)(raw_val & 0xFFu);
    } else {
      p[0] = (uint8_t)(raw_val & 0xFFu);
      p[1] = (uint8_t)((raw_val >> 8u) & 0xFFu);
      p[2] = (uint8_t)((raw_val >> 16u) & 0xFFu);
      p[3] = (uint8_t)((raw_val >> 24u) & 0xFFu);
    }
  }
  return true;
}

bool mw_bb_read_f32(const MwVM *vm, MwValue bb_val, uint32_t offset, bool is_be, float *out_f32) {
  uint32_t bits = 0u;
  if (!mw_bb_read_int(vm, bb_val, offset, 4u, false, is_be, NULL, &bits)) {
    return false;
  }
  memcpy(out_f32, &bits, 4u);
  return true;
}

bool mw_bb_write_f32(MwVM *vm, MwValue bb_val, uint32_t offset, bool is_be, float val) {
  uint32_t bits = 0u;
  memcpy(&bits, &val, 4u);
  return mw_bb_write_int(vm, bb_val, offset, 4u, is_be, bits);
}

bool mw_bb_slice(MwVM *vm, MwValue bb_val, uint32_t offset, uint32_t len, MwValue *out_slice) {
  if (!mw_is_obj(bb_val)) { return false; }
  const MwObjByteBuf *src = (const MwObjByteBuf *)mw_as_obj(vm, bb_val);
  uint32_t mode = mw_hdr_flags(src->hdr);
  if (mw_hdr_type(src->hdr) != MW_OBJ_BYTEBUF || mode == MW_BB_MODE_DETACHED ||
      len > src->length || offset > src->length - len) {
    return false;
  }
  MwRootScope rs = mw_roots_enter(vm);
  MwRoot rsrc = mw_root_push(&rs, bb_val);
  uint32_t off = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjByteBuf));
  if (off == 0u) {
    mw_roots_leave(&rs);
    return false;
  }
  src = (const MwObjByteBuf *)mw_as_obj(vm, mw_root_get(&rs, rsrc));
  MwObjByteBuf *dst = (MwObjByteBuf *)(vm->heap_base + off);
  dst->hdr.word = mw_hdr_make(MW_OBJ_BYTEBUF, mw_hdr_flags(src->hdr), 0u);
  dst->backing = src->backing;
  dst->ext_ptr = (src->ext_ptr != NULL) ? (src->ext_ptr + offset) : NULL;
  dst->offset = (mw_hdr_flags(src->hdr) == MW_BB_MODE_OWNED) ? (src->offset + offset) : 0u;
  dst->length = len;
  *out_slice = mw_ram_val(off);
  mw_roots_leave(&rs);
  return true;
}

/* ===========================================================================
 * 4. Freestanding WELL512a PRNG (Matches Upstream Wren Random Module)
 * =========================================================================== */

void mw_well512_seed(MwWell512 *rng, uint32_t seed) {
  /* SplitMix32 expansion (zero <stdlib.h> srand/rand!) */
  uint32_t s = seed;
  for (uint32_t i = 0u; i < 16u; i++) {
    s += 0x9E3779B9u;
    uint32_t z = s;
    z = (z ^ (z >> 16u)) * 0x85EBCA6Bu;
    z = (z ^ (z >> 13u)) * 0xC2B2AE35u;
    rng->state[i] = z ^ (z >> 16u);
  }
  rng->index = 0u;
}

uint32_t mw_well512_next(MwWell512 *rng) {
  uint32_t a = rng->state[rng->index];
  uint32_t c = rng->state[(rng->index + 13u) & 15u];
  uint32_t b = a ^ c ^ (a << 16u) ^ (c << 15u);
  c = rng->state[(rng->index + 9u) & 15u];
  c ^= (c >> 11u);
  a = rng->state[rng->index] = b ^ c;
  uint32_t d = a ^ ((a << 5u) & 0xDA442D24u);
  rng->index = (rng->index + 15u) & 15u;
  a = rng->state[rng->index];
  rng->state[rng->index] = a ^ b ^ d ^ (a << 2u) ^ (b << 18u) ^ (c << 28u);
  return rng->state[rng->index];
}

/* ===========================================================================
 * 5. Core C Primitives & Fastcalls + Minimal-SRAM Core Bootstrap
 * =========================================================================== */

static bool fc_sys_clock(MwVM *vm, MwReg *dst, const MwReg *args) {
  MW_UNUSED(args);
  MwFloat t = (vm->config.clock_fn != NULL)
                  ? (MwFloat)vm->config.clock_fn(vm->config.user_data)
                  : MW_F(0.0);
  dst->f32 = (float)t;
  return true;
}

static const MwFastcallFn k_core_fastcalls[1] = {
  fc_sys_clock
};

static bool register_core_class(MwVM *vm, uint16_t cid, const char *name, uint16_t super_cid) {
  MwRootScope rs = mw_roots_enter(vm);
  MwValue nval = MW_VAL_NULL;
  if (!mw_make_cstring(vm, name, &nval)) {
    mw_roots_leave(&rs);
    return false;
  }
  MwRoot rn = mw_root_push(&rs, nval);
  MwValue sup = MW_VAL_NULL;
  if (super_cid != 0xFFFFu && mw_is_ram_obj(vm->class_table)) {
    sup = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->class_table))[super_cid];
  }
  uint16_t target_cid = cid;
  MwValue cval = MW_VAL_NULL;
  bool ok = mw_new_class(vm, mw_root_get(&rs, rn), sup, 0u, 0u, false, &target_cid, &cval);
  mw_roots_leave(&rs);
  return ok;
}

static bool bind_fn_call(MwVM *vm, const char *sig, uint8_t arity) {
  uint16_t sym = 0u;
  if (!mw_intern_symbol(vm, (const uint8_t *)sig, strlen(sig), &sym)) {
    return false;
  }
  MwValue cls = mw_arr_vals((MwObjArray *)mw_as_ram_ptr(vm, vm->class_table))[MW_CLS_FN];
  MwMethodEntry me;
  me.symbol = sym;
  me.type = MW_METHOD_FN_CALL;
  me.arity = arity;
  me.payload = arity;
  return mw_class_bind_method(vm, cls, me);
}

bool mw_core_init(MwVM *vm) {
  uint32_t prim_count = 0u;
  const MwPrimitiveFn *prims = mw_core_ext_get_prims(&prim_count);
  mw_vm_set_runtime_tables(vm, prims, prim_count, k_core_fastcalls, 1u);

  if (!mw_class_table_ensure(vm, MW_CLS_CORE_END)) {
    return false;
  }
  if (!register_core_class(vm, MW_CLS_OBJECT,   "Object",     0xFFFFu) ||
      !register_core_class(vm, MW_CLS_CLASS,    "Class",      MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_BOOL,     "Bool",       MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_NULL,     "Null",       MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_NUM,      "Num",        MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_SEQUENCE, "Sequence",   MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_STRING,   "String",     MW_CLS_SEQUENCE) ||
      !register_core_class(vm, MW_CLS_LIST,     "List",       MW_CLS_SEQUENCE) ||
      !register_core_class(vm, MW_CLS_MAP,      "Map",        MW_CLS_SEQUENCE) ||
      !register_core_class(vm, MW_CLS_RANGE,    "Range",      MW_CLS_SEQUENCE) ||
      !register_core_class(vm, MW_CLS_FN,       "Fn",         MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_FIBER,    "Fiber",      MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_SYSTEM,   "System",     MW_CLS_OBJECT) ||
      !register_core_class(vm, MW_CLS_BYTEBUF,  "ByteBuffer", MW_CLS_SEQUENCE)) {
    return false;
  }

  if (!mw_new_map(vm, 4u, &vm->modules)) {
    return false;
  }

  if (!mw_core_ext_bind_all(vm, 0u)) {
    return false;
  }
  if (!mw_fiber_bind_all(vm, mw_core_ext_fiber_prim_base())) {
    return false;
  }

  /* Bind Fn.call() .. Fn.call(_,...,_) for arities 0..16 */
  {
    char sig[48];
    for (uint8_t ar = 0u; ar <= 16u; ar++) {
      size_t p = 0u;
      memcpy(sig, "call(", 5u);
      p = 5u;
      for (uint8_t k = 0u; k < ar; k++) {
        if (k > 0u) { sig[p++] = ','; }
        sig[p++] = '_';
      }
      sig[p++] = ')';
      sig[p] = '\0';
      if (!bind_fn_call(vm, sig, ar)) {
        return false;
      }
    }
  }

#ifndef MW_SKIP_CORE_ROM_BOOT
  /* Populate var_names on a mounted ROM core module from class objects stored in variables[] */
  if (vm->heap.limit - vm->heap.top > 12u * 1024u) {
    vm->core_bootstrap = true;
    if (mw_load_bytecode(vm, (const uint8_t *)k_mw_core_rom_mwb,
                         sizeof(k_mw_core_rom_mwb), MW_LOAD_SKIP_CRC) == MW_RESULT_OK) {
      vm->core_module = vm->active_module;
      if (mw_is_ram_obj(vm->core_module)) {
        MwRootScope rs = mw_roots_enter(vm);
        MwRoot rcm = mw_root_push(&rs, vm->core_module);
        const MwObjModule *mo = (const MwObjModule *)mw_as_obj(vm, mw_root_get(&rs, rcm));
        uint32_t vc = mo->var_count;
        uint32_t noff = mw_alloc_raw(vm, (uint32_t)sizeof(MwObjArray) + vc * (uint32_t)sizeof(MwValue));
        if (noff != 0u) {
          MwObjArray *narr = (MwObjArray *)(vm->heap_base + noff);
          narr->hdr.word = mw_hdr_make(MW_OBJ_ARRAY, MW_ARR_KIND_VAL, vc);
          MwValue *nvals = mw_arr_vals(narr);
          MwObjModule *mo2 = (MwObjModule *)mw_as_ram_ptr(vm, mw_root_get(&rs, rcm));
          const MwObjArray *varr = (const MwObjArray *)mw_as_obj(vm, mo2->variables);
          const MwValue *vvals = (const MwValue *)(varr + 1);
          for (uint32_t i = 0u; i < vc; i++) {
            if (mw_is_obj(vvals[i]) && mw_hdr_type(mw_as_obj(vm, vvals[i])->hdr) == MW_OBJ_CLASS) {
              nvals[i] = ((const MwObjClass *)mw_as_obj(vm, vvals[i]))->name;
            } else {
              nvals[i] = MW_VAL_NULL;
            }
          }
          mo2->var_names = mw_ram_val(noff);
        }
        mw_roots_leave(&rs);
      }
      vm->active_module = MW_VAL_NULL;
    }
#if MW_OPT_RANDOM
    if (vm->heap.limit - vm->heap.top > 4u * 1024u) {
      (void)mw_load_bytecode(vm, (const uint8_t *)k_mw_random_rom_mwb,
                             sizeof(k_mw_random_rom_mwb), MW_LOAD_SKIP_CRC);
      vm->active_module = MW_VAL_NULL;
    }
#endif
    vm->core_bootstrap = false;
  }
#endif

  return true;
}
