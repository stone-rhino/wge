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
 * Detects Brazilian CPF numbers matching an optional regex pattern (or standard 11-digit /
 * formatted ddd.ddd.ddd-dd candidates) and validates both modulo-11 check digits.
 */
class VerifyCPF final : public OperatorBase {
  DECLARE_OPERATOR_NAME(verifyCPF);

public:
  VerifyCPF(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    if (!literal_value_.empty()) {
      scanner_ = std::make_unique<Common::Pcre::Scanner>(literal_value_, false, false);
    }
  }

  VerifyCPF(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
            std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  static inline bool isAsciiDigit(char c) {
    return static_cast<unsigned char>(c) >= '0' && static_cast<unsigned char>(c) <= '9';
  }

  static bool isValidCpf(std::string_view candidate) {
    std::array<int, 11> d{};
    size_t count = 0;
    for (char ch : candidate) {
      if (isAsciiDigit(ch)) {
        if (count >= 11) {
          return false;
        }
        d[count++] = ch - '0';
      }
    }
    if (count != 11) {
      return false;
    }

    // Reject all-identical-digit sequences (00000000000 .. 99999999999).
    bool all_same = true;
    for (size_t i = 1; i < 11; ++i) {
      if (d[i] != d[0]) {
        all_same = false;
        break;
      }
    }
    if (all_same) {
      return false;
    }

    int sum1 = 0;
    for (size_t i = 0; i < 9; ++i) {
      sum1 += d[i] * static_cast<int>(10 - i);
    }
    int check1 = (sum1 * 10) % 11;
    if (check1 == 10) {
      check1 = 0;
    }
    if (check1 != d[9]) {
      return false;
    }

    int sum2 = 0;
    for (size_t i = 0; i < 10; ++i) {
      sum2 += d[i] * static_cast<int>(11 - i);
    }
    int check2 = (sum2 * 10) % 11;
    if (check2 == 10) {
      check2 = 0;
    }
    return check2 == d[10];
  }

  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction&, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const auto* obj = reinterpret_cast<const VerifyCPF*>(user_data);
          if (left_operand.size() < 11) {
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
                if (isValidCpf(candidate)) {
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
              } else if ((c == '.' || c == '-' || c == ' ') && !prev_sep && i + 1 < n &&
                         isAsciiDigit(left_operand[i + 1])) {
                prev_sep = true;
                ++i;
              } else {
                break;
              }
            }
            if (digit_count == 11 && hasDigitBoundary(start, end)) {
              std::string_view candidate = left_operand.substr(start, end - start);
              if (isValidCpf(candidate)) {
                results.emplace_back(true, candidate);
                return;
              }
            }
          }

          results.emplace_back(false);
        },
        const_cast<VerifyCPF*>(this));
  }

private:
  std::unique_ptr<Common::Pcre::Scanner> scanner_;
};
} // namespace Operator
} // namespace Wge
