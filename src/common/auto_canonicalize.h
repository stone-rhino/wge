/**
 * Copyright (c) 2024-2026 Stone Rhino and contributors.
 *
 * MIT License (http://opensource.org/licenses/MIT)
 *
 * Permission is hereby granted, free of charge, to any person obtaining a copy of this software and
 * associated documentation files (the "Software"), to deal in the Software without restriction,
 * including without limitation the rights to use, copy, modify, merge, publish, distribute,
 * sublicense, and/or sell copies of the Software, and to permit persons to whom the Software is
 * furnished to do so, subject to the following conditions:
 *
 * The above copyright notice and this permission notice shall be included in all copies or
 * substantial portions of the Software.
 *
 * THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR IMPLIED, INCLUDING BUT
 * NOT LIMITED TO THE WARRANTIES OF MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND
 * NONINFRINGEMENT. IN NO EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM,
 * DAMAGES OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE, ARISING FROM,
 * OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER DEALINGS IN THE SOFTWARE.
 */
#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

namespace Wge {
namespace Common {

enum CanonicalizeFlag : uint32_t {
  kCanonicalizeFlagNone = 0,
  kCanonicalizeFlagUrlDecoded = 1u << 0,
  kCanonicalizeFlagUnicodeUrlDecoded = 1u << 1,
  kCanonicalizeFlagHtmlEntityDecoded = 1u << 2,
  kCanonicalizeFlagBackslashDecoded = 1u << 3,
  kCanonicalizeFlagNullStripped = 1u << 4,
  kCanonicalizeFlagMultiLayer = 1u << 5,
  kCanonicalizeFlagDepthLimitHit = 1u << 6,
  kCanonicalizeFlagTruncated = 1u << 7,
};

struct CanonicalizeConfig {
  uint32_t max_depth{3};
  size_t max_output_bytes{65536};
  bool decode_plus_as_space{true};
  bool strip_null_bytes{true};
  bool decode_url{true};
  bool decode_html_entities{true};
  bool decode_backslash_escapes{true};
};

struct CanonicalizeResult {
  std::string_view original_view_;
  std::string owned_;
  bool uses_owned_{false};
  uint32_t layers_decoded_{0};
  bool truncated_{false};
  uint32_t flags_{kCanonicalizeFlagNone};

  // Safe across moves/copies (never holds a string_view into sibling std::string).
  std::string_view view() const noexcept {
    return uses_owned_ ? std::string_view(owned_) : original_view_;
  }
  bool modified() const noexcept { return uses_owned_; }
  bool hasFlag(CanonicalizeFlag f) const noexcept { return (flags_ & static_cast<uint32_t>(f)) != 0; }
};

/**
 * Bounded iterative fixed-point canonicalizer with a zero-allocation fast path.
 * Unwraps nested URL (%XX, %uXXXX), HTML numeric/named entities, JS/CSS backslash/hex/unicode/
 * octal escapes, full-width ASCII homoglyphs (U+FF01..U+FF5E), and embedded NUL bytes.
 */
class AutoCanonicalize {
public:
  static CanonicalizeResult canonicalize(std::string_view input,
                                         const CanonicalizeConfig& config = {}) {
    CanonicalizeResult res;
    if (input.empty()) {
      res.original_view_ = input;
      return res;
    }

    const size_t cap = config.max_output_bytes == 0 ? 65536 : config.max_output_bytes;

    // Zero-allocation fast path: scan for any trigger byte before allocating.
    if (!hasTriggerByte(input, config)) {
      if (input.size() > cap) {
        res.original_view_ = input.substr(0, cap);
        res.truncated_ = true;
        res.flags_ |= kCanonicalizeFlagTruncated;
      } else {
        res.original_view_ = input;
      }
      return res;
    }

    if (config.max_depth == 0) {
      if (input.size() > cap) {
        res.original_view_ = input.substr(0, cap);
        res.truncated_ = true;
        res.flags_ |= kCanonicalizeFlagTruncated;
      } else {
        res.original_view_ = input;
      }
      return res;
    }

    std::string_view current_view = input;
    std::string buf_a;
    std::string buf_b;
    uint32_t flags = kCanonicalizeFlagNone;
    bool truncated = false;
    uint32_t layers = 0;

    for (uint32_t depth = 0; depth < config.max_depth; ++depth) {
      std::string& next = (depth % 2 == 0) ? buf_a : buf_b;
      next.clear();
      next.reserve(std::min(current_view.size(), cap));

      uint32_t pass_flags = kCanonicalizeFlagNone;
      bool pass_truncated = false;
      const bool changed = decodePass(current_view, next, config, cap, pass_flags, pass_truncated);
      flags |= pass_flags;
      if (pass_truncated) {
        truncated = true;
        flags |= kCanonicalizeFlagTruncated;
      }

      if (!changed) {
        break;
      }

      ++layers;
      current_view = next;
      if (!hasTriggerByte(current_view, config)) {
        break;
      }
    }

    if (layers == 0) {
      // Trigger bytes were present (e.g. literal '%' or '&'), but nothing actually decoded.
      if (input.size() > cap) {
        res.original_view_ = input.substr(0, cap);
        res.truncated_ = true;
        res.flags_ |= kCanonicalizeFlagTruncated;
      } else {
        res.original_view_ = input;
      }
      return res;
    }

    if (layers >= 2) {
      flags |= kCanonicalizeFlagMultiLayer;
    }

    // Check if another pass would still decode (depth limit reached before fixed point).
    if (layers == config.max_depth && hasTriggerByte(current_view, config)) {
      std::string probe;
      probe.reserve(std::min(current_view.size(), cap));
      uint32_t probe_flags = 0;
      bool probe_trunc = false;
      if (decodePass(current_view, probe, config, cap, probe_flags, probe_trunc)) {
        flags |= kCanonicalizeFlagDepthLimitHit;
      }
    }

    res.uses_owned_ = true;
    res.owned_ = (layers % 2 == 1) ? std::move(buf_a) : std::move(buf_b);
    res.layers_decoded_ = layers;
    res.truncated_ = truncated;
    res.flags_ = flags;
    return res;
  }

private:
  static inline int hexVal(char c) noexcept {
    const unsigned char u = static_cast<unsigned char>(c);
    if (u >= '0' && u <= '9') {
      return u - '0';
    }
    if (u >= 'a' && u <= 'f') {
      return 10 + (u - 'a');
    }
    if (u >= 'A' && u <= 'F') {
      return 10 + (u - 'A');
    }
    return -1;
  }

  static inline bool isAsciiDigit(char c) noexcept {
    const unsigned char u = static_cast<unsigned char>(c);
    return u >= '0' && u <= '9';
  }

  static inline bool isAsciiAlpha(char c) noexcept {
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'a' && u <= 'z') || (u >= 'A' && u <= 'Z');
  }

  static inline char toLowerAscii(char c) noexcept {
    const unsigned char u = static_cast<unsigned char>(c);
    return (u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A')) : c;
  }

  static bool hasTriggerByte(std::string_view input, const CanonicalizeConfig& config) noexcept {
    for (char c : input) {
      if ((config.decode_url && c == '%') || (config.decode_html_entities && c == '&') ||
          (config.decode_backslash_escapes && c == '\\') ||
          (config.decode_plus_as_space && c == '+') || (config.strip_null_bytes && c == '\0')) {
        return true;
      }
    }
    return false;
  }

  static inline bool appendByte(std::string& out, char b, size_t cap, bool strip_null,
                                uint32_t& flags, bool& truncated) {
    if (b == '\0' && strip_null) {
      flags |= kCanonicalizeFlagNullStripped;
      return true;
    }
    if (out.size() >= cap) {
      truncated = true;
      return false;
    }
    out.push_back(b);
    return true;
  }

  static inline bool appendCodePoint(std::string& out, uint32_t cp, size_t cap, bool strip_null,
                                     uint32_t& flags, bool& truncated) {
    // Fold full-width ASCII homoglyphs (U+FF01..U+FF5E -> '!'..'~', U+3000 -> ' ').
    if (cp >= 0xFF01 && cp <= 0xFF5E) {
      cp -= 0xFEE0;
    } else if (cp == 0x3000) {
      cp = ' ';
    }

    if (cp == 0) {
      if (strip_null) {
        flags |= kCanonicalizeFlagNullStripped;
        return true;
      }
      return appendByte(out, '\0', cap, false, flags, truncated);
    }
    if (cp <= 0x7F) {
      return appendByte(out, static_cast<char>(cp), cap, strip_null, flags, truncated);
    }
    if (cp <= 0x7FF) {
      if (out.size() + 2 > cap) {
        truncated = true;
        return false;
      }
      out.push_back(static_cast<char>(0xC0 | (cp >> 6)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      return true;
    }
    if (cp <= 0xFFFF) {
      if (cp >= 0xD800 && cp <= 0xDFFF) {
        // Replace lone UTF-16 surrogates with U+FFFD replacement char.
        cp = 0xFFFD;
      }
      if (out.size() + 3 > cap) {
        truncated = true;
        return false;
      }
      out.push_back(static_cast<char>(0xE0 | (cp >> 12)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      return true;
    }
    if (cp <= 0x10FFFF) {
      if (out.size() + 4 > cap) {
        truncated = true;
        return false;
      }
      out.push_back(static_cast<char>(0xF0 | (cp >> 18)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 12) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | ((cp >> 6) & 0x3F)));
      out.push_back(static_cast<char>(0x80 | (cp & 0x3F)));
      return true;
    }
    return appendByte(out, '?', cap, strip_null, flags, truncated);
  }

  static bool lookupNamedHtmlEntity(std::string_view name, bool has_semicolon, char& out_char) {
    // Normalize lowercase into a tiny stack buffer (max entity name we care about is 12 chars).
    if (name.empty() || name.size() > 12) {
      return false;
    }
    char lower_buf[16];
    for (size_t i = 0; i < name.size(); ++i) {
      lower_buf[i] = toLowerAscii(name[i]);
    }
    const std::string_view lower(lower_buf, name.size());

    // Core HTML entities accepted by browsers even without trailing semicolon.
    if (lower == "lt") {
      out_char = '<';
      return true;
    }
    if (lower == "gt") {
      out_char = '>';
      return true;
    }
    if (lower == "quot") {
      out_char = '"';
      return true;
    }
    if (lower == "apos") {
      out_char = '\'';
      return true;
    }
    if (lower == "amp") {
      out_char = '&';
      return true;
    }
    if (!has_semicolon) {
      return false;
    }

    // HTML5 named entities commonly used for XSS/SQLi/CMDi obfuscation.
    if (lower == "nbsp") {
      out_char = ' ';
      return true;
    }
    if (lower == "tab") {
      out_char = '\t';
      return true;
    }
    if (lower == "newline") {
      out_char = '\n';
      return true;
    }
    if (lower == "colon") {
      out_char = ':';
      return true;
    }
    if (lower == "semi") {
      out_char = ';';
      return true;
    }
    if (lower == "sol") {
      out_char = '/';
      return true;
    }
    if (lower == "bsol") {
      out_char = '\\';
      return true;
    }
    if (lower == "lpar") {
      out_char = '(';
      return true;
    }
    if (lower == "rpar") {
      out_char = ')';
      return true;
    }
    if (lower == "lsqb") {
      out_char = '[';
      return true;
    }
    if (lower == "rsqb") {
      out_char = ']';
      return true;
    }
    if (lower == "lcub") {
      out_char = '{';
      return true;
    }
    if (lower == "rcub") {
      out_char = '}';
      return true;
    }
    if (lower == "equals") {
      out_char = '=';
      return true;
    }
    if (lower == "plus") {
      out_char = '+';
      return true;
    }
    if (lower == "comma") {
      out_char = ',';
      return true;
    }
    if (lower == "period") {
      out_char = '.';
      return true;
    }
    if (lower == "excl") {
      out_char = '!';
      return true;
    }
    if (lower == "quest") {
      out_char = '?';
      return true;
    }
    if (lower == "num") {
      out_char = '#';
      return true;
    }
    if (lower == "percnt") {
      out_char = '%';
      return true;
    }
    if (lower == "dollar") {
      out_char = '$';
      return true;
    }
    if (lower == "ast") {
      out_char = '*';
      return true;
    }
    if (lower == "grave") {
      out_char = '`';
      return true;
    }
    if (lower == "verbar") {
      out_char = '|';
      return true;
    }
    if (lower == "lowbar") {
      out_char = '_';
      return true;
    }
    return false;
  }

  static bool decodePass(std::string_view in, std::string& out, const CanonicalizeConfig& config,
                         size_t cap, uint32_t& flags, bool& truncated) {
    bool changed = false;
    const size_t n = in.size();
    size_t i = 0;

    while (i < n) {
      if (out.size() >= cap) {
        truncated = true;
        break;
      }

      const char c = in[i];

      // 1. Raw NUL byte stripping.
      if (c == '\0' && config.strip_null_bytes) {
        flags |= kCanonicalizeFlagNullStripped;
        changed = true;
        ++i;
        continue;
      }

      // 2. '+' -> ' ' (application/x-www-form-urlencoded).
      if (c == '+' && config.decode_plus_as_space) {
        if (!appendByte(out, ' ', cap, config.strip_null_bytes, flags, truncated)) {
          break;
        }
        flags |= kCanonicalizeFlagUrlDecoded;
        changed = true;
        ++i;
        continue;
      }

      // 3. URL & IIS %uXXXX decoding.
      if (c == '%' && config.decode_url) {
        if (i + 5 < n && (in[i + 1] == 'u' || in[i + 1] == 'U')) {
          const int h0 = hexVal(in[i + 2]);
          const int h1 = hexVal(in[i + 3]);
          const int h2 = hexVal(in[i + 4]);
          const int h3 = hexVal(in[i + 5]);
          if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
            const uint32_t cp = (static_cast<uint32_t>(h0) << 12) |
                                (static_cast<uint32_t>(h1) << 8) |
                                (static_cast<uint32_t>(h2) << 4) | static_cast<uint32_t>(h3);
            if (!appendCodePoint(out, cp, cap, config.strip_null_bytes, flags, truncated)) {
              break;
            }
            flags |= kCanonicalizeFlagUnicodeUrlDecoded;
            changed = true;
            i += 6;
            continue;
          }
        }
        if (i + 2 < n) {
          const int h0 = hexVal(in[i + 1]);
          const int h1 = hexVal(in[i + 2]);
          if (h0 >= 0 && h1 >= 0) {
            const char byte_val = static_cast<char>((h0 << 4) | h1);
            if (!appendByte(out, byte_val, cap, config.strip_null_bytes, flags, truncated)) {
              break;
            }
            flags |= kCanonicalizeFlagUrlDecoded;
            changed = true;
            i += 3;
            continue;
          }
        }
      }

      // 4. HTML numeric & named entity decoding.
      if (c == '&' && config.decode_html_entities && i + 2 < n) {
        if (in[i + 1] == '#') {
          size_t j = i + 2;
          bool is_hex = false;
          if (j < n && (in[j] == 'x' || in[j] == 'X')) {
            is_hex = true;
            ++j;
          }
          // Skip leading zeros so "&#0000060;" decodes just like browsers do.
          const size_t digits_start = j;
          while (j < n && in[j] == '0') {
            ++j;
          }
          uint32_t cp = 0;
          size_t sig_digits = 0;
          bool overflow = false;
          while (j < n) {
            int d = is_hex ? hexVal(in[j]) : (isAsciiDigit(in[j]) ? (in[j] - '0') : -1);
            if (d < 0) {
              break;
            }
            ++sig_digits;
            if (sig_digits <= 8) {
              cp = cp * (is_hex ? 16u : 10u) + static_cast<uint32_t>(d);
              if (cp > 0x10FFFF) {
                overflow = true;
              }
            } else {
              overflow = true;
            }
            ++j;
          }
          if (j > digits_start && !overflow) {
            if (j < n && in[j] == ';') {
              ++j;
            }
            if (!appendCodePoint(out, cp, cap, config.strip_null_bytes, flags, truncated)) {
              break;
            }
            flags |= kCanonicalizeFlagHtmlEntityDecoded;
            changed = true;
            i = j;
            continue;
          }
        } else if (isAsciiAlpha(in[i + 1])) {
          size_t j = i + 1;
          while (j < n && isAsciiAlpha(in[j]) && (j - (i + 1)) < 13) {
            ++j;
          }
          const bool has_semi = (j < n && in[j] == ';');
          char decoded_char = 0;
          if (lookupNamedHtmlEntity(in.substr(i + 1, j - (i + 1)), has_semi, decoded_char)) {
            if (!appendByte(out, decoded_char, cap, config.strip_null_bytes, flags, truncated)) {
              break;
            }
            flags |= kCanonicalizeFlagHtmlEntityDecoded;
            changed = true;
            i = has_semi ? (j + 1) : j;
            continue;
          }
        }
      }

      // 5. Backslash / JS / hex / unicode / CSS-zero-padded / octal escapes.
      if (c == '\\' && config.decode_backslash_escapes && i + 1 < n) {
        const char next_c = in[i + 1];
        if ((next_c == 'x' || next_c == 'X') && i + 3 < n) {
          const int h0 = hexVal(in[i + 2]);
          const int h1 = hexVal(in[i + 3]);
          if (h0 >= 0 && h1 >= 0) {
            const char byte_val = static_cast<char>((h0 << 4) | h1);
            if (!appendByte(out, byte_val, cap, config.strip_null_bytes, flags, truncated)) {
              break;
            }
            flags |= kCanonicalizeFlagBackslashDecoded;
            changed = true;
            i += 4;
            continue;
          }
        } else if (next_c == 'u' || next_c == 'U') {
          if (i + 2 < n && in[i + 2] == '{') {
            // ES6 \u{H..H}
            size_t j = i + 3;
            uint32_t cp = 0;
            size_t digits = 0;
            bool valid = true;
            while (j < n && in[j] != '}' && digits < 8) {
              int d = hexVal(in[j]);
              if (d < 0) {
                valid = false;
                break;
              }
              cp = (cp << 4) | static_cast<uint32_t>(d);
              ++digits;
              ++j;
            }
            if (valid && digits >= 1 && j < n && in[j] == '}' && cp <= 0x10FFFF) {
              if (!appendCodePoint(out, cp, cap, config.strip_null_bytes, flags, truncated)) {
                break;
              }
              flags |= kCanonicalizeFlagBackslashDecoded;
              changed = true;
              i = j + 1;
              continue;
            }
          } else if (i + 5 < n) {
            const int h0 = hexVal(in[i + 2]);
            const int h1 = hexVal(in[i + 3]);
            const int h2 = hexVal(in[i + 4]);
            const int h3 = hexVal(in[i + 5]);
            if (h0 >= 0 && h1 >= 0 && h2 >= 0 && h3 >= 0) {
              const uint32_t cp = (static_cast<uint32_t>(h0) << 12) |
                                  (static_cast<uint32_t>(h1) << 8) |
                                  (static_cast<uint32_t>(h2) << 4) | static_cast<uint32_t>(h3);
              if (!appendCodePoint(out, cp, cap, config.strip_null_bytes, flags, truncated)) {
                break;
              }
              flags |= kCanonicalizeFlagBackslashDecoded;
              changed = true;
              i += 6;
              continue;
            }
          }
        } else if (next_c == '0' && i + 3 < n && in[i + 2] == '0' && hexVal(in[i + 3]) >= 0) {
          // Zero-padded CSS hex escape like \00003c or \00ff21 (up to 6 hex digits + optional ws).
          size_t j = i + 1;
          uint32_t cp = 0;
          size_t digits = 0;
          while (j < n && digits < 6) {
            int d = hexVal(in[j]);
            if (d < 0) {
              break;
            }
            cp = (cp << 4) | static_cast<uint32_t>(d);
            ++digits;
            ++j;
          }
          if (j < n && (in[j] == ' ' || in[j] == '\t' || in[j] == '\n' || in[j] == '\r')) {
            ++j;
          }
          if (!appendCodePoint(out, cp, cap, config.strip_null_bytes, flags, truncated)) {
            break;
          }
          flags |= kCanonicalizeFlagBackslashDecoded;
          changed = true;
          i = j;
          continue;
        } else if (next_c >= '0' && next_c <= '7') {
          // Octal escape \0..\377 (1..3 octal digits).
          size_t j = i + 1;
          uint32_t val = 0;
          size_t digits = 0;
          while (j < n && digits < 3 && in[j] >= '0' && in[j] <= '7') {
            uint32_t next_val = (val << 3) | static_cast<uint32_t>(in[j] - '0');
            if (next_val > 255) {
              break;
            }
            val = next_val;
            ++digits;
            ++j;
          }
          if (!appendByte(out, static_cast<char>(val), cap, config.strip_null_bytes, flags,
                          truncated)) {
            break;
          }
          flags |= kCanonicalizeFlagBackslashDecoded;
          changed = true;
          i = j;
          continue;
        } else {
          char mapped = 0;
          bool is_escape = true;
          switch (next_c) {
          case 'n':
            mapped = '\n';
            break;
          case 'r':
            mapped = '\r';
            break;
          case 't':
            mapped = '\t';
            break;
          case 'b':
            mapped = '\b';
            break;
          case 'f':
            mapped = '\f';
            break;
          case 'v':
            mapped = '\v';
            break;
          case '\\':
            mapped = '\\';
            break;
          case '\'':
            mapped = '\'';
            break;
          case '"':
            mapped = '"';
            break;
          case '/':
            mapped = '/';
            break;
          default:
            is_escape = false;
            break;
          }
          if (is_escape) {
            if (!appendByte(out, mapped, cap, config.strip_null_bytes, flags, truncated)) {
              break;
            }
            flags |= kCanonicalizeFlagBackslashDecoded;
            changed = true;
            i += 2;
            continue;
          }
        }
      }

      if (!appendByte(out, c, cap, config.strip_null_bytes, flags, truncated)) {
        break;
      }
      ++i;
    }

    return changed;
  }
};

} // namespace Common
} // namespace Wge
