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

#include <bitset>
#include <charconv>

#include "operator_base.h"

namespace Wge {
namespace Operator {
class ValidateByteRange final : public OperatorBase {
  DECLARE_OPERATOR_NAME(validateByteRange);

public:
  ValidateByteRange(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    // Split the literal value into tokens.
    std::vector<std::string_view> tokens = Common::SplitTokens(literal_value_, ',');

    // Fill the byte range.
    for (auto& token : tokens) {
      auto trimSpaces = [](std::string_view sv) {
        while (!sv.empty() && sv.front() == ' ') {
          sv.remove_prefix(1);
        }
        while (!sv.empty() && sv.back() == ' ') {
          sv.remove_suffix(1);
        }
        return sv;
      };
      token = trimSpaces(token);
      if (token.empty()) {
        continue;
      }

      auto pos = token.find('-');
      if (pos != std::string_view::npos) {
        std::string_view start = trimSpaces(token.substr(0, pos));
        std::string_view end = trimSpaces(token.substr(pos + 1));
        uint32_t start_value = 0, end_value = 0;
        auto [p1, ec1] = std::from_chars(start.data(), start.data() + start.size(), start_value);
        auto [p2, ec2] = std::from_chars(end.data(), end.data() + end.size(), end_value);
        if (ec1 == std::errc{} && p1 == start.data() + start.size() && ec2 == std::errc{} &&
            p2 == end.data() + end.size() && start_value <= end_value &&
            end_value < byte_range_.size()) {
          for (uint32_t i = start_value; i <= end_value; ++i) {
            byte_range_.set(i);
          }
        }
      } else {
        uint32_t value = 0;
        auto [p1, ec1] = std::from_chars(token.data(), token.data() + token.size(), value);
        if (ec1 == std::errc{} && p1 == token.data() + token.size() && value < byte_range_.size()) {
          byte_range_.set(value);
        }
      }
    }
  }

  ValidateByteRange(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
                    std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {
    // Not supported
    UNREACHABLE();
  }

public:
  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, "", results,
        [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const ValidateByteRange* obj = reinterpret_cast<const ValidateByteRange*>(user_data);
          for (auto& c : left_operand) {
            if (!obj->byte_range_.test(static_cast<uint8_t>(c))) {
              results.emplace_back(true);
              return;
            }
          }

          results.emplace_back(false);
        },
        const_cast<ValidateByteRange*>(this));
  }

private:
  std::bitset<256> byte_range_;
};
} // namespace Operator
} // namespace Wge