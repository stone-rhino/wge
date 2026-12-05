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
#include <charconv>
#include <cstdint>
#include <format>
#include <string>
#include <string_view>

#include "operator_base.h"

#include "../common/semantic_scorer.h"

namespace Wge {
namespace Operator {
/**
 * First-class SecLang++ operator (`@semanticScore "<category>:<threshold>"`) powered by
 * Common::SemanticScorer (with AutoCanonicalize).
 * Categories: any (default), sqli, xss, cmdi, lfi. Default threshold: 70 (range 0..100).
 * Matches when the target category score >= threshold and emits an explainable capture string
 * ("<category>:<score>:0x<signals_mask>") on match.
 */
class SemanticScore final : public OperatorBase {
  DECLARE_OPERATOR_NAME(semanticScore);

public:
  enum class TargetCategory : uint8_t {
    Any = 0,
    Sqli = 1,
    Xss = 2,
    CmdInjection = 3,
    PathTraversal = 4,
  };

  struct ParsedSpec {
    TargetCategory target_{TargetCategory::Any};
    uint8_t threshold_{70};
    bool valid_{true};
  };

public:
  SemanticScore(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    spec_ = parseSpec(literal_value_);
  }

  SemanticScore(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
                std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  static ParsedSpec parseSpec(std::string_view raw) {
    ParsedSpec spec;
    auto trim = [](std::string_view sv) {
      while (!sv.empty() &&
             (sv.front() == ' ' || sv.front() == '\t' || sv.front() == '"' || sv.front() == '\'')) {
        sv.remove_prefix(1);
      }
      while (!sv.empty() &&
             (sv.back() == ' ' || sv.back() == '\t' || sv.back() == '"' || sv.back() == '\'')) {
        sv.remove_suffix(1);
      }
      // Handle escaped quotes \"...\" inside SecRule operator strings.
      if (sv.size() >= 2 && sv.front() == '\\' && sv[1] == '"') {
        sv.remove_prefix(2);
      }
      if (sv.size() >= 2 && sv[sv.size() - 2] == '\\' && sv.back() == '"') {
        sv.remove_suffix(2);
      }
      return sv;
    };

    std::string_view s = trim(raw);
    if (s.empty()) {
      return spec;
    }

    auto parseThreshold = [](std::string_view num_sv, uint8_t& out_threshold) -> bool {
      if (num_sv.empty()) {
        return false;
      }
      uint32_t val = 0;
      auto [ptr, ec] = std::from_chars(num_sv.data(), num_sv.data() + num_sv.size(), val);
      if (ec != std::errc{} || ptr != num_sv.data() + num_sv.size()) {
        return false;
      }
      out_threshold = val > 100u ? 100u : static_cast<uint8_t>(val);
      return true;
    };

    auto toLower = [](std::string_view sv) {
      std::string out;
      out.reserve(sv.size());
      for (char c : sv) {
        const unsigned char u = static_cast<unsigned char>(c);
        out.push_back((u >= 'A' && u <= 'Z') ? static_cast<char>(u + ('a' - 'A')) : c);
      }
      return out;
    };

    std::string_view cat_part = s;
    std::string_view thresh_part;
    const auto colon = s.find(':');
    if (colon != std::string_view::npos) {
      cat_part = trim(s.substr(0, colon));
      thresh_part = trim(s.substr(colon + 1));
    }

    // Bare numeric threshold like "@semanticScore 80" implies category "any".
    if (colon == std::string_view::npos) {
      uint8_t numeric_threshold = 0;
      if (parseThreshold(cat_part, numeric_threshold)) {
        spec.target_ = TargetCategory::Any;
        spec.threshold_ = numeric_threshold;
        spec.valid_ = true;
        return spec;
      }
    }

    const std::string cat = toLower(cat_part);
    if (cat.empty() || cat == "any" || cat == "all") {
      spec.target_ = TargetCategory::Any;
    } else if (cat == "sqli") {
      spec.target_ = TargetCategory::Sqli;
    } else if (cat == "xss") {
      spec.target_ = TargetCategory::Xss;
    } else if (cat == "cmdi" || cat == "cmd" || cat == "rce") {
      spec.target_ = TargetCategory::CmdInjection;
    } else if (cat == "lfi" || cat == "path" || cat == "pathtraversal") {
      spec.target_ = TargetCategory::PathTraversal;
    } else {
      spec.valid_ = false;
      return spec;
    }

    if (colon != std::string_view::npos && !thresh_part.empty()) {
      if (!parseThreshold(thresh_part, spec.threshold_)) {
        spec.valid_ = false;
        return spec;
      }
    }

    spec.valid_ = true;
    return spec;
  }

  static constexpr std::string_view categoryName(Common::ThreatCategory cat) noexcept {
    switch (cat) {
    case Common::ThreatCategory::Sqli:
      return "sqli";
    case Common::ThreatCategory::Xss:
      return "xss";
    case Common::ThreatCategory::CmdInjection:
      return "cmdi";
    case Common::ThreatCategory::PathTraversal:
      return "lfi";
    case Common::ThreatCategory::None:
    default:
      return "none";
    }
  }

  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction& tx, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const auto* obj = reinterpret_cast<const SemanticScore*>(user_data);
          ParsedSpec active_spec = obj->macro_ ? parseSpec(right_operand) : obj->spec_;
          if (!active_spec.valid_ || left_operand.empty()) {
            results.emplace_back(false);
            return;
          }

          const Common::SemanticResult res = Common::SemanticScorer::score(left_operand);
          uint8_t score = 0;
          uint32_t signals_mask = 0;
          Common::ThreatCategory matched_cat = Common::ThreatCategory::None;

          switch (active_spec.target_) {
          case TargetCategory::Any:
            score = res.max_score;
            matched_cat = res.top_category;
            switch (matched_cat) {
            case Common::ThreatCategory::Sqli:
              signals_mask = res.sqli.signals_mask;
              break;
            case Common::ThreatCategory::Xss:
              signals_mask = res.xss.signals_mask;
              break;
            case Common::ThreatCategory::CmdInjection:
              signals_mask = res.cmd_injection.signals_mask;
              break;
            case Common::ThreatCategory::PathTraversal:
              signals_mask = res.path_traversal.signals_mask;
              break;
            case Common::ThreatCategory::None:
            default:
              signals_mask = 0;
              break;
            }
            break;
          case TargetCategory::Sqli:
            score = res.sqli.score;
            signals_mask = res.sqli.signals_mask;
            matched_cat = Common::ThreatCategory::Sqli;
            break;
          case TargetCategory::Xss:
            score = res.xss.score;
            signals_mask = res.xss.signals_mask;
            matched_cat = Common::ThreatCategory::Xss;
            break;
          case TargetCategory::CmdInjection:
            score = res.cmd_injection.score;
            signals_mask = res.cmd_injection.signals_mask;
            matched_cat = Common::ThreatCategory::CmdInjection;
            break;
          case TargetCategory::PathTraversal:
            score = res.path_traversal.score;
            signals_mask = res.path_traversal.signals_mask;
            matched_cat = Common::ThreatCategory::PathTraversal;
            break;
          }

          if (score >= active_spec.threshold_) {
            std::string capture =
                std::format("{}:{}:0x{:x}", categoryName(matched_cat), score, signals_mask);
            std::string_view interned = tx.internString(std::move(capture));
            results.emplace_back(true, interned);
          } else {
            results.emplace_back(false);
          }
        },
        const_cast<SemanticScore*>(this));
  }

  const ParsedSpec& spec() const noexcept { return spec_; }

private:
  ParsedSpec spec_;
};
} // namespace Operator
} // namespace Wge
