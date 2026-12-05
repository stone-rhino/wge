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
    int score = popcount();
    score += 4 * std::popcount(bits[1] & kLowerAlphaMask);
    score += 2 * std::popcount(bits[1] & kUpperAlphaMask);
    score += 2 * std::popcount(bits[0] & kDigitsMask);
    score += 2 * std::popcount(bits[0] & kCommonPunct0);
    return score;
  }

  static inline ByteMask256 compute(std::string_view s) {
    ByteMask256 m;
    const uint8_t* p = reinterpret_cast<const uint8_t*>(s.data());
    const size_t n = s.size();
    for (size_t i = 0; i < n; ++i) {
      uint8_t b = p[i];
      m.bits[b >> 6] |= (1ULL << (b & 63));
    }
    return m;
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
      // Replace the least selective existing mask if the new one is strictly better.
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
    for (size_t i = 0; i <= limit; ++i) {
      if (asciiToLower(static_cast<unsigned char>(h[i])) == first) {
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
        // Merge exact literals if compatible case-sensitivity (or one side has no ASCII alpha).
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
        // Every combination (a.masks[i] | b.masks[j]) is a sound necessary clause for (A | B).
        ByteMask256 best;
        int best_score = 1000000;
        for (uint8_t i = 0; i < a.mask_count; ++i) {
          for (uint8_t j = 0; j < b.mask_count; ++j) {
            ByteMask256 u = a.masks[i];
            u.orWith(b.masks[j]);
            int sc = u.selectivityScore();
            if (sc < best_score) {
              best_score = sc;
              best = u;
            }
          }
        }
        res.addMask(best);
      }

      // Preserve identical required literal if both branches require the exact same literal.
      if (!a.req_lit.empty() && !b.req_lit.empty()) {
        if (a.req_lit == b.req_lit && a.req_lit_ci == b.req_lit_ci) {
          res.req_lit = a.req_lit;
          res.req_lit_ci = a.req_lit_ci;
        } else if (a.is_exact && b.is_exact && a.exact_ci == b.exact_ci) {
          // Common prefix of two exact branches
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

      // Check for quantifier (*, +, ?, {n}, {n,}, {n,m})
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
            while (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '9') {
              ++pos_;
            }
            if (pos_ < pat_.size() && pat_[pos_] == '}') {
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
          // Not a valid quantifier — rewind and let next iteration handle '{' safely by bailing.
          pos_ = save;
          return false;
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
        // Unexpected quantifier without atom
        return false;
      }

      // Plain literal byte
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
        if (next == ':') {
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
          // Comment (?#...)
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
          // Named group (?P<name>...)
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
          // Flag modifier (?flags) or (?flags:...)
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
              // Applies to remainder of enclosing group!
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
              // Unknown/unsupported flag (e.g. 'x') -> bail out safely.
              return false;
            }
          }
          return false;
        }
        // Lookarounds (?=...), (?!...), (?<=...), (?<!...), atomic, conditional, etc. -> bail out.
        return false;
      }

      // Normal capturing group (...)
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
        return makeLiteralAtom(out, b);
      }
      case '0': {
        if (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '7') {
          return false; // octal sequence -> conservative bail out
        }
        return makeLiteralAtom(out, 0);
      }
      default: {
        // Only treat ASCII punctuation / non-alphanumeric escapes as literals.
        // Letters/digits like \1..\9, \p, \P, \v, \h, \R, \Q, \u, \c bail out safely.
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
      case 'x': {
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
      case '0': {
        if (pos_ < pat_.size() && pat_[pos_] >= '0' && pat_[pos_] <= '7') {
          return false;
        }
        is_single_ascii = true;
        single_byte = 0;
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
            // For [^...], conservatively keep all non-ASCII bits set and clear only known excluded
            // ASCII bytes.
            final_mask.setAll();
            final_mask.bits[0] &= ~excluded_or_included.bits[0];
            final_mask.bits[1] &= ~excluded_or_included.bits[1];
            final_mask.setNonAscii();
          }
          out.addMask(final_mask);
          return true;
        }
        first = false;

        // Bail out safely on POSIX classes [:...:] or nested classes
        if (c == '[' && pos_ + 1 < pat_.size() &&
            (pat_[pos_ + 1] == ':' || pat_[pos_ + 1] == '.' || pat_[pos_ + 1] == '=')) {
          return false;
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
            // Range ending at non-ASCII byte (e.g., \x00-\xff)
            if (!negated) {
              for (int ch = prev_single; ch < 0x80; ++ch) {
                setCharWithCase(excluded_or_included, static_cast<uint8_t>(ch), ci_);
              }
              excluded_or_included.setNonAscii();
            } else {
              // Negated range into non-ASCII: conservatively bail out.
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
                // In negated class under (?i), both cases of an ASCII letter are excluded.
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
