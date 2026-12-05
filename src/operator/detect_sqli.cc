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
#include "detect_sqli.h"

#include <libinjection.h>

#include "../common/evaluate_result.h"
#include "../common/regex_prefilter.h"
#include "../transaction.h"

namespace Wge {
namespace Operator {
void DetectSqli::evaluate(Transaction& t, const Common::Variant& operand, Results& results) const {
  performComparison<std::string_view, std::string_view>(
      t, operand, "", results,
      [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
         Results& results, void*) {
        // Sound necessary condition proven from libinjection_sqli.c + libinjection_sqli_data.h:
        // - Only 1-token fingerprint is 'X' (TYPE_EVIL, requiring '/*'); all others need >= 2
        //   tokens (and thus >= 2 bytes).
        // - Pure [0-9]+ parses as a single TYPE_NUMBER token.
        // - [A-Za-z_][A-Za-z0-9_]* parses as a single parse_word token (none of [A-Za-z0-9_] are
        //   word delimiters, '.', '`', '\'', or '&').
        if (left_operand.size() < 2)
          [[unlikely]] {
            results.emplace_back(false);
            return;
          }
        const Common::ByteMask256& mask = t.getByteMask(left_operand);
        constexpr uint64_t kDigits0 = 0x03FF000000000000ULL;     // '0'-'9'
        constexpr uint64_t kAlphaUnder1 = 0x07FFFFFE87FFFFFEULL; // 'A'-'Z', '_', 'a'-'z'
        if ((mask.bits[2] | mask.bits[3]) == 0 && (mask.bits[0] & ~kDigits0) == 0 &&
            (mask.bits[1] & ~kAlphaUnder1) == 0) {
          const unsigned char first = static_cast<unsigned char>(left_operand[0]);
          const bool is_pure_digits = (mask.bits[1] == 0);
          const bool starts_alpha_or_under =
              (first >= 'a' && first <= 'z') || (first >= 'A' && first <= 'Z') || first == '_';
          if (is_pure_digits || starts_alpha_or_under)
            [[likely]] {
              results.emplace_back(false);
              return;
            }
        }

        char fingerprint[8] = {0};
        const char* data = left_operand.data();
        bool is_sqli = libinjection_sqli(data, left_operand.size(), fingerprint) != 0;

        if (is_sqli)
          [[unlikely]] {
            results.emplace_back(true, t.internString(std::string(fingerprint)));
          }
        else {
          results.emplace_back(false);
        }
      });
}
} // namespace Operator
} // namespace Wge