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

#include <cstddef>
#include <memory>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include "operator_base.h"

#include "../common/pcre/scanner.h"

namespace Wge {
namespace Operator {
/**
 * Regex substitution operator supporting ModSecurity s/pattern/replacement/[flags] syntax
 * (with arbitrary non-alphanumeric delimiter, 'i' case-insensitive, and 'g' global flags).
 * On match, returns true with the substituted string interned on the transaction as capture.
 */
class Rsub final : public OperatorBase {
  DECLARE_OPERATOR_NAME(rsub);

public:
  struct ParsedSpec {
    std::string pattern_;
    std::string replacement_;
    bool case_less_{false};
    bool global_{false};
    bool valid_{false};
  };

public:
  Rsub(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    spec_ = parseSpec(literal_value_);
    if (spec_.valid_ && !spec_.pattern_.empty()) {
      scanner_ = std::make_unique<Common::Pcre::Scanner>(spec_.pattern_, spec_.case_less_, false);
    }
  }

  Rsub(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  static ParsedSpec parseSpec(std::string_view expr) {
    ParsedSpec spec;
    if (expr.size() < 4 || expr[0] != 's') {
      return spec;
    }

    const char delim = expr[1];
    size_t i = 2;
    auto readSegment = [&](std::string& out) -> bool {
      while (i < expr.size()) {
        if (expr[i] == '\\' && i + 1 < expr.size() && expr[i + 1] == delim) {
          out.push_back(delim);
          i += 2;
          continue;
        }
        if (expr[i] == delim) {
          ++i;
          return true;
        }
        out.push_back(expr[i]);
        ++i;
      }
      return false;
    };

    if (!readSegment(spec.pattern_)) {
      return spec;
    }
    if (!readSegment(spec.replacement_)) {
      return spec;
    }

    while (i < expr.size()) {
      switch (expr[i]) {
      case 'i':
        spec.case_less_ = true;
        break;
      case 'g':
        spec.global_ = true;
        break;
      case 'd':
        break;
      default:
        break;
      }
      ++i;
    }

    spec.valid_ = !spec.pattern_.empty();
    return spec;
  }

  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction& tx, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const auto* obj = reinterpret_cast<const Rsub*>(user_data);
          ParsedSpec dynamic_spec;
          std::unique_ptr<Common::Pcre::Scanner> temp_scanner;
          const ParsedSpec* active_spec = &obj->spec_;
          const Common::Pcre::Scanner* active_scanner = obj->scanner_.get();

          if (obj->macro_) {
            dynamic_spec = parseSpec(right_operand);
            if (!dynamic_spec.valid_) {
              results.emplace_back(false);
              return;
            }
            temp_scanner = std::make_unique<Common::Pcre::Scanner>(
                dynamic_spec.pattern_, dynamic_spec.case_less_, false);
            active_spec = &dynamic_spec;
            active_scanner = temp_scanner.get();
          }

          if (!active_spec->valid_ || !active_scanner) {
            results.emplace_back(false);
            return;
          }

          std::vector<std::pair<size_t, size_t>> matches;
          if (active_spec->global_) {
            active_scanner->matchGlobal(left_operand, matches);
          } else {
            active_scanner->match(left_operand, matches);
            if (matches.size() > 1) {
              matches.resize(1);
            }
          }

          if (matches.empty()) {
            results.emplace_back(false);
            return;
          }

          // Bound output expansion against pathological global substitution bombs.
          constexpr size_t kMaxOutputBytes = 4 * 1024 * 1024;
          std::string output;
          output.reserve(left_operand.size());
          size_t cursor = 0;
          for (const auto& [start, end] : matches) {
            if (start < cursor || end < start || end > left_operand.size()) {
              continue;
            }
            const size_t prefix_len = start - cursor;
            if (output.size() + prefix_len + active_spec->replacement_.size() > kMaxOutputBytes) {
              break;
            }
            output.append(left_operand.data() + cursor, prefix_len);
            output.append(active_spec->replacement_);
            cursor = end;
          }
          if (cursor < left_operand.size()) {
            const size_t tail_len = left_operand.size() - cursor;
            if (output.size() + tail_len <= kMaxOutputBytes) {
              output.append(left_operand.data() + cursor, tail_len);
            } else if (output.size() < kMaxOutputBytes) {
              output.append(left_operand.data() + cursor, kMaxOutputBytes - output.size());
            }
          }

          std::string_view interned = tx.internString(std::move(output));
          results.emplace_back(true, interned);
        },
        const_cast<Rsub*>(this));
  }

private:
  ParsedSpec spec_;
  std::unique_ptr<Common::Pcre::Scanner> scanner_;
};
} // namespace Operator
} // namespace Wge
