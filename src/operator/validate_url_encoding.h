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

#include <cctype>

#include "operator_base.h"

namespace Wge {
namespace Operator {
/**
 * Validates the URL-encoded characters in the provided input string.
 */
class ValidateUrlEncoding final : public OperatorBase {
  DECLARE_OPERATOR_NAME(validateUrlEncoding);

public:
  ValidateUrlEncoding(std::string&& literal_value, bool is_not,
                      std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {}

  ValidateUrlEncoding(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
                      std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, "", results,
        [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
           Results& results, void*) {
          // Check that after percent character must be two hexadecimal characters.
          size_t len = left_operand.size();
          for (size_t i = 0; i < len; ++i) {
            if (left_operand[i] == '%') {

              // If there are less than two characters after '%', it is not a valid URL encoding
              // (for example, it ends with "%2" or "%") and is considered illegal.
              if (i + 2 >= len) {
                results.emplace_back(true);
                return;
              }

              if (!std::isxdigit(static_cast<unsigned char>(left_operand[i + 1])) ||
                  !std::isxdigit(static_cast<unsigned char>(left_operand[i + 2]))) {
                results.emplace_back(true);
                return;
              }

              i += 2;
            }
          }

          results.emplace_back(false);
        });
  }
};
} // namespace Operator
} // namespace Wge