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
#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include "string.h"

namespace Wge {
namespace Common {

/**
 * 256-bit byte presence mask for O(1) necessary-condition regex prefiltering.
 */
struct ByteMask256 {
  uint64_t bits[4]{0, 0, 0, 0};

  inline void set(uint8_t b) { bits[b >> 6] |= (1ULL << (b & 63)); }
  inline void clear(uint8_t b) { bits[b >> 6] &= ~(1ULL << (b & 63)); }
  inline bool test(uint8_t b) const { return (bits[b >> 6] & (1ULL << (b & 63))) != 0; }

  inline void setRange(uint8_t lo, uint8_t hi) {
    for (int c = lo; c <= hi; ++c) {
      set(static_cast<uint8_t>(c));
    }
  }

  inline void clearRange(uint8_t lo, uint8_t hi) {
    for (int c = lo; c <= hi; ++c) {
      clear(static_cast<uint8_t>(c));
    }
  }

  inline void setNonAscii() {
    bits[2] = ~0ULL;
    bits[3] = ~0ULL;
  }

  inline void setAll() {
    bits[0] = ~0ULL;
    bits[1] = ~0ULL;
    bits[2] = ~0ULL;
    bits[3] = ~0ULL;
  }

  inline void orWith(const ByteMask256& o) {
    bits[0] |= o.bits[0];
    bits[1] |= o.bits[1];
    bits[2] |= o.bits[2];
    bits[3] |= o.bits[3];
  }

  inline bool operator==(const ByteMask256& o) const {
    return bits[0] == o.bits[0] && bits[1] == o.bits[1] && bits[2] == o.bits[2] &&
           bits[3] == o.bits[3];
  }

  inline bool intersects(const ByteMask256& o) const {
    return ((bits[0] & o.bits[0]) | (bits[1] & o.bits[1]) | (bits[2] & o.bits[2]) |
            (bits[3] & o.bits[3])) != 0;
  }

  inline bool isPureAscii() const { return (bits[2] | bits[3]) == 0; }

  // Exact bitset image under ASCII t:lowercase ('A'..'Z' -> 'a'..'z').
  inline ByteMask256 foldAsciiUpperToLower() const {
    constexpr uint64_t kUpperMask = 0x0000000007FFFFFEULL; // ASCII 65..90 -> bits 1..26 of bits[1]
    ByteMask256 out = *this;
    out.bits[1] = (bits[1] & ~kUpperMask) | ((bits[1] & kUpperMask) << 32);
    return out;
  }

  inline int popcount() const {
    return std::popcount(bits[0]) + std::popcount(bits[1]) + std::popcount(bits[2]) +
           std::popcount(bits[3]);
  }

  // Lower score means more selective on typical ASCII HTTP traffic.
  inline int selectivityScore() const {
    constexpr uint64_t kDigitsMask = 0x03FF000000000000ULL; // '0'-'9' (48..57) in bits[0]
    constexpr uint64_t kCommonPunct0 =
        (1ULL << ' ') | (1ULL << '-') | (1ULL << '.') | (1ULL << '/') | (1ULL << '=');
    constexpr uint64_t kLowerAlphaMask = 0x07FFFFFE00000000ULL; // 'a'-'z' (97..122 -> 33..58)
    constexpr uint64_t kUpperAlphaMask = 0x0000000007FFFFFEULL; // 'A'-'Z' (65..90 -> 1..26)
    // Frequent English/HTTP letters (e,t,a,o,i,n,s,r,h,l) occur in most headers/URIs; penalize
    // them so compile-time prefilters prefer rarer letters (q,z,x,j,k,v,w,y,f,b,g,p,c,m,u,d).
    constexpr uint64_t kFrequentLowerMask =
        (1ULL << ('e' - 64)) | (1ULL << ('t' - 64)) | (1ULL << ('a' - 64)) |
        (1ULL << ('o' - 64)) | (1ULL << ('i' - 64)) | (1ULL << ('n' - 64)) |
        (1ULL << ('s' - 64)) | (1ULL << ('r' - 64)) | (1ULL << ('h' - 64)) |
        (1ULL << ('l' - 64));
    constexpr uint64_t kMediumLowerMask =
        (1ULL << ('d' - 64)) | (1ULL << ('c' - 64)) | (1ULL << ('u' - 64)) |
        (1ULL << ('m' - 64)) | (1ULL << ('p' - 64)) | (1ULL << ('g' - 64));
    // Non-ASCII bytes rarely appear in ASCII HTTP traffic, so count them as minimal weight.
    int score = std::popcount(bits[0]) + std::popcount(bits[1]) + (isPureAscii() ? 0 : 1);
    score += 6 * std::popcount(bits[1] & kLowerAlphaMask);
    score += 4 * std::popcount(bits[1] & kFrequentLowerMask);
    score += 2 * std::popcount(bits[1] & kMediumLowerMask);
    score += 3 * std::popcount(bits[1] & kUpperAlphaMask);
    score += 3 * std::popcount(bits[0] & kDigitsMask);
    score += 2 * std::popcount(bits[0] & kCommonPunct0);
    return score;
  }

  static inline ByteMask256 compute(std::string_view s) {
    uint64_t w0 = 0, w1 = 0, w2 = 0, w3 = 0;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    size_t i = 0;
    for (; i + 8 <= n; i += 8) {
      uint64_t chunk;
      ::memcpy(&chunk, p + i, sizeof(chunk));
      if ((chunk & 0x8080808080808080ULL) == 0)
        [[likely]] {
          for (int k = 0; k < 8; ++k) {
            const uint8_t b = static_cast<uint8_t>(chunk >> (k * 8));
            const uint64_t bit = 1ULL << (b & 63);
            const uint64_t hi = -static_cast<uint64_t>(b >> 6);
            w1 |= bit & hi;
            w0 |= bit & ~hi;
          }
          continue;
        }
      for (int k = 0; k < 8; ++k) {
        const uint8_t b = p[i + k];
        const uint64_t bit = 1ULL << (b & 63);
        const uint8_t q = b >> 6;
        w0 |= (q == 0) ? bit : 0ULL;
        w1 |= (q == 1) ? bit : 0ULL;
        w2 |= (q == 2) ? bit : 0ULL;
        w3 |= (q == 3) ? bit : 0ULL;
      }
    }
    for (; i < n; ++i) {
      const uint8_t b = p[i];
      const uint64_t bit = 1ULL << (b & 63);
      const uint8_t q = b >> 6;
      w0 |= (q == 0) ? bit : 0ULL;
      w1 |= (q == 1) ? bit : 0ULL;
      w2 |= (q == 2) ? bit : 0ULL;
      w3 |= (q == 3) ? bit : 0ULL;
    }
    return ByteMask256{{w0, w1, w2, w3}};
  }
};

/**
 * Sound, conservative compile-time regex prefilter.
 *
 * Extracts necessary conditions (minimum byte length, up to 3 required byte-set clauses, and an
 * optional required literal substring) that MUST hold for any match of the regex. Whenever any
 * unsupported or ambiguous construct is encountered, the analyzer conservatively falls back to
 * weaker or empty constraints, guaranteeing zero false negatives.
 */
class RegexPrefilter {
public:
  RegexPrefilter() = default;

  static RegexPrefilter compile(std::string_view pattern, bool case_less) {
    RegexPrefilter pf;
    Parser parser(pattern, case_less);
    ExprInfo info;
    if (!parser.parseAll(info)) {
      return pf;
    }

    pf.min_len_ = info.min_len;
    pf.mask_count_ = info.mask_count;
    for (uint8_t i = 0; i < info.mask_count; ++i) {
      pf.req_masks_[i] = info.masks[i];
    }

    if (info.req_lit.size() >= 2) {
      pf.req_lit_ = std::move(info.req_lit);
      pf.req_lit_ci_ = info.req_lit_ci;
      if (pf.req_lit_ci_) {
        for (char& c : pf.req_lit_) {
          c = static_cast<char>(asciiToLower(static_cast<unsigned char>(c)));
        }
      }
    }
    return pf;
  }

  inline size_t minLen() const { return min_len_; }
  inline uint8_t maskCount() const { return mask_count_; }
  inline const ByteMask256& reqMask(uint8_t idx) const { return req_masks_[idx]; }
  inline bool hasPrefilter() const {
    return min_len_ > 0 || mask_count_ > 0 || !req_lit_.empty();
  }
  inline bool needsByteMask() const {
    return mask_count_ > 0 || (!req_lit_.empty() && req_lit_ci_);
  }

  inline bool mightMatch(std::string_view subject, const ByteMask256* input_mask) const {
    if (subject.size() < min_len_) {
      return false;
    }

    if (input_mask) {
      for (uint8_t i = 0; i < mask_count_; ++i) {
        if (!req_masks_[i].intersects(*input_mask)) {
          return false;
        }
      }
    }

    if (!req_lit_.empty()) {
      if (!req_lit_ci_) {
        if (subject.find(req_lit_) == std::string_view::npos) {
          return false;
        }
      } else if (input_mask && input_mask->isPureAscii()) {
        // On pure ASCII input, Unicode case-folding (Kelvin/long-s) cannot occur.
        if (!containsIgnoreCaseAscii(subject, req_lit_)) {
          return false;
        }
      }
    }

    return true;
  }

  inline bool mightMatchUnion(size_t max_len, const ByteMask256& union_mask) const {
    if (max_len < min_len_) {
      return false;
    }
    for (uint8_t i = 0; i < mask_count_; ++i) {
      if (!req_masks_[i].intersects(union_mask)) {
        return false;
      }
    }
    return true;
  }

private:
  static constexpr uint8_t kMaxMasks = 3;
  static constexpr int kMaxUsefulPopcount = 254;
  static constexpr int kMaxDepth = 64;

  struct ExprInfo {
    size_t min_len{0};
    ByteMask256 masks[kMaxMasks];
    uint8_t mask_count{0};

    // Exact literal represented by the entire subexpression (if any).
    bool is_exact{false};
    bool exact_ci{false};
    std::string exact_lit;

    // Best required literal substring within this subexpression (if any).
    bool req_lit_ci{false};
    std::string req_lit;

    static ExprInfo emptyMatch() {
      ExprInfo e;
      e.min_len = 0;
      e.is_exact = true;
      return e;
    }

    static ExprInfo zeroWidthAssertion() {
      ExprInfo e;
      e.min_len = 0;
      e.is_exact = false;
      return e;
    }

    void addMask(const ByteMask256& m) {
      int pop = m.popcount();
      if (pop == 0 || pop >= kMaxUsefulPopcount) {
        return;
      }
      for (uint8_t i = 0; i < mask_count; ++i) {
        if (masks[i] == m) {
          return;
        }
      }
      if (mask_count < kMaxMasks) {
        masks[mask_count++] = m;
        return;
      }
      int worst_idx = 0;
      int worst_score = masks[0].selectivityScore();
      for (uint8_t i = 1; i < kMaxMasks; ++i) {
        int s = masks[i].selectivityScore();
        if (s > worst_score) {
          worst_score = s;
          worst_idx = i;
        }
      }
      if (m.selectivityScore() < worst_score) {
        masks[worst_idx] = m;
      }
    }

    void sortMasks() {
      for (uint8_t i = 0; i < mask_count; ++i) {
        for (uint8_t j = i + 1; j < mask_count; ++j) {
          if (masks[j].selectivityScore() < masks[i].selectivityScore()) {
            std::swap(masks[i], masks[j]);
          }
        }
      }
    }
  };

  static inline bool containsIgnoreCaseAscii(std::string_view haystack,
                                             std::string_view lower_needle) {
    const size_t n = haystack.size();
    const size_t m = lower_needle.size();
    if (m == 0) {
      return true;
    }
    if (n < m) {
      return false;
    }
    const char* h = haystack.data();
    const char* p = lower_needle.data();
    const unsigned char first = static_cast<unsigned char>(p[0]);
    const size_t limit = n - m;
    if (first >= 'a' && first <= 'z') {
      for (size_t i = 0; i <= limit; ++i) {
        if ((static_cast<unsigned char>(h[i]) | 0x20U) == first) {
          size_t j = 1;
          while (j < m && asciiToLower(static_cast<unsigned char>(h[i + j])) ==
                              static_cast<unsigned char>(p[j])) {
            ++j;
          }
          if (j == m) {
            return true;
          }
        }
      }
    } else {
      size_t i = 0;
      while (i <= limit) {
        const void* found = ::memchr(h + i, first, limit - i + 1);
        if (!found) {
          return false;
        }
        i = static_cast<size_t>(static_cast<const char*>(found) - h);
        size_t j = 1;
        while (j < m && asciiToLower(static_cast<unsigned char>(h[i + j])) ==
                            static_cast<unsigned char>(p[j])) {
          ++j;
        }
        if (j == m) {
          return true;
        }
        ++i;
      }
    }
    return false;
  }

  static inline int literalQuality(std::string_view lit, bool ci) {
    int q = static_cast<int>(lit.size()) * 4 + (ci ? 0 : 2);
    for (char c : lit) {
      unsigned char uc = static_cast<unsigned char>(c);
      if (!(uc >= 'a' && uc <= 'z') && !(uc >= 'A' && uc <= 'Z') && !(uc >= '0' && uc <= '9')) {
        q += 3;
      }
    }
    return q;
  }

  static inline bool hasAsciiAlpha(std::string_view s) {
    for (char c : s) {
      unsigned char uc = static_cast<unsigned char>(c);
      if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z')) {
        return true;
      }
    }
    return false;
  }

  static inline void considerReqLit(ExprInfo& dst, const std::string& cand, bool cand_ci) {
    if (cand.size() < 2) {
      return;
    }
    bool effective_ci = cand_ci && hasAsciiAlpha(cand);
    if (dst.req_lit.empty() ||
        literalQuality(cand, effective_ci) > literalQuality(dst.req_lit, dst.req_lit_ci)) {
      dst.req_lit = cand;
      dst.req_lit_ci = effective_ci;
    }
  }

  static inline void setCharWithCase(ByteMask256& m, uint8_t b, bool ci) {
    if (b >= 0x80) {
      m.setNonAscii();
      return;
    }
    if (ci && ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z'))) {
      uint8_t lo = static_cast<uint8_t>(asciiToLower(b));
      uint8_t hi = static_cast<uint8_t>(lo - ('a' - 'A'));
      m.set(lo);
      m.set(hi);
      // Account for Unicode case-folding in RE2 UTF-8 mode (U+212A Kelvin -> k, U+017F long-s -> s)
      if (lo == 'k' || lo == 's') {
        m.setNonAscii();
      }
    } else {
      m.set(b);
    }
  }

  static inline void applyCaseFoldToMask(ByteMask256& m, bool negated) {
    // Expand ASCII letters in m to both cases; if not negated and k/s present, add non-ASCII.
    for (uint8_t lo = 'a'; lo <= 'z'; ++lo) {
      uint8_t hi = static_cast<uint8_t>(lo - ('a' - 'A'));
      if (m.test(lo) || m.test(hi)) {
        m.set(lo);
        m.set(hi);
        if (!negated && (lo == 'k' || lo == 's')) {
          m.setNonAscii();
        }
      }
    }
  }

  class Parser {
  public:
    Parser(std::string_view pattern, bool case_less) : pat_(pattern), ci_(case_less) {}

    bool parseAll(ExprInfo& out) {
      if (pat_.empty()) {
        out = ExprInfo::emptyMatch();
        return true;
      }
      if (!parseAlt(out, 0)) {
        return false;
      }
      if (pos_ != pat_.size()) {
        return false;
      }
      out.sortMasks();
      return true;
    }

  private:
    static inline int hexVal(char c) {
      if (c >= '0' && c <= '9') {
        return c - '0';
      }
      if (c >= 'a' && c <= 'f') {
        return 10 + (c - 'a');
      }
      if (c >= 'A' && c <= 'F') {
        return 10 + (c - 'A');
      }
      return -1;
    }

    static ExprInfo mergeConcat(const ExprInfo& a, const ExprInfo& b) {
      ExprInfo res;
      res.min_len = std::min<size_t>(a.min_len + b.min_len, 65535);
      for (uint8_t i = 0; i < a.mask_count; ++i) {
        res.addMask(a.masks[i]);
      }
      for (uint8_t i = 0; i < b.mask_count; ++i) {
        res.addMask(b.masks[i]);
      }

      if (a.is_exact && b.is_exact) {
        bool a_alpha = hasAsciiAlpha(a.exact_lit);
        bool b_alpha = hasAsciiAlpha(b.exact_lit);
        if (a.exact_lit.empty()) {
          res.is_exact = true;
          res.exact_lit = b.exact_lit;
          res.exact_ci = b.exact_ci;
        } else if (b.exact_lit.empty()) {
          res.is_exact = true;
          res.exact_lit = a.exact_lit;
          res.exact_ci = a.exact_ci;
        } else if (a.exact_ci == b.exact_ci || !a_alpha || !b_alpha) {
          res.is_exact = true;
          res.exact_lit = a.exact_lit + b.exact_lit;
          res.exact_ci = (a_alpha && a.exact_ci) || (b_alpha && b.exact_ci);
          if (res.exact_lit.size() > 64) {
            res.is_exact = false;
          }
        }
      }

      considerReqLit(res, a.req_lit, a.req_lit_ci);
      considerReqLit(res, b.req_lit, b.req_lit_ci);
      if (res.is_exact) {
        considerReqLit(res, res.exact_lit, res.exact_ci);
      }
      return res;
    }

    static ExprInfo mergeAlt(const ExprInfo& a, const ExprInfo& b) {
      ExprInfo res;
      res.min_len = std::min(a.min_len, b.min_len);
      res.is_exact = false;

      if (a.mask_count > 0 && b.mask_count > 0) {
        ByteMask256 best1;
        int best1_score = 1000000;
        uint8_t best1_i = 0, best1_j = 0;
        for (uint8_t i = 0; i < a.mask_count; ++i) {
          for (uint8_t j = 0; j < b.mask_count; ++j) {
            ByteMask256 u = a.masks[i];
            u.orWith(b.masks[j]);
            int sc = u.selectivityScore();
            if (sc < best1_score) {
              best1_score = sc;
              best1 = u;
              best1_i = i;
              best1_j = j;
            }
          }
        }
        res.addMask(best1);

        // Also keep a second distinct unioned clause if both sides have >= 2 clauses.
        if (a.mask_count >= 2 && b.mask_count >= 2) {
          ByteMask256 best2;
          int best2_score = 1000000;
          for (uint8_t i = 0; i < a.mask_count; ++i) {
            if (i == best1_i) {
              continue;
            }
            for (uint8_t j = 0; j < b.mask_count; ++j) {
              if (j == best1_j) {
                continue;
              }
              ByteMask256 u = a.masks[i];
              u.orWith(b.masks[j]);
              if (u == best1) {
                continue;
              }
              int sc = u.selectivityScore();
              if (sc < best2_score) {
                best2_score = sc;
                best2 = u;
              }
            }
          }
          if (best2_score < 1000000) {
            res.addMask(best2);
          }
        }
      }

      if (!a.req_lit.empty() && !b.req_lit.empty()) {
        if (a.req_lit == b.req_lit && a.req_lit_ci == b.req_lit_ci) {
          res.req_lit = a.req_lit;
          res.req_lit_ci = a.req_lit_ci;
        } else if (a.is_exact && b.is_exact && a.exact_ci == b.exact_ci) {
          size_t max_p = std::min(a.exact_lit.size(), b.exact_lit.size());
          size_t p = 0;
          if (!a.exact_ci) {
            while (p < max_p && a.exact_lit[p] == b.exact_lit[p]) {
              ++p;
            }
          } else {
            while (p < max_p &&
                   asciiToLower(static_cast<unsigned char>(a.exact_lit[p])) ==
                       asciiToLower(static_cast<unsigned char>(b.exact_lit[p]))) {
              ++p;
            }
          }
          if (p >= 2) {
            considerReqLit(res, a.exact_lit.substr(0, p), a.exact_ci);
          }
        }
      }

      return res;
    }

    bool parseAlt(ExprInfo& out, int depth) {
      if (depth > kMaxDepth) {
        return false;
      }
      if (!parseConcat(out, depth)) {
        return false;
      }
      while (pos_ < pat_.size() && pat_[pos_] == '|') {
        ++pos_;
        ExprInfo rhs;
        if (!parseConcat(rhs, depth)) {
          return false;
        }
        out = mergeAlt(out, rhs);
      }
      return true;
    }

    bool parseConcat(ExprInfo& out, int depth) {
      out = ExprInfo::emptyMatch();
      while (pos_ < pat_.size()) {
        char c = pat_[pos_];
        if (c == ')' || c == '|') {
          break;
        }
        ExprInfo atom;
        if (!parseQuantifiedAtom(atom, depth)) {
          return false;
        }
        out = mergeConcat(out, atom);
      }
      return true;
    }

    bool parseQuantifiedAtom(ExprInfo& out, int depth) {
      if (!parseAtom(out, depth)) {
        return false;
      }

      if (pos_ >= pat_.size()) {
        return true;
      }

      char q = pat_[pos_];
      if (q == '*' || q == '?') {
        ++pos_;
        if (pos_ < pat_.size() && (pat_[pos_] == '?' || pat_[pos_] == '+')) {
          ++pos_;
        }
        out = ExprInfo::zeroWidthAssertion();
      } else if (q == '+') {
        ++pos_;
        if (pos_ < pat_.size() && (pat_[pos_] == '?' || pat_[pos_] == '+')) {
          ++pos_;
        }
        out.is_exact = false;
        out.exact_lit.clear();
      } else if (q == '{') {
        size_t save = pos_;
        ++pos_;
        size_t min_rep = 0;
        bool has_digits = false;
        while (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '9') {
          has_digits = true;
          if (min_rep < 65535) {
            min_rep = min_rep * 10 + static_cast<size_t>(pat_[pos_] - '0');
          }
          ++pos_;
        }
        bool is_quant = false;
        bool exact_rep = false;
        if (has_digits && pos_ < pat_.size()) {
          if (pat_[pos_] == '}') {
            ++pos_;
            is_quant = true;
            exact_rep = true;
          } else if (pat_[pos_] == ',') {
            ++pos_;
            size_t max_rep = 0;
            bool has_max = false;
            while (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '9') {
              has_max = true;
              if (max_rep < 65535) {
                max_rep = max_rep * 10 + static_cast<size_t>(pat_[pos_] - '0');
              }
              ++pos_;
            }
            if (pos_ < pat_.size() && pat_[pos_] == '}' && (!has_max || max_rep >= min_rep)) {
              ++pos_;
              is_quant = true;
            }
          }
        }
        if (is_quant) {
          if (pos_ < pat_.size() && (pat_[pos_] == '?' || pat_[pos_] == '+')) {
            ++pos_;
          }
          if (min_rep == 0) {
            out = ExprInfo::zeroWidthAssertion();
          } else {
            out.min_len = std::min<size_t>(out.min_len * min_rep, 65535);
            if (!exact_rep || min_rep != 1) {
              out.is_exact = false;
              out.exact_lit.clear();
            }
          }
        } else {
          // Literal '{' in RE2/PCRE2 — rewind so the next concat iteration parses '{' as literal.
          pos_ = save;
        }
      }

      return true;
    }

    bool parseAtom(ExprInfo& out, int depth) {
      char c = pat_[pos_];
      if (c == '(') {
        return parseGroup(out, depth + 1);
      }
      if (c == '[') {
        return parseCharClass(out);
      }
      if (c == '\\') {
        return parseEscape(out);
      }
      if (c == '^' || c == '$') {
        ++pos_;
        out = ExprInfo::zeroWidthAssertion();
        return true;
      }
      if (c == '.') {
        ++pos_;
        out = ExprInfo{};
        out.min_len = 1;
        return true;
      }
      if (c == '*' || c == '+' || c == '?') {
        return false;
      }

      // Plain literal byte (including literal '{' / '}')
      ++pos_;
      uint8_t b = static_cast<uint8_t>(c);
      out = ExprInfo{};
      out.min_len = 1;
      ByteMask256 m;
      setCharWithCase(m, b, ci_);
      out.addMask(m);
      if (b < 0x80) {
        out.is_exact = true;
        out.exact_lit.assign(1, c);
        out.exact_ci = ci_ && hasAsciiAlpha(out.exact_lit);
      }
      return true;
    }

    // Skip a balanced parenthesized subexpression starting after the opening '(?...' prefix.
    // Respects backslash escapes and [...] character classes (including POSIX [:...:]).
    bool skipBalancedGroup() {
      int depth = 1;
      bool in_class = false;
      bool class_first = false;
      while (pos_ < pat_.size() && depth > 0) {
        char c = pat_[pos_++];
        if (c == '\\') {
          if (pos_ < pat_.size()) {
            ++pos_;
          }
          class_first = false;
          continue;
        }
        if (in_class) {
          if (c == '[' && pos_ < pat_.size() &&
              (pat_[pos_] == ':' || pat_[pos_] == '.' || pat_[pos_] == '=')) {
            char delim = pat_[pos_++];
            while (pos_ + 1 < pat_.size()) {
              if (pat_[pos_] == delim && pat_[pos_ + 1] == ']') {
                pos_ += 2;
                break;
              }
              ++pos_;
            }
            class_first = false;
            continue;
          }
          if (c == ']' && !class_first) {
            in_class = false;
          }
          class_first = false;
          continue;
        }
        if (c == '[') {
          in_class = true;
          class_first = true;
          if (pos_ < pat_.size() && pat_[pos_] == '^') {
            ++pos_;
          }
        } else if (c == '(') {
          ++depth;
        } else if (c == ')') {
          --depth;
        }
      }
      return depth == 0 && !in_class;
    }

    bool parseGroup(ExprInfo& out, int depth) {
      if (depth > kMaxDepth) {
        return false;
      }
      ++pos_; // skip '('
      bool saved_ci = ci_;

      if (pos_ < pat_.size() && pat_[pos_] == '?') {
        ++pos_;
        if (pos_ >= pat_.size()) {
          return false;
        }
        char next = pat_[pos_];
        if (next == ':' || next == '>') {
          // Non-capturing (?:...) or atomic (?>...) group
          ++pos_;
          if (!parseAlt(out, depth)) {
            return false;
          }
          if (pos_ >= pat_.size() || pat_[pos_] != ')') {
            return false;
          }
          ++pos_;
          ci_ = saved_ci;
          return true;
        }
        if (next == '=' || next == '!') {
          // Positive/negative lookahead (?=...) / (?!...) — zero-width assertion
          ++pos_;
          if (!skipBalancedGroup()) {
            return false;
          }
          out = ExprInfo::zeroWidthAssertion();
          return true;
        }
        if (next == '<') {
          if (pos_ + 1 < pat_.size() && (pat_[pos_ + 1] == '=' || pat_[pos_ + 1] == '!')) {
            // Positive/negative lookbehind (?<=...) / (?<!...) — zero-width assertion
            pos_ += 2;
            if (!skipBalancedGroup()) {
              return false;
            }
            out = ExprInfo::zeroWidthAssertion();
            return true;
          }
          // Named group (?<name>...)
          ++pos_;
          while (pos_ < pat_.size() && pat_[pos_] != '>') {
            ++pos_;
          }
          if (pos_ >= pat_.size()) {
            return false;
          }
          ++pos_;
          if (!parseAlt(out, depth)) {
            return false;
          }
          if (pos_ >= pat_.size() || pat_[pos_] != ')') {
            return false;
          }
          ++pos_;
          ci_ = saved_ci;
          return true;
        }
        if (next == '#') {
          ++pos_;
          while (pos_ < pat_.size() && pat_[pos_] != ')') {
            if (pat_[pos_] == '\\' && pos_ + 1 < pat_.size()) {
              pos_ += 2;
            } else {
              ++pos_;
            }
          }
          if (pos_ >= pat_.size()) {
            return false;
          }
          ++pos_;
          out = ExprInfo::emptyMatch();
          return true;
        }
        if (next == 'P' && pos_ + 1 < pat_.size() && pat_[pos_ + 1] == '<') {
          pos_ += 2;
          while (pos_ < pat_.size() && pat_[pos_] != '>') {
            ++pos_;
          }
          if (pos_ >= pat_.size()) {
            return false;
          }
          ++pos_;
          if (!parseAlt(out, depth)) {
            return false;
          }
          if (pos_ >= pat_.size() || pat_[pos_] != ')') {
            return false;
          }
          ++pos_;
          ci_ = saved_ci;
          return true;
        }
        if (next == 'i' || next == 'm' || next == 's' || next == 'U' || next == '-') {
          bool new_ci = ci_;
          bool neg = false;
          while (pos_ < pat_.size()) {
            char f = pat_[pos_];
            if (f == '-') {
              if (neg) {
                return false;
              }
              neg = true;
              ++pos_;
            } else if (f == 'i') {
              new_ci = !neg;
              ++pos_;
            } else if (f == 'm' || f == 's' || f == 'U') {
              ++pos_;
            } else if (f == ')') {
              ++pos_;
              ci_ = new_ci;
              out = ExprInfo::emptyMatch();
              return true;
            } else if (f == ':') {
              ++pos_;
              ci_ = new_ci;
              if (!parseAlt(out, depth)) {
                return false;
              }
              if (pos_ >= pat_.size() || pat_[pos_] != ')') {
                return false;
              }
              ++pos_;
              ci_ = saved_ci;
              return true;
            } else {
              return false;
            }
          }
          return false;
        }
        return false;
      }

      if (!parseAlt(out, depth)) {
        return false;
      }
      if (pos_ >= pat_.size() || pat_[pos_] != ')') {
        return false;
      }
      ++pos_;
      ci_ = saved_ci;
      return true;
    }

    bool parseHexEscape(bool& is_single_ascii, uint8_t& single_byte, ByteMask256& cls_mask) {
      is_single_ascii = false;
      if (pos_ < pat_.size() && pat_[pos_] == '{') {
        ++pos_;
        uint32_t val = 0;
        size_t digits = 0;
        while (pos_ < pat_.size() && pat_[pos_] != '}') {
          int hv = hexVal(pat_[pos_++]);
          if (hv < 0) {
            return false;
          }
          if (val <= 0xFFFF) {
            val = (val << 4) | static_cast<uint32_t>(hv);
          }
          ++digits;
        }
        if (digits == 0 || pos_ >= pat_.size() || pat_[pos_] != '}') {
          return false;
        }
        ++pos_;
        if (val < 0x80) {
          is_single_ascii = true;
          single_byte = static_cast<uint8_t>(val);
        } else {
          cls_mask.setNonAscii();
        }
        return true;
      }
      if (pos_ + 2 > pat_.size()) {
        return false;
      }
      int h1 = hexVal(pat_[pos_]);
      int h2 = hexVal(pat_[pos_ + 1]);
      if (h1 < 0 || h2 < 0) {
        return false;
      }
      pos_ += 2;
      uint8_t b = static_cast<uint8_t>((h1 << 4) | h2);
      if (b < 0x80) {
        is_single_ascii = true;
        single_byte = b;
      } else {
        cls_mask.setNonAscii();
      }
      return true;
    }

    bool parseEscape(ExprInfo& out) {
      ++pos_; // skip '\'
      if (pos_ >= pat_.size()) {
        return false;
      }
      char c = pat_[pos_++];
      out = ExprInfo{};
      ByteMask256 m;
      switch (c) {
      case 'b':
      case 'B':
      case 'A':
      case 'z':
      case 'Z':
        out = ExprInfo::zeroWidthAssertion();
        return true;
      case 'd':
        out.min_len = 1;
        m.setRange('0', '9');
        out.addMask(m);
        return true;
      case 'D':
        out.min_len = 1;
        m.setAll();
        m.clearRange('0', '9');
        out.addMask(m);
        return true;
      case 'w':
        out.min_len = 1;
        m.setRange('0', '9');
        m.setRange('A', 'Z');
        m.setRange('a', 'z');
        m.set('_');
        out.addMask(m);
        return true;
      case 'W':
        out.min_len = 1;
        m.setAll();
        m.clearRange('0', '9');
        m.clearRange('A', 'Z');
        m.clearRange('a', 'z');
        m.clear('_');
        out.addMask(m);
        return true;
      case 's':
        out.min_len = 1;
        m.set(' ');
        m.set('\t');
        m.set('\n');
        m.set('\r');
        m.set('\f');
        m.set('\v');
        out.addMask(m);
        return true;
      case 'S':
        out.min_len = 1;
        m.setAll();
        m.clear(' ');
        m.clear('\t');
        m.clear('\n');
        m.clear('\r');
        m.clear('\f');
        out.addMask(m);
        return true;
      case 'v':
        // RE2: \x0b; PCRE2: \x0a,\x0b,\x0c,\x0d,\x85
        out.min_len = 1;
        m.set('\n');
        m.set('\v');
        m.set('\f');
        m.set('\r');
        m.setNonAscii();
        out.addMask(m);
        return true;
      case 'V':
        out.min_len = 1;
        m.setAll();
        m.clear('\v');
        out.addMask(m);
        return true;
      case 'h':
        // PCRE2: space, tab, \xa0
        out.min_len = 1;
        m.set(' ');
        m.set('\t');
        m.setNonAscii();
        out.addMask(m);
        return true;
      case 'H':
        out.min_len = 1;
        m.setAll();
        m.clear(' ');
        m.clear('\t');
        out.addMask(m);
        return true;
      case 't':
        return makeLiteralAtom(out, '\t');
      case 'n':
        return makeLiteralAtom(out, '\n');
      case 'r':
        return makeLiteralAtom(out, '\r');
      case 'f':
        return makeLiteralAtom(out, '\f');
      case 'a':
        return makeLiteralAtom(out, '\a');
      case 'x': {
        bool is_single = false;
        uint8_t sb = 0;
        if (!parseHexEscape(is_single, sb, m)) {
          return false;
        }
        if (is_single) {
          return makeLiteralAtom(out, sb);
        }
        out.min_len = 1;
        out.addMask(m);
        return true;
      }
      case '0': {
        if (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '7') {
          return false;
        }
        return makeLiteralAtom(out, 0);
      }
      default: {
        unsigned char uc = static_cast<unsigned char>(c);
        if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
            uc >= 0x80) {
          return false;
        }
        return makeLiteralAtom(out, uc);
      }
      }
    }

    bool makeLiteralAtom(ExprInfo& out, uint8_t b) const {
      out = ExprInfo{};
      out.min_len = 1;
      ByteMask256 m;
      setCharWithCase(m, b, ci_);
      out.addMask(m);
      if (b < 0x80) {
        out.is_exact = true;
        out.exact_lit.assign(1, static_cast<char>(b));
        out.exact_ci = ci_ && hasAsciiAlpha(out.exact_lit);
      }
      return true;
    }

    bool parsePosixClass(bool outer_negated, ByteMask256& out_mask) {
      // Called when pat_[pos_] == '[' and pat_[pos_ + 1] == ':'
      pos_ += 2;
      bool inner_neg = false;
      if (pos_ < pat_.size() && pat_[pos_] == '^') {
        inner_neg = true;
        ++pos_;
      }
      size_t start = pos_;
      while (pos_ + 1 < pat_.size() && !(pat_[pos_] == ':' && pat_[pos_ + 1] == ']')) {
        ++pos_;
      }
      if (pos_ + 1 >= pat_.size() || pat_[pos_] != ':' || pat_[pos_ + 1] != ']') {
        return false;
      }
      std::string_view name = pat_.substr(start, pos_ - start);
      pos_ += 2;

      ByteMask256 cls;
      if (name == "space") {
        cls.set(' ');
        cls.set('\t');
        cls.set('\n');
        cls.set('\r');
        cls.set('\f');
        cls.set('\v');
      } else if (name == "blank") {
        cls.set(' ');
        cls.set('\t');
      } else if (name == "digit") {
        cls.setRange('0', '9');
      } else if (name == "xdigit") {
        cls.setRange('0', '9');
        cls.setRange('a', 'f');
        cls.setRange('A', 'F');
      } else if (name == "lower") {
        cls.setRange('a', 'z');
      } else if (name == "upper") {
        cls.setRange('A', 'Z');
      } else if (name == "alpha") {
        cls.setRange('a', 'z');
        cls.setRange('A', 'Z');
      } else if (name == "alnum") {
        cls.setRange('0', '9');
        cls.setRange('a', 'z');
        cls.setRange('A', 'Z');
      } else if (name == "word") {
        cls.setRange('0', '9');
        cls.setRange('a', 'z');
        cls.setRange('A', 'Z');
        cls.set('_');
      } else if (name == "cntrl") {
        cls.setRange(0x00, 0x1f);
        cls.set(0x7f);
      } else if (name == "ascii") {
        cls.setRange(0x00, 0x7f);
      } else if (name == "graph") {
        cls.setRange(0x21, 0x7e);
      } else if (name == "print") {
        cls.setRange(0x20, 0x7e);
      } else if (name == "punct") {
        cls.setRange(0x21, 0x2f);
        cls.setRange(0x3a, 0x40);
        cls.setRange(0x5b, 0x60);
        cls.setRange(0x7b, 0x7e);
      } else {
        return false;
      }

      if (ci_) {
        applyCaseFoldToMask(cls, outer_negated ^ inner_neg);
      }
      if (inner_neg) {
        ByteMask256 inv;
        inv.setAll();
        inv.bits[0] &= ~cls.bits[0];
        inv.bits[1] &= ~cls.bits[1];
        if (!outer_negated) {
          inv.setNonAscii();
        }
        out_mask.orWith(inv);
      } else {
        out_mask.orWith(cls);
      }
      return true;
    }

    bool parseClassEscape(bool negated, bool& is_single_ascii, uint8_t& single_byte,
                          ByteMask256& cls_mask) {
      if (pos_ >= pat_.size()) {
        return false;
      }
      char c = pat_[pos_++];
      is_single_ascii = false;
      switch (c) {
      case 'd':
        cls_mask.setRange('0', '9');
        return true;
      case 'D':
        cls_mask.setAll();
        cls_mask.clearRange('0', '9');
        return true;
      case 'w':
        cls_mask.setRange('0', '9');
        cls_mask.setRange('A', 'Z');
        cls_mask.setRange('a', 'z');
        cls_mask.set('_');
        return true;
      case 'W':
        cls_mask.setAll();
        cls_mask.clearRange('0', '9');
        cls_mask.clearRange('A', 'Z');
        cls_mask.clearRange('a', 'z');
        cls_mask.clear('_');
        return true;
      case 's':
        cls_mask.set(' ');
        cls_mask.set('\t');
        cls_mask.set('\n');
        cls_mask.set('\r');
        cls_mask.set('\f');
        if (!negated) {
          cls_mask.set('\v');
        }
        return true;
      case 'S':
        cls_mask.setAll();
        cls_mask.clear(' ');
        cls_mask.clear('\t');
        cls_mask.clear('\n');
        cls_mask.clear('\r');
        cls_mask.clear('\f');
        if (negated) {
          cls_mask.clear('\v');
        }
        return true;
      case 'v':
        cls_mask.set('\v');
        if (!negated) {
          cls_mask.set('\n');
          cls_mask.set('\f');
          cls_mask.set('\r');
          cls_mask.setNonAscii();
        }
        return true;
      case 'V':
        cls_mask.setAll();
        cls_mask.clear('\v');
        if (negated) {
          cls_mask.clear('\n');
          cls_mask.clear('\f');
          cls_mask.clear('\r');
        }
        return true;
      case 'h':
        cls_mask.set(' ');
        cls_mask.set('\t');
        if (!negated) {
          cls_mask.setNonAscii();
        }
        return true;
      case 'H':
        cls_mask.setAll();
        cls_mask.clear(' ');
        cls_mask.clear('\t');
        return true;
      case 't':
        is_single_ascii = true;
        single_byte = '\t';
        return true;
      case 'n':
        is_single_ascii = true;
        single_byte = '\n';
        return true;
      case 'r':
        is_single_ascii = true;
        single_byte = '\r';
        return true;
      case 'f':
        is_single_ascii = true;
        single_byte = '\f';
        return true;
      case 'a':
        is_single_ascii = true;
        single_byte = '\a';
        return true;
      case 'b':
        is_single_ascii = true;
        single_byte = '\b';
        return true;
      case 'x':
        return parseHexEscape(is_single_ascii, single_byte, cls_mask);
      case '0':
      case '1':
      case '2':
      case '3':
      case '4':
      case '5':
      case '6':
      case '7': {
        // Inside [...], octal escapes \0..\377 cannot be backreferences.
        unsigned int val = static_cast<unsigned int>(c - '0');
        for (int k = 0; k < 2 && pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '7'; ++k) {
          val = (val << 3) | static_cast<unsigned int>(pat_[pos_++] - '0');
        }
        if (val < 0x80) {
          is_single_ascii = true;
          single_byte = static_cast<uint8_t>(val);
        } else {
          cls_mask.setNonAscii();
        }
        return true;
      }
      default: {
        unsigned char uc = static_cast<unsigned char>(c);
        if ((uc >= 'a' && uc <= 'z') || (uc >= 'A' && uc <= 'Z') || (uc >= '0' && uc <= '9') ||
            uc >= 0x80) {
          return false;
        }
        is_single_ascii = true;
        single_byte = uc;
        return true;
      }
      }
    }

    bool parseCharClass(ExprInfo& out) {
      ++pos_; // skip '['
      if (pos_ >= pat_.size()) {
        return false;
      }
      bool negated = false;
      if (pat_[pos_] == '^') {
        negated = true;
        ++pos_;
      }

      ByteMask256 excluded_or_included;
      bool first = true;
      bool has_prev_single = false;
      uint8_t prev_single = 0;

      while (pos_ < pat_.size()) {
        char c = pat_[pos_];
        if (c == ']' && !first) {
          ++pos_;
          out = ExprInfo{};
          out.min_len = 1;
          ByteMask256 final_mask;
          if (!negated) {
            final_mask = excluded_or_included;
          } else {
            final_mask.setAll();
            final_mask.bits[0] &= ~excluded_or_included.bits[0];
            final_mask.bits[1] &= ~excluded_or_included.bits[1];
            final_mask.setNonAscii();
          }
          out.addMask(final_mask);
          return true;
        }
        first = false;

        // Handle POSIX classes [:name:] / [:^name:]; bail on [. .] / [= =]
        if (c == '[' && pos_ + 1 < pat_.size()) {
          if (pat_[pos_ + 1] == ':') {
            if (!parsePosixClass(negated, excluded_or_included)) {
              return false;
            }
            has_prev_single = false;
            continue;
          }
          if (pat_[pos_ + 1] == '.' || pat_[pos_ + 1] == '=') {
            return false;
          }
        }

        // Check for range a-b
        if (c == '-' && has_prev_single && pos_ + 1 < pat_.size() && pat_[pos_ + 1] != ']') {
          ++pos_; // skip '-'
          bool end_single = false;
          uint8_t end_byte = 0;
          ByteMask256 tmp_mask;
          if (pat_[pos_] == '\\') {
            ++pos_;
            if (!parseClassEscape(negated, end_single, end_byte, tmp_mask)) {
              return false;
            }
          } else {
            uint8_t ub = static_cast<uint8_t>(pat_[pos_++]);
            if (ub < 0x80) {
              end_single = true;
              end_byte = ub;
            } else {
              tmp_mask.setNonAscii();
            }
          }
          if (!end_single) {
            if (!negated) {
              for (int ch = prev_single; ch < 0x80; ++ch) {
                setCharWithCase(excluded_or_included, static_cast<uint8_t>(ch), ci_);
              }
              excluded_or_included.setNonAscii();
            } else {
              return false;
            }
          } else {
            if (end_byte < prev_single) {
              return false;
            }
            for (int ch = prev_single; ch <= end_byte; ++ch) {
              if (!negated) {
                setCharWithCase(excluded_or_included, static_cast<uint8_t>(ch), ci_);
              } else {
                uint8_t b = static_cast<uint8_t>(ch);
                excluded_or_included.set(b);
                if (ci_ && ((b >= 'a' && b <= 'z') || (b >= 'A' && b <= 'Z'))) {
                  uint8_t lo = static_cast<uint8_t>(asciiToLower(b));
                  excluded_or_included.set(lo);
                  excluded_or_included.set(static_cast<uint8_t>(lo - ('a' - 'A')));
                }
              }
            }
          }
          has_prev_single = false;
          continue;
        }

        if (c == '\\') {
          ++pos_;
          bool is_single = false;
          uint8_t sb = 0;
          ByteMask256 tmp_mask;
          if (!parseClassEscape(negated, is_single, sb, tmp_mask)) {
            return false;
          }
          if (is_single) {
            if (!negated) {
              setCharWithCase(excluded_or_included, sb, ci_);
            } else {
              excluded_or_included.set(sb);
              if (ci_ && ((sb >= 'a' && sb <= 'z') || (sb >= 'A' && sb <= 'Z'))) {
                uint8_t lo = static_cast<uint8_t>(asciiToLower(sb));
                excluded_or_included.set(lo);
                excluded_or_included.set(static_cast<uint8_t>(lo - ('a' - 'A')));
              }
            }
            has_prev_single = true;
            prev_single = sb;
          } else {
            excluded_or_included.orWith(tmp_mask);
            has_prev_single = false;
          }
        } else {
          ++pos_;
          uint8_t ub = static_cast<uint8_t>(c);
          if (ub < 0x80) {
            if (!negated) {
              setCharWithCase(excluded_or_included, ub, ci_);
            } else {
              excluded_or_included.set(ub);
              if (ci_ && ((ub >= 'a' && ub <= 'z') || (ub >= 'A' && ub <= 'Z'))) {
                uint8_t lo = static_cast<uint8_t>(asciiToLower(ub));
                excluded_or_included.set(lo);
                excluded_or_included.set(static_cast<uint8_t>(lo - ('a' - 'A')));
              }
            }
            has_prev_single = true;
            prev_single = ub;
          } else {
            excluded_or_included.setNonAscii();
            has_prev_single = false;
          }
        }
      }

      return false; // unclosed '['
    }

  private:
    std::string_view pat_;
    size_t pos_{0};
    bool ci_{false};
  };

private:
  size_t min_len_{0};
  ByteMask256 req_masks_[kMaxMasks];
  uint8_t mask_count_{0};
  std::string req_lit_;
  bool req_lit_ci_{false};
};

} // namespace Common
} // namespace Wge
