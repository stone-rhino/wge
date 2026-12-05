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
#include <cstdint>
#include <string_view>

#include "operator_base.h"

namespace Wge {
namespace Operator {
/**
 * Validates that the input string is well-formed UTF-8 per RFC 3629.
 * Matches (returns true) when INVALID UTF-8 encoding is detected (including overlong
 * sequences, UTF-16 surrogates U+D800..U+DFFF, code points > U+10FFFF, lone continuation
 * bytes, and truncated multi-byte tails), matching ModSecurity @validateUtf8Encoding.
 */
class ValidateUtf8Encoding final : public OperatorBase {
  DECLARE_OPERATOR_NAME(validateUtf8Encoding);

public:
  ValidateUtf8Encoding(std::string&& literal_value, bool is_not,
                       std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {}

  ValidateUtf8Encoding(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
                       std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  static bool isValidUtf8(std::string_view input) {
    const auto* data = reinterpret_cast<const uint8_t*>(input.data());
    const size_t len = input.size();
    size_t i = 0;

    while (i < len) {
      const uint8_t c0 = data[i];
      if (c0 <= 0x7F) {
        ++i;
        continue;
      }

      if (c0 >= 0xC2 && c0 <= 0xDF) {
        // 2-byte sequence: U+0080..U+07FF (0xC0..0xC1 are overlong and rejected).
        if (i + 1 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        if ((c1 & 0xC0) != 0x80) {
          return false;
        }
        i += 2;
      } else if (c0 == 0xE0) {
        // 3-byte sequence: U+0800..U+0FFF (c1 < 0xA0 is overlong).
        if (i + 2 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        const uint8_t c2 = data[i + 2];
        if (c1 < 0xA0 || c1 > 0xBF || (c2 & 0xC0) != 0x80) {
          return false;
        }
        i += 3;
      } else if ((c0 >= 0xE1 && c0 <= 0xEC) || (c0 >= 0xEE && c0 <= 0xEF)) {
        // 3-byte sequence: U+1000..U+CFFF, U+E000..U+FFFF.
        if (i + 2 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        const uint8_t c2 = data[i + 2];
        if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80) {
          return false;
        }
        i += 3;
      } else if (c0 == 0xED) {
        // 3-byte sequence: U+D000..U+D7FF (c1 >= 0xA0 encodes UTF-16 surrogates U+D800..U+DFFF).
        if (i + 2 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        const uint8_t c2 = data[i + 2];
        if (c1 < 0x80 || c1 > 0x9F || (c2 & 0xC0) != 0x80) {
          return false;
        }
        i += 3;
      } else if (c0 == 0xF0) {
        // 4-byte sequence: U+10000..U+3FFFF (c1 < 0x90 is overlong).
        if (i + 3 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        const uint8_t c2 = data[i + 2];
        const uint8_t c3 = data[i + 3];
        if (c1 < 0x90 || c1 > 0xBF || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) {
          return false;
        }
        i += 4;
      } else if (c0 >= 0xF1 && c0 <= 0xF3) {
        // 4-byte sequence: U+40000..U+FFFFF.
        if (i + 3 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        const uint8_t c2 = data[i + 2];
        const uint8_t c3 = data[i + 3];
        if ((c1 & 0xC0) != 0x80 || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) {
          return false;
        }
        i += 4;
      } else if (c0 == 0xF4) {
        // 4-byte sequence: U+100000..U+10FFFF (c1 > 0x8F exceeds U+10FFFF).
        if (i + 3 >= len) {
          return false;
        }
        const uint8_t c1 = data[i + 1];
        const uint8_t c2 = data[i + 2];
        const uint8_t c3 = data[i + 3];
        if (c1 < 0x80 || c1 > 0x8F || (c2 & 0xC0) != 0x80 || (c3 & 0xC0) != 0x80) {
          return false;
        }
        i += 4;
      } else {
        // 0x80..0xBF (lone continuation), 0xC0..0xC1 (overlong), 0xF5..0xFF (invalid).
        return false;
      }
    }

    return true;
  }

  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, "", results,
        [](Transaction&, std::string_view left_operand, std::string_view, Results& results, void*) {
          results.emplace_back(!isValidUtf8(left_operand));
        });
  }
};
} // namespace Operator
} // namespace Wge
