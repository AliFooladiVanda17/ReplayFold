/*
 * ReplayFold Official Native C99 Protocol Decoder Plugin
 * (io.replayfold.protocol-decoder)
 *
 * Strictly ISO C99, zero heap allocation, zero UB on untrusted/truncated bytes,
 * exports ONLY `rf_plugin_init_v1`.
 */

#define RF_PLUGIN_EXPORTS 1
#include "rf_plugin_v1.h"

#include <stddef.h>
#include <stdint.h>
#include <string.h>

static uint32_t g_granted_caps = 0u;

typedef struct str_buf {
  char* dst;
  size_t cap;
  size_t len;
  int overflow;
} str_buf_t;

static void sb_init(str_buf_t* sb, char* dst, size_t cap) {
  sb->dst = dst;
  sb->cap = cap;
  sb->len = 0u;
  sb->overflow = 0;
  if (dst != NULL && cap > 0u) {
    dst[0] = '\0';
  }
}

static void sb_put_ch(str_buf_t* sb, char ch) {
  if (sb->dst != NULL && sb->len + 1u < sb->cap) {
    sb->dst[sb->len] = ch;
    sb->dst[sb->len + 1u] = '\0';
  } else {
    sb->overflow = 1;
  }
  sb->len += 1u;
}

static void sb_put_str(str_buf_t* sb, const char* s) {
  size_t i = 0u;
  while (s[i] != '\0') {
    sb_put_ch(sb, s[i]);
    i += 1u;
  }
}

static size_t valid_utf8_len(const uint8_t* s, size_t rem) {
  uint8_t b0;
  if (rem == 0u) {
    return 0u;
  }
  b0 = s[0];
  if (b0 >= 0xC2u && b0 <= 0xDFu && rem >= 2u) {
    if ((s[1] & 0xC0u) == 0x80u) {
      return 2u;
    }
  } else if (b0 >= 0xE0u && b0 <= 0xEFu && rem >= 3u) {
    uint8_t b1 = s[1];
    uint8_t b2 = s[2];
    if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u) {
      if (b0 == 0xE0u && b1 < 0xA0u) {
        return 0u;
      }
      if (b0 == 0xEDu && b1 >= 0xA0u) {
        return 0u;
      }
      return 3u;
    }
  } else if (b0 >= 0xF0u && b0 <= 0xF4u && rem >= 4u) {
    uint8_t b1 = s[1];
    uint8_t b2 = s[2];
    uint8_t b3 = s[3];
    if ((b1 & 0xC0u) == 0x80u && (b2 & 0xC0u) == 0x80u && (b3 & 0xC0u) == 0x80u) {
      if (b0 == 0xF0u && b1 < 0x90u) {
        return 0u;
      }
      if (b0 == 0xF4u && b1 >= 0x90u) {
        return 0u;
      }
      return 4u;
    }
  }
  return 0u;
}

static void sb_put_json_bytes(str_buf_t* sb, const uint8_t* s, size_t n) {
  static const char kHex[] = "0123456789abcdef";
  size_t i = 0u;
  sb_put_ch(sb, '"');
  while (i < n) {
    uint8_t b = s[i];
    if (b == '"') {
      sb_put_str(sb, "\\\"");
      i += 1u;
    } else if (b == '\\') {
      sb_put_str(sb, "\\\\");
      i += 1u;
    } else if (b == '\n') {
      sb_put_str(sb, "\\n");
      i += 1u;
    } else if (b == '\r') {
      sb_put_str(sb, "\\r");
      i += 1u;
    } else if (b == '\t') {
      sb_put_str(sb, "\\t");
      i += 1u;
    } else if (b < 0x20u || b == 0x7Fu) {
      sb_put_str(sb, "\\u00");
      sb_put_ch(sb, kHex[(b >> 4u) & 0x0Fu]);
      sb_put_ch(sb, kHex[b & 0x0Fu]);
      i += 1u;
    } else if (b >= 0x80u) {
      size_t ulen = valid_utf8_len(s + i, n - i);
      if (ulen > 0u) {
        size_t k;
        for (k = 0u; k < ulen; ++k) {
          sb_put_ch(sb, (char)s[i + k]);
        }
        i += ulen;
      } else {
        sb_put_str(sb, "\\u00");
        sb_put_ch(sb, kHex[(b >> 4u) & 0x0Fu]);
        sb_put_ch(sb, kHex[b & 0x0Fu]);
        i += 1u;
      }
    } else {
      sb_put_ch(sb, (char)b);
      i += 1u;
    }
  }
  sb_put_ch(sb, '"');
}

static void sb_put_u64(str_buf_t* sb, uint64_t val) {
  char tmp[32];
  size_t n = 0u;
  if (val == 0u) {
    sb_put_ch(sb, '0');
    return;
  }
  while (val > 0u && n < sizeof(tmp)) {
    tmp[n++] = (char)('0' + (val % 10u));
    val /= 10u;
  }
  while (n > 0u) {
    sb_put_ch(sb, tmp[--n]);
  }
}

static void sb_put_i64(str_buf_t* sb, int64_t val) {
  uint64_t mag;
  if (val < 0) {
    sb_put_ch(sb, '-');
    mag = (uint64_t)(-(val + 1)) + 1u;
  } else {
    mag = (uint64_t)val;
  }
  sb_put_u64(sb, mag);
}

static void sb_put_u64_hex(str_buf_t* sb, uint64_t val) {
  static const char kHex[] = "0123456789abcdef";
  int shift;
  sb_put_str(sb, "\"0x");
  for (shift = 60; shift >= 0; shift -= 4) {
    sb_put_ch(sb, kHex[(val >> (unsigned)shift) & 0x0Fu]);
  }
  sb_put_ch(sb, '"');
}

static int sb_finish(const str_buf_t* sb, size_t* out_len) {
  if (out_len != NULL) {
    *out_len = sb->len + 1u;
  }
  if (sb->overflow) {
    return RF_PLUGIN_ERR_BUFFER_TOO_SMALL;
  }
  return RF_PLUGIN_OK;
}

static uint16_t read_le16(const uint8_t* p) {
  return (uint16_t)((uint16_t)p[0] | ((uint16_t)p[1] << 8u));
}

static uint32_t read_le32(const uint8_t* p) {
  return (uint32_t)p[0] | ((uint32_t)p[1] << 8u) | ((uint32_t)p[2] << 16u) |
         ((uint32_t)p[3] << 24u);
}

static uint64_t read_le64(const uint8_t* p) {
  return (uint64_t)read_le32(p) | ((uint64_t)read_le32(p + 4u) << 32u);
}

static uint32_t crc32c_wire32(const uint8_t* bytes) {
  uint32_t crc = 0xFFFFFFFFu;
  size_t i;
  for (i = 0u; i < 32u; ++i) {
    uint32_t bit;
    uint32_t b = (i == 2u || i == 3u) ? 0u : (uint32_t)bytes[i];
    crc ^= b;
    for (bit = 0u; bit < 8u; ++bit) {
      uint32_t mask = (uint32_t)-(int32_t)(crc & 1u);
      crc = (crc >> 1u) ^ (0x82F63B78u & mask);
    }
  }
  return ~crc;
}

static int parse_wire32(const uint8_t* in, size_t n, uint32_t* out_flags, uint64_t* out_trace_lo,
                        uint32_t* out_node, uint64_t* out_event, uint64_t* out_hlc) {
  uint8_t ver;
  uint8_t flags;
  uint16_t exp_crc;
  uint16_t got_crc;
  if (in == NULL || n < 32u) {
    return 0;
  }
  if (in[0] != 0x52u) {
    return 0;
  }
  ver = (uint8_t)(in[1] >> 4u);
  flags = (uint8_t)(in[1] & 0x0Fu);
  if (ver != 1u || (flags & ~0x07u) != 0u) {
    return 0;
  }
  got_crc = read_le16(in + 2u);
  exp_crc = (uint16_t)(crc32c_wire32(in) & 0xFFFFu);
  if (got_crc != exp_crc) {
    return 0;
  }
  *out_flags = (uint32_t)flags;
  *out_trace_lo = read_le64(in + 4u);
  *out_node = read_le32(in + 12u);
  *out_event = read_le64(in + 16u);
  *out_hlc = read_le64(in + 24u);
  return 1;
}

static int32_t decode_wire_or_exchange(const uint8_t* in, size_t n, int mode, char* out_json,
                                       size_t out_cap, size_t* out_len) {
  uint32_t flags = 0u;
  uint64_t trace_lo = 0u;
  uint32_t node = 0u;
  uint64_t event_id = 0u;
  uint64_t hlc = 0u;
  str_buf_t sb;
  sb_init(&sb, out_json, out_cap);

  if (!parse_wire32(in, n, &flags, &trace_lo, &node, &event_id, &hlc)) {
    return RF_PLUGIN_ERR_MALFORMED;
  }
  /* mode: 0 = wire32 only (strict 32B), 1 = exchange only (strict 72B), 2 = auto. */
  if (mode == 1 || (mode == 2 && n == 72u)) {
    uint8_t msg_type;
    uint8_t side;
    uint16_t reserved;
    uint32_t sym;
    uint64_t oid;
    uint64_t fid;
    int64_t qty;
    int64_t px;
    const char* msg_name = "unknown";
    if (n != 72u) {
      return RF_PLUGIN_ERR_MALFORMED;
    }
    msg_type = in[32];
    side = in[33];
    reserved = read_le16(in + 34u);
    if (reserved != 0u) {
      return RF_PLUGIN_ERR_MALFORMED;
    }
    if (msg_type == 1u) {
      msg_name = "order_new";
    } else if (msg_type == 2u) {
      msg_name = "fill";
    } else if (msg_type == 9u) {
      msg_name = "shutdown";
    }
    sym = read_le32(in + 36u);
    oid = read_le64(in + 40u);
    fid = read_le64(in + 48u);
    qty = (int64_t)read_le64(in + 56u);
    px = (int64_t)read_le64(in + 64u);

    sb_put_str(&sb, "{\"format\":\"exchange_packet_v1\",\"trace_id_lo\":");
    sb_put_u64_hex(&sb, trace_lo);
    sb_put_str(&sb, ",\"origin_node_id\":");
    sb_put_u64(&sb, (uint64_t)node);
    sb_put_str(&sb, ",\"origin_event_id\":");
    sb_put_u64(&sb, event_id);
    sb_put_str(&sb, ",\"hlc_packed\":");
    sb_put_u64(&sb, hlc);
    sb_put_str(&sb, ",\"flags\":");
    sb_put_u64(&sb, (uint64_t)flags);
    sb_put_str(&sb, ",\"msg_type\":");
    sb_put_u64(&sb, (uint64_t)msg_type);
    sb_put_str(&sb, ",\"msg_name\":\"");
    sb_put_str(&sb, msg_name);
    sb_put_str(&sb, "\",\"side\":\"");
    sb_put_str(&sb, side == 0u ? "buy" : (side == 1u ? "sell" : "unknown"));
    sb_put_str(&sb, "\",\"symbol_id\":");
    sb_put_u64(&sb, (uint64_t)sym);
    sb_put_str(&sb, ",\"order_id\":");
    sb_put_u64(&sb, oid);
    sb_put_str(&sb, ",\"fill_id\":");
    sb_put_u64(&sb, fid);
    sb_put_str(&sb, ",\"qty\":");
    sb_put_i64(&sb, qty);
    sb_put_str(&sb, ",\"price\":");
    sb_put_i64(&sb, px);
    sb_put_ch(&sb, '}');
    return sb_finish(&sb, out_len);
  }
  if (n != 32u) {
    return RF_PLUGIN_ERR_MALFORMED;
  }
  sb_put_str(&sb, "{\"format\":\"wire32_v1\",\"trace_id_lo\":");
  sb_put_u64_hex(&sb, trace_lo);
  sb_put_str(&sb, ",\"origin_node_id\":");
  sb_put_u64(&sb, (uint64_t)node);
  sb_put_str(&sb, ",\"origin_event_id\":");
  sb_put_u64(&sb, event_id);
  sb_put_str(&sb, ",\"hlc_packed\":");
  sb_put_u64(&sb, hlc);
  sb_put_str(&sb, ",\"flags\":");
  sb_put_u64(&sb, (uint64_t)flags);
  sb_put_ch(&sb, '}');
  return sb_finish(&sb, out_len);
}

static int parse_decimal_u32(const uint8_t* s, size_t n, uint32_t* out) {
  uint32_t v = 0u;
  size_t i;
  if (n == 0u || n > 9u) {
    return 0;
  }
  for (i = 0u; i < n; ++i) {
    if (s[i] < '0' || s[i] > '9') {
      return 0;
    }
    v = v * 10u + (uint32_t)(s[i] - '0');
  }
  *out = v;
  return 1;
}

static int32_t decode_fix(const uint8_t* in, size_t n, char* out_json, size_t out_cap,
                          size_t* out_len) {
  uint8_t delim = 0x01u;
  size_t pos = 0u;
  size_t fields = 0u;
  uint32_t csum_running = 0u;
  int has_csum = 0;
  uint32_t declared_csum = 0u;
  uint32_t computed_csum = 0u;
  int valid_csum = 1;
  int first = 1;
  str_buf_t sb;

  if (in == NULL || n < 10u || n > 16384u) {
    return RF_PLUGIN_ERR_MALFORMED;
  }
  if (memcmp(in, "8=FIX.", 6u) != 0) {
    return RF_PLUGIN_ERR_MALFORMED;
  }
  if (memchr(in, 0x01, n) == NULL) {
    if (memchr(in, '|', n) != NULL) {
      delim = (uint8_t)'|';
    } else {
      return RF_PLUGIN_ERR_MALFORMED;
    }
  }

  sb_init(&sb, out_json, out_cap);
  sb_put_str(&sb, "{\"format\":\"fix\",\"fields\":[");

  while (pos < n) {
    size_t field_start = pos;
    size_t eq_pos = pos;
    size_t field_end = pos;
    uint32_t tag = 0u;
    if (fields >= 128u) {
      return RF_PLUGIN_ERR_MALFORMED;
    }
    while (eq_pos < n && in[eq_pos] != '=' && in[eq_pos] != delim) {
      eq_pos += 1u;
    }
    if (eq_pos == field_start || eq_pos >= n || in[eq_pos] != '=') {
      return RF_PLUGIN_ERR_MALFORMED;
    }
    if (!parse_decimal_u32(in + field_start, eq_pos - field_start, &tag) || tag == 0u) {
      return RF_PLUGIN_ERR_MALFORMED;
    }
    field_end = eq_pos + 1u;
    while (field_end < n && in[field_end] != delim) {
      field_end += 1u;
    }
    if (has_csum) {
      /* Tag 10 (checksum) must appear only once and strictly as the final field. */
      return RF_PLUGIN_ERR_MALFORMED;
    }
    if (tag == 10u) {
      has_csum = 1;
      computed_csum = csum_running & 0xFFu;
      if (!parse_decimal_u32(in + eq_pos + 1u, field_end - (eq_pos + 1u), &declared_csum) ||
          (field_end - (eq_pos + 1u)) != 3u) {
        return RF_PLUGIN_ERR_MALFORMED;
      }
      valid_csum = (declared_csum == computed_csum) ? 1 : 0;
    } else {
      size_t k;
      for (k = field_start; k < field_end; ++k) {
        csum_running += (uint32_t)in[k];
      }
      csum_running += 1u; /* SOH byte value in FIX checksum */
    }
    if (!first) {
      sb_put_ch(&sb, ',');
    }
    first = 0;
    sb_put_str(&sb, "{\"tag\":");
    sb_put_u64(&sb, (uint64_t)tag);
    sb_put_str(&sb, ",\"value\":");
    sb_put_json_bytes(&sb, in + eq_pos + 1u, field_end - (eq_pos + 1u));
    sb_put_ch(&sb, '}');
    fields += 1u;
    pos = (field_end < n) ? (field_end + 1u) : n;
  }

  sb_put_str(&sb, "],\"field_count\":");
  sb_put_u64(&sb, (uint64_t)fields);
  sb_put_str(&sb, ",\"has_checksum\":");
  sb_put_str(&sb, has_csum ? "true" : "false");
  sb_put_str(&sb, ",\"valid_checksum\":");
  sb_put_str(&sb, valid_csum ? "true" : "false");
  sb_put_ch(&sb, '}');
  return sb_finish(&sb, out_len);
}

static int hex_nibble(char c) {
  if (c >= '0' && c <= '9') {
    return (int)(c - '0');
  }
  if (c >= 'a' && c <= 'f') {
    return 10 + (int)(c - 'a');
  }
  if (c >= 'A' && c <= 'F') {
    return 10 + (int)(c - 'A');
  }
  return -1;
}

typedef struct json_cursor {
  const uint8_t* p;
  size_t n;
  size_t pos;
  int depth;
} json_cursor_t;

static void jc_skip_ws(json_cursor_t* jc) {
  while (jc->pos < jc->n) {
    uint8_t c = jc->p[jc->pos];
    if (c == ' ' || c == '\t' || c == '\n' || c == '\r') {
      jc->pos += 1u;
    } else {
      break;
    }
  }
}

static int jc_parse_hex4(json_cursor_t* jc, uint32_t* out) {
  int h0, h1, h2, h3;
  if (jc->pos + 4u > jc->n) {
    return 0;
  }
  h0 = hex_nibble((char)jc->p[jc->pos]);
  h1 = hex_nibble((char)jc->p[jc->pos + 1u]);
  h2 = hex_nibble((char)jc->p[jc->pos + 2u]);
  h3 = hex_nibble((char)jc->p[jc->pos + 3u]);
  if (h0 < 0 || h1 < 0 || h2 < 0 || h3 < 0) {
    return 0;
  }
  jc->pos += 4u;
  *out = (uint32_t)((h0 << 12) | (h1 << 8) | (h2 << 4) | h3);
  return 1;
}

static int jc_parse_string(json_cursor_t* jc, char* out, size_t out_cap, size_t* out_len,
                           int ascii_only) {
  size_t o = 0u;
  if (jc->pos >= jc->n || jc->p[jc->pos] != '"') {
    return 0;
  }
  jc->pos += 1u;
  while (jc->pos < jc->n) {
    uint8_t b = jc->p[jc->pos++];
    if (b == '"') {
      if (out != NULL && out_cap > 0u) {
        out[o] = '\0';
      }
      if (out_len != NULL) {
        *out_len = o;
      }
      return 1;
    }
    if (b < 0x20u) {
      return 0;
    }
    if (b == '\\') {
      uint8_t e;
      char decoded;
      if (jc->pos >= jc->n) {
        return 0;
      }
      e = jc->p[jc->pos++];
      if (e == '"' || e == '\\' || e == '/') {
        decoded = (char)e;
      } else if (e == 'b') {
        decoded = '\b';
      } else if (e == 'f') {
        decoded = '\f';
      } else if (e == 'n') {
        decoded = '\n';
      } else if (e == 'r') {
        decoded = '\r';
      } else if (e == 't') {
        decoded = '\t';
      } else if (e == 'u') {
        uint32_t cp = 0u;
        if (!jc_parse_hex4(jc, &cp) || cp == 0u) {
          return 0;
        }
        if (ascii_only) {
          if (cp > 0x7Fu) {
            return 0;
          }
          decoded = (char)cp;
        } else {
          if (cp >= 0xD800u && cp <= 0xDBFFu) {
            uint32_t lo = 0u;
            if (jc->pos + 2u > jc->n || jc->p[jc->pos] != '\\' || jc->p[jc->pos + 1u] != 'u') {
              return 0;
            }
            jc->pos += 2u;
            if (!jc_parse_hex4(jc, &lo) || lo < 0xDC00u || lo > 0xDFFFu) {
              return 0;
            }
          } else if (cp >= 0xDC00u && cp <= 0xDFFFu) {
            return 0;
          }
          continue;
        }
      } else {
        return 0;
      }
      if (out != NULL) {
        if (o + 1u >= out_cap) {
          return 0;
        }
        out[o++] = decoded;
      }
      continue;
    }
    if (b >= 0x80u) {
      size_t ulen;
      if (ascii_only) {
        return 0;
      }
      ulen = valid_utf8_len(jc->p + jc->pos - 1u, jc->n - (jc->pos - 1u));
      if (ulen == 0u) {
        return 0;
      }
      jc->pos += ulen - 1u;
      continue;
    }
    if (out != NULL) {
      if (o + 1u >= out_cap) {
        return 0;
      }
      out[o++] = (char)b;
    }
  }
  return 0;
}

static int jc_parse_number(json_cursor_t* jc) {
  if (jc->pos < jc->n && jc->p[jc->pos] == '-') {
    jc->pos += 1u;
  }
  if (jc->pos >= jc->n) {
    return 0;
  }
  if (jc->p[jc->pos] == '0') {
    jc->pos += 1u;
  } else if (jc->p[jc->pos] >= '1' && jc->p[jc->pos] <= '9') {
    while (jc->pos < jc->n && jc->p[jc->pos] >= '0' && jc->p[jc->pos] <= '9') {
      jc->pos += 1u;
    }
  } else {
    return 0;
  }
  if (jc->pos < jc->n && jc->p[jc->pos] == '.') {
    jc->pos += 1u;
    if (jc->pos >= jc->n || jc->p[jc->pos] < '0' || jc->p[jc->pos] > '9') {
      return 0;
    }
    while (jc->pos < jc->n && jc->p[jc->pos] >= '0' && jc->p[jc->pos] <= '9') {
      jc->pos += 1u;
    }
  }
  if (jc->pos < jc->n && (jc->p[jc->pos] == 'e' || jc->p[jc->pos] == 'E')) {
    jc->pos += 1u;
    if (jc->pos < jc->n && (jc->p[jc->pos] == '+' || jc->p[jc->pos] == '-')) {
      jc->pos += 1u;
    }
    if (jc->pos >= jc->n || jc->p[jc->pos] < '0' || jc->p[jc->pos] > '9') {
      return 0;
    }
    while (jc->pos < jc->n && jc->p[jc->pos] >= '0' && jc->p[jc->pos] <= '9') {
      jc->pos += 1u;
    }
  }
  return 1;
}

static int jc_parse_value(json_cursor_t* jc);

static int jc_parse_array(json_cursor_t* jc) {
  if (jc->depth >= 16) {
    return 0;
  }
  jc->depth += 1;
  jc->pos += 1u; /* '[' */
  jc_skip_ws(jc);
  if (jc->pos < jc->n && jc->p[jc->pos] == ']') {
    jc->pos += 1u;
    jc->depth -= 1;
    return 1;
  }
  for (;;) {
    jc_skip_ws(jc);
    if (!jc_parse_value(jc)) {
      return 0;
    }
    jc_skip_ws(jc);
    if (jc->pos >= jc->n) {
      return 0;
    }
    if (jc->p[jc->pos] == ']') {
      jc->pos += 1u;
      jc->depth -= 1;
      return 1;
    }
    if (jc->p[jc->pos] != ',') {
      return 0;
    }
    jc->pos += 1u;
  }
}

static int jc_parse_object(json_cursor_t* jc) {
  if (jc->depth >= 16) {
    return 0;
  }
  jc->depth += 1;
  jc->pos += 1u; /* '{' */
  jc_skip_ws(jc);
  if (jc->pos < jc->n && jc->p[jc->pos] == '}') {
    jc->pos += 1u;
    jc->depth -= 1;
    return 1;
  }
  for (;;) {
    jc_skip_ws(jc);
    if (!jc_parse_string(jc, NULL, 0u, NULL, 0)) {
      return 0;
    }
    jc_skip_ws(jc);
    if (jc->pos >= jc->n || jc->p[jc->pos] != ':') {
      return 0;
    }
    jc->pos += 1u;
    jc_skip_ws(jc);
    if (!jc_parse_value(jc)) {
      return 0;
    }
    jc_skip_ws(jc);
    if (jc->pos >= jc->n) {
      return 0;
    }
    if (jc->p[jc->pos] == '}') {
      jc->pos += 1u;
      jc->depth -= 1;
      return 1;
    }
    if (jc->p[jc->pos] != ',') {
      return 0;
    }
    jc->pos += 1u;
  }
}

static int jc_parse_value(json_cursor_t* jc) {
  uint8_t c;
  if (jc->pos >= jc->n) {
    return 0;
  }
  c = jc->p[jc->pos];
  if (c == '"') {
    return jc_parse_string(jc, NULL, 0u, NULL, 0);
  }
  if (c == '{') {
    return jc_parse_object(jc);
  }
  if (c == '[') {
    return jc_parse_array(jc);
  }
  if (c == 't' && jc->pos + 4u <= jc->n && memcmp(jc->p + jc->pos, "true", 4u) == 0) {
    jc->pos += 4u;
    return 1;
  }
  if (c == 'f' && jc->pos + 5u <= jc->n && memcmp(jc->p + jc->pos, "false", 5u) == 0) {
    jc->pos += 5u;
    return 1;
  }
  if (c == 'n' && jc->pos + 4u <= jc->n && memcmp(jc->p + jc->pos, "null", 4u) == 0) {
    jc->pos += 4u;
    return 1;
  }
  if (c == '-' || (c >= '0' && c <= '9')) {
    return jc_parse_number(jc);
  }
  return 0;
}

static int validate_compact_json_object(const uint8_t* in, size_t n) {
  json_cursor_t jc;
  if (in == NULL || n < 2u || n > 16384u) {
    return 0;
  }
  jc.p = in;
  jc.n = n;
  jc.pos = 0u;
  jc.depth = 0;
  jc_skip_ws(&jc);
  if (jc.pos >= jc.n || jc.p[jc.pos] != '{') {
    return 0;
  }
  if (!jc_parse_object(&jc)) {
    return 0;
  }
  jc_skip_ws(&jc);
  return (jc.pos == jc.n) ? 1 : 0;
}

static int32_t decode_json_msg(const uint8_t* in, size_t n, char* out_json, size_t out_cap,
                               size_t* out_len) {
  str_buf_t sb;
  if (!validate_compact_json_object(in, n)) {
    return RF_PLUGIN_ERR_MALFORMED;
  }
  sb_init(&sb, out_json, out_cap);
  sb_put_str(&sb, "{\"format\":\"json_order\",\"raw_bytes\":");
  sb_put_u64(&sb, (uint64_t)n);
  sb_put_str(&sb, ",\"payload\":");
  sb_put_json_bytes(&sb, in, n);
  sb_put_ch(&sb, '}');
  return sb_finish(&sb, out_len);
}

static int32_t RF_PLUGIN_CALL pd_decode_payload(const uint8_t* input, size_t input_len,
                                                const char* content_type, char* out_json,
                                                size_t out_cap, size_t* out_len) {
  if ((g_granted_caps & RF_PLUGIN_CAP_DECODE_PAYLOAD) == 0u) {
    return RF_PLUGIN_ERR_PERMISSION_DENIED;
  }
  if (input == NULL || input_len == 0u || input_len > 65536u || content_type == NULL) {
    return RF_PLUGIN_ERR_INVALID_ARG;
  }
  if (strcmp(content_type, "application/x-replayfold-exchange") == 0) {
    return decode_wire_or_exchange(input, input_len, 1, out_json, out_cap, out_len);
  }
  if (strcmp(content_type, "application/x-replayfold-wire32") == 0) {
    return decode_wire_or_exchange(input, input_len, 0, out_json, out_cap, out_len);
  }
  if (strcmp(content_type, "application/fix") == 0) {
    return decode_fix(input, input_len, out_json, out_cap, out_len);
  }
  if (strcmp(content_type, "application/json") == 0) {
    return decode_json_msg(input, input_len, out_json, out_cap, out_len);
  }
  /* Auto-detect by magic prefix when content_type is empty or octet-stream. */
  if (strcmp(content_type, "application/octet-stream") == 0 || content_type[0] == '\0') {
    if (input[0] == 0x52u && (input_len == 32u || input_len == 72u)) {
      return decode_wire_or_exchange(input, input_len, 2, out_json, out_cap, out_len);
    }
    if (input_len >= 6u && memcmp(input, "8=FIX.", 6u) == 0) {
      return decode_fix(input, input_len, out_json, out_cap, out_len);
    }
    if (input[0] == '{') {
      return decode_json_msg(input, input_len, out_json, out_cap, out_len);
    }
  }
  return RF_PLUGIN_ERR_MALFORMED;
}

static int parse_decode_args_top_level(const char* json, size_t json_len, char* ctype,
                                       size_t ctype_cap, int* has_ctype, char* hex_buf,
                                       size_t hex_cap, size_t* hex_len, int* has_hex,
                                       char* text_buf, size_t text_cap, size_t* text_len,
                                       int* has_text) {
  json_cursor_t jc;
  *has_ctype = 0;
  *has_hex = 0;
  *has_text = 0;
  ctype[0] = '\0';
  *hex_len = 0u;
  *text_len = 0u;
  jc.p = (const uint8_t*)json;
  jc.n = json_len;
  jc.pos = 0u;
  jc.depth = 0;
  jc_skip_ws(&jc);
  if (jc.pos >= jc.n || jc.p[jc.pos] != '{') {
    return 0;
  }
  jc.pos += 1u;
  jc_skip_ws(&jc);
  if (jc.pos < jc.n && jc.p[jc.pos] == '}') {
    jc.pos += 1u;
    jc_skip_ws(&jc);
    return (jc.pos == jc.n) ? 1 : 0;
  }
  for (;;) {
    char key[64];
    size_t klen = 0u;
    jc_skip_ws(&jc);
    if (!jc_parse_string(&jc, key, sizeof(key), &klen, 1)) {
      return 0;
    }
    jc_skip_ws(&jc);
    if (jc.pos >= jc.n || jc.p[jc.pos] != ':') {
      return 0;
    }
    jc.pos += 1u;
    jc_skip_ws(&jc);
    if (strcmp(key, "content_type") == 0) {
      size_t clen = 0u;
      if (*has_ctype || !jc_parse_string(&jc, ctype, ctype_cap, &clen, 1)) {
        return 0;
      }
      *has_ctype = 1;
    } else if (strcmp(key, "hex") == 0) {
      if (*has_hex || !jc_parse_string(&jc, hex_buf, hex_cap, hex_len, 1)) {
        return 0;
      }
      *has_hex = 1;
    } else if (strcmp(key, "text") == 0) {
      if (*has_text || !jc_parse_string(&jc, text_buf, text_cap, text_len, 1)) {
        return 0;
      }
      *has_text = 1;
    } else {
      return 0;
    }
    jc_skip_ws(&jc);
    if (jc.pos >= jc.n) {
      return 0;
    }
    if (jc.p[jc.pos] == '}') {
      jc.pos += 1u;
      break;
    }
    if (jc.p[jc.pos] != ',') {
      return 0;
    }
    jc.pos += 1u;
  }
  jc_skip_ws(&jc);
  return (jc.pos == jc.n) ? 1 : 0;
}

static int32_t RF_PLUGIN_CALL pd_run_command(const char* command_id, const char* args_json,
                                             size_t args_len, char* out_json, size_t out_cap,
                                             size_t* out_len) {
  if ((g_granted_caps & RF_PLUGIN_CAP_DECODE_PAYLOAD) == 0u) {
    return RF_PLUGIN_ERR_PERMISSION_DENIED;
  }
  if (command_id == NULL || out_len == NULL) {
    return RF_PLUGIN_ERR_INVALID_ARG;
  }
  if (strcmp(command_id, "describe") == 0) {
    str_buf_t sb;
    sb_init(&sb, out_json, out_cap);
    sb_put_str(
        &sb,
        "{\"plugin\":\"io.replayfold.protocol-decoder\",\"runtime\":\"native_c_abi\","
        "\"formats\":[\"application/x-replayfold-exchange\",\"application/x-replayfold-wire32\","
        "\"application/fix\",\"application/json\"]}");
    return sb_finish(&sb, out_len);
  }
  if (strcmp(command_id, "decode") == 0) {
    char ctype[128];
    int has_ctype = 0;
    char hex_buf[4096];
    size_t hex_len = 0u;
    int has_hex = 0;
    char text_buf[16385];
    size_t text_len = 0u;
    int has_text = 0;
    if (args_json == NULL || args_len > 16384u) {
      return RF_PLUGIN_ERR_INVALID_ARG;
    }
    if (!parse_decode_args_top_level(args_json, args_len, ctype, sizeof(ctype), &has_ctype, hex_buf,
                                     sizeof(hex_buf), &hex_len, &has_hex, text_buf,
                                     sizeof(text_buf), &text_len, &has_text)) {
      return RF_PLUGIN_ERR_INVALID_ARG;
    }
    if (has_hex && has_text) {
      return RF_PLUGIN_ERR_INVALID_ARG;
    }
    if (has_hex) {
      uint8_t raw[2048];
      size_t i;
      if (hex_len == 0u || (hex_len % 2u) != 0u || (hex_len / 2u) > sizeof(raw)) {
        return RF_PLUGIN_ERR_MALFORMED;
      }
      for (i = 0u; i < hex_len; i += 2u) {
        int hi = hex_nibble(hex_buf[i]);
        int lo = hex_nibble(hex_buf[i + 1u]);
        if (hi < 0 || lo < 0) {
          return RF_PLUGIN_ERR_MALFORMED;
        }
        raw[i / 2u] = (uint8_t)((hi << 4) | lo);
      }
      return pd_decode_payload(raw, hex_len / 2u, ctype, out_json, out_cap, out_len);
    }
    if (has_text) {
      return pd_decode_payload((const uint8_t*)text_buf, text_len, ctype, out_json, out_cap,
                               out_len);
    }
    return RF_PLUGIN_ERR_INVALID_ARG;
  }
  return RF_PLUGIN_ERR_NOT_FOUND;
}

static void RF_PLUGIN_CALL pd_shutdown(void) {
  g_granted_caps = 0u;
}

RF_PLUGIN_EXPORT int32_t RF_PLUGIN_CALL rf_plugin_init_v1(const rf_plugin_host_v1_t* host,
                                                          rf_plugin_descriptor_v1_t* out_desc) {
  if (host == NULL || out_desc == NULL) {
    return RF_PLUGIN_ERR_INVALID_ARG;
  }
  if (host->struct_size < sizeof(rf_plugin_host_v1_t) ||
      (host->abi_version >> 16u) != RF_PLUGIN_API_VERSION_MAJOR) {
    return RF_PLUGIN_ERR_ABI_MISMATCH;
  }
  if ((host->granted_capabilities & RF_PLUGIN_CAP_DECODE_PAYLOAD) == 0u) {
    return RF_PLUGIN_ERR_PERMISSION_DENIED;
  }
  g_granted_caps =
      host->granted_capabilities & (RF_PLUGIN_CAP_DECODE_PAYLOAD | RF_PLUGIN_CAP_UI_CONTRIBUTE);
  RF_PLUGIN_INIT_STRUCT(out_desc, rf_plugin_descriptor_v1_t);
  out_desc->capabilities = g_granted_caps;
  out_desc->id = "io.replayfold.protocol-decoder";
  out_desc->name = "Protocol Decoder";
  out_desc->version = "1.0.0";
  out_desc->decode_payload = &pd_decode_payload;
  out_desc->run_command = &pd_run_command;
  out_desc->shutdown = &pd_shutdown;
  return RF_PLUGIN_OK;
}
