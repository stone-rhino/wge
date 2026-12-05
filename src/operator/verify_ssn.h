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

#include <array>
#include <cstddef>
#include <memory>
#include <string_view>
#include <utility>
#include <vector>

#include "operator_base.h"

#include "../common/pcre/scanner.h"

namespace Wge {
namespace Operator {
/**
 * Detects US Social Security Numbers matching an optional regex pattern (or standard 9-digit /
 * AAA-GG-SSSS candidates) and validates SSA area/group/serial rules.
 */
class VerifySSN final : public OperatorBase {
  DECLARE_OPERATOR_NAME(verifySSN);

public:
  VerifySSN(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    if (!literal_value_.empty()) {
      scanner_ = std::make_unique<Common::Pcre::Scanner>(literal_value_, false, false);
    }
  }

  VerifySSN(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
            std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  static inline bool isAsciiDigit(char c) {
    return static_cast<unsigned char>(c) >= '0' && static_cast<unsigned char>(c) <= '9';
  }

  static bool isValidSsn(std::string_view candidate) {
    std::array<int, 9> d{};
    size_t count = 0;
    for (char ch : candidate) {
      if (isAsciiDigit(ch)) {
        if (count >= 9) {
          return false;
        }
        d[count++] = ch - '0';
      }
    }
    if (count != 9) {
      return false;
    }

    const int area = d[0] * 100 + d[1] * 10 + d[2];
    const int group = d[3] * 10 + d[4];
    const int serial = d[5] * 1000 + d[6] * 100 + d[7] * 10 + d[8];

    if (area == 0 || area == 666 || area >= 900) {
      return false;
    }
    if (group == 0 || serial == 0) {
      return false;
    }
    // Reject SSA-documented invalid advertising/Woolworth numbers.
    if ((area == 78 && group == 5 && serial == 1120) ||
        (area == 219 && group == 9 && serial == 9999)) {
      return false;
    }
    return true;
  }

  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction&, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const auto* obj = reinterpret_cast<const VerifySSN*>(user_data);
          if (left_operand.size() < 9) {
            results.emplace_back(false);
            return;
          }

          auto hasDigitBoundary = [&](size_t start, size_t end) {
            if (start > 0 && isAsciiDigit(left_operand[start - 1])) {
              return false;
            }
            if (end < left_operand.size() && isAsciiDigit(left_operand[end])) {
              return false;
            }
            return true;
          };

          if (obj->scanner_ || (obj->macro_ && !right_operand.empty())) {
            std::unique_ptr<Common::Pcre::Scanner> temp_scanner;
            const Common::Pcre::Scanner* active_scanner = obj->scanner_.get();
            if (!active_scanner) {
              temp_scanner = std::make_unique<Common::Pcre::Scanner>(right_operand, false, false);
              active_scanner = temp_scanner.get();
            }

            std::vector<std::pair<size_t, size_t>> matches;
            active_scanner->matchGlobal(left_operand, matches);
            for (const auto& [start, end] : matches) {
              if (end > start && end <= left_operand.size() && hasDigitBoundary(start, end)) {
                std::string_view candidate = left_operand.substr(start, end - start);
                if (isValidSsn(candidate)) {
                  results.emplace_back(true, candidate);
                  return;
                }
              }
            }
            results.emplace_back(false);
            return;
          }

          const size_t n = left_operand.size();
          size_t i = 0;
          while (i < n) {
            if (!isAsciiDigit(left_operand[i])) {
              ++i;
              continue;
            }
            size_t start = i;
            size_t end = i;
            size_t digit_count = 0;
            bool prev_sep = false;
            while (i < n) {
              char c = left_operand[i];
              if (isAsciiDigit(c)) {
                ++digit_count;
                end = i + 1;
                prev_sep = false;
                ++i;
              } else if ((c == '-' || c == ' ') && !prev_sep && i + 1 < n &&
                         isAsciiDigit(left_operand[i + 1])) {
                prev_sep = true;
                ++i;
              } else {
                break;
              }
            }
            if (digit_count == 9 && hasDigitBoundary(start, end)) {
              std::string_view candidate = left_operand.substr(start, end - start);
              if (isValidSsn(candidate)) {
                results.emplace_back(true, candidate);
                return;
              }
            }
          }

          results.emplace_back(false);
        },
        const_cast<VerifySSN*>(this));
  }

private:
  std::unique_ptr<Common::Pcre::Scanner> scanner_;
};
} // namespace Operator
} // namespace Wge
