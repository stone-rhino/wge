/**
 * Copyright (c) 2024-2025 Stone Rhino and contributors.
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

#include <functional>
#include <memory>
#include <string>
#include <variant>

#include "operator_base.h"

#include "../common/assert.h"
#include "../common/literal_match/scanner.h"
#include "../common/lru_cache.hpp"
#include "../common/pcre/scanner.h"
#include "../common/re2/scanner.h"
#include "../engine.h"
#include "../transaction.h"

namespace Wge {
namespace Operator {
struct RxMacroCacheKey {
  std::string pattern_;
  bool capture_{false};

  bool operator==(const RxMacroCacheKey& other) const {
    return capture_ == other.capture_ && pattern_ == other.pattern_;
  }
};
} // namespace Operator
} // namespace Wge

namespace std {
template <> struct hash<Wge::Operator::RxMacroCacheKey> {
  size_t operator()(const Wge::Operator::RxMacroCacheKey& key) const noexcept {
    size_t h = std::hash<std::string>{}(key.pattern_);
    return h ^ (static_cast<size_t>(key.capture_) + 0x9e3779b97f4a7c15ULL + (h << 6) + (h >> 2));
  }
};
} // namespace std

namespace Wge {
namespace Operator {
/**
 * Performs a regular expression match of the pattern provided as parameter. This is the default
 * operator; the rules that do not explicitly specify an operator default to @rx.
 */
class Rx final : public OperatorBase {
  DECLARE_OPERATOR_NAME(rx);

public:
  using Scanner =
      std::variant<std::unique_ptr<Common::Re2::Scanner>, std::unique_ptr<Common::Pcre::Scanner>,
                   std::unique_ptr<Common::LiteralMatch::Scanner>>;

public:
  Rx(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not), scanner_(createScanner(literalValue())) {}

  Rx(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    if (!macro_)
      [[likely]] {
        if (std::holds_alternative<std::string_view>(operand))
          [[likely]] { evaluateWithScanner(t, std::get<std::string_view>(operand), scanner_, results); }
        else {
          results.emplace_back(false);
        }
        return;
      }

    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const Rx* obj = reinterpret_cast<const Rx*>(user_data);
          std::shared_ptr<Scanner> macro_scanner;
          RxMacroCacheKey cache_key{std::string(right_operand), obj->capture_};
          macro_scanner_cache_.access(
              cache_key, [&](std::shared_ptr<Scanner>& cached) { macro_scanner = cached; },
              [&]() { return std::make_shared<Scanner>(obj->createScanner(right_operand)); });
          obj->evaluateWithScanner(t, left_operand, *macro_scanner, results);
        },
        const_cast<Rx*>(this));
  }

  /**
   * Direct non-virtual fast path for non-macro, non-capturing @rx evaluation from Rule::evaluate.
   */
  inline bool matchNoCapture(Transaction& t, std::string_view left_operand) const {
    assert(!macro_ && !capture_);
    switch (scanner_.index()) {
    case 0: {
      const auto& re2 = *std::get<0>(scanner_);
      if (re2.hasPrefilter()) {
        if (left_operand.size() < re2.minLen()) {
          return false;
        }
        const Common::ByteMask256* mask =
            re2.needsByteMask() ? &t.getByteMask(left_operand) : nullptr;
        if (!re2.prefilter().mightMatch(left_operand, mask)) {
          return false;
        }
      }
      return re2.match(left_operand);
    }
    case 1: {
      auto& pcre = std::get<1>(scanner_);
      if (pcre->hasPrefilter()) {
        if (left_operand.size() < pcre->minLen()) {
          return false;
        }
        const Common::ByteMask256* mask =
            pcre->needsByteMask() ? &t.getByteMask(left_operand) : nullptr;
        if (!pcre->prefilter().mightMatch(left_operand, mask)) {
          return false;
        }
      }
      if (!match_limit_ready_ && t.getEngine().config().pcre_match_limit_)
        [[unlikely]] { pcre->setMatchLimit(t.getEngine().config().pcre_match_limit_); }
      return pcre->match(left_operand);
    }
    case 2:
      return std::get<2>(scanner_)->match(left_operand);
    default:
      UNREACHABLE();
      return false;
    }
  }

  /**
   * Pre-initialize PCRE2 match_limit once during Engine::initRules() to avoid per-evaluation
   * atomic acquire loads on the hot path.
   */
  void initMatchLimit(uint32_t match_limit) {
    if (match_limit > 0 && !macro_ && scanner_.index() == 1 && std::get<1>(scanner_)) {
      std::get<1>(scanner_)->setMatchLimit(match_limit);
      match_limit_ready_ = true;
    }
  }

private:
  inline void evaluateWithScanner(Transaction& t, std::string_view left_operand,
                                  const Scanner& scanner, Results& results) const {
    if (!capture_)
      [[likely]] {
        bool matched = false;
        switch (scanner.index()) {
        case 0: {
          const auto& re2 = *std::get<0>(scanner);
          if (re2.hasPrefilter()) {
            if (left_operand.size() < re2.minLen()) {
              break;
            }
            const Common::ByteMask256* mask =
                re2.needsByteMask() ? &t.getByteMask(left_operand) : nullptr;
            if (!re2.prefilter().mightMatch(left_operand, mask)) {
              break;
            }
          }
          matched = re2.match(left_operand);
        } break;
        case 1: {
          auto& pcre = std::get<1>(scanner);
          if (pcre->hasPrefilter()) {
            if (left_operand.size() < pcre->minLen()) {
              break;
            }
            const Common::ByteMask256* mask =
                pcre->needsByteMask() ? &t.getByteMask(left_operand) : nullptr;
            if (!pcre->prefilter().mightMatch(left_operand, mask)) {
              break;
            }
          }
          if (!match_limit_ready_ && t.getEngine().config().pcre_match_limit_)
            [[unlikely]] { pcre->setMatchLimit(t.getEngine().config().pcre_match_limit_); }
          matched = pcre->match(left_operand);
        } break;
        case 2:
          matched = std::get<2>(scanner)->match(left_operand);
          break;
        default:
          UNREACHABLE();
          break;
        }
        results.emplace_back(matched);
        return;
      }

    auto& result = t.getRxMatchScratch();
    result.clear();
    switch (scanner.index()) {
    case 0: {
      const auto& re2 = *std::get<0>(scanner);
      if (re2.hasPrefilter()) {
        if (left_operand.size() < re2.minLen()) {
          break;
        }
        const Common::ByteMask256* mask =
            re2.needsByteMask() ? &t.getByteMask(left_operand) : nullptr;
        if (!re2.prefilter().mightMatch(left_operand, mask)) {
          break;
        }
      }
      re2.match(left_operand, result);
    } break;
    case 1: {
      auto& pcre = std::get<1>(scanner);
      if (pcre->hasPrefilter()) {
        if (left_operand.size() < pcre->minLen()) {
          break;
        }
        const Common::ByteMask256* mask =
            pcre->needsByteMask() ? &t.getByteMask(left_operand) : nullptr;
        if (!pcre->prefilter().mightMatch(left_operand, mask)) {
          break;
        }
      }
      if (!match_limit_ready_ && t.getEngine().config().pcre_match_limit_)
        [[unlikely]] { pcre->setMatchLimit(t.getEngine().config().pcre_match_limit_); }
      pcre->match(left_operand, result);
    } break;
    case 2:
      std::get<2>(scanner)->match(left_operand, result);
      break;
    default:
      UNREACHABLE();
      break;
    }

    if (!result.empty())
      [[unlikely]] {
        for (const auto& [from, to] : result) {
          if (from <= to && to <= left_operand.size()) {
            results.emplace_back(true, std::string_view{left_operand.data() + from, to - from});
          } else {
            results.emplace_back(true, std::string_view{});
          }
        }
      }
    else {
      results.emplace_back(false);
    }
  }

public:
  /**
   * Set whether to capture the matched string.
   * @param capture true to capture, false not to capture.
   */
  void capture(bool capture) {
    ASSERT_IS_MAIN_THREAD();

    if (capture != capture_) {
      capture_ = capture;
      if (!macro_) {
        scanner_ = createScanner(literalValue());
      }
    }
  }

  /**
   * Get whether to capture the matched string.
   * @return true to capture, false not to capture.
   */
  bool capture() const { return capture_; }

  /**
   * Access the compile-time regex prefilter for RE2/PCRE2 scanners, or nullptr for literal/macro.
   */
  const Common::RegexPrefilter* prefilter() const {
    if (macro_) {
      return nullptr;
    }
    if (scanner_.index() == 0 && std::get<0>(scanner_)) {
      return &std::get<0>(scanner_)->prefilter();
    }
    if (scanner_.index() == 1 && std::get<1>(scanner_)) {
      return &std::get<1>(scanner_)->prefilter();
    }
    return nullptr;
  }

  bool isLiteralScanner() const { return !macro_ && scanner_.index() == 2; }

private:
  Scanner createScanner(std::string_view pattern) const {
    Scanner scanner;
    if (Common::LiteralMatch::Scanner::isLiteralPattern(pattern)) {
      scanner = std::make_unique<Common::LiteralMatch::Scanner>(pattern, false);
    } else {
      auto re2 = std::make_unique<Common::Re2::Scanner>(pattern, false, capture_);
      if (re2->ok()) {
        scanner = std::move(re2);
      } else {
        WGE_LOG_WARN("Failed to compile RE2 pattern '{}': {}. Use PCRE instead.", pattern,
                     re2->error());
        scanner = std::make_unique<Common::Pcre::Scanner>(pattern, false, capture_);
      }
    }
    return scanner;
  }

private:
  bool capture_{false};
  bool match_limit_ready_{false};
  Scanner scanner_;
  static Common::LruCache<RxMacroCacheKey, std::shared_ptr<Scanner>, 1021> macro_scanner_cache_;
};
} // namespace Operator
} // namespace Wge