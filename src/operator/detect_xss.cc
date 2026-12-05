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
#include "detect_xss.h"

#include <libinjection.h>

#include "../common/regex_prefilter.h"
#include "../transaction.h"

namespace Wge {
namespace Operator {
void DetectXSS::evaluate(Transaction& t, const Common::Variant& operand, Results& results) const {
  performComparison<std::string_view, std::string_view>(
      t, operand, "", results,
      [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
         Results& results, void*) {
        // Sound necessary condition proven from libinjection_xss.c + libinjection_html5.c:
        // - DOCTYPE / TAG_NAME_OPEN / TAG_COMMENT are only reachable via h5_state_tag_open ('<').
        // - ATTR_VALUE with attr != TYPE_NONE is only reachable via '=' after ATTR_NAME.
        static constexpr Common::ByteMask256 kXssTriggerMask{
            {(1ULL << '<') | (1ULL << '='), 0ULL, 0ULL, 0ULL}};
        if (left_operand.size() < 2 || !t.getByteMask(left_operand).intersects(kXssTriggerMask))
          [[likely]] {
            results.emplace_back(false, left_operand);
            return;
          }
        const char* data = left_operand.data();
        bool is_xss = libinjection_xss(data, left_operand.size()) != 0;
        results.emplace_back(is_xss, left_operand);
      });
}
} // namespace Operator
} // namespace Wge