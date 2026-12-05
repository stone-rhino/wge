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

#include <algorithm>
#include <fstream>
#include <limits>
#include <mutex>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <hs/hs.h>

#include "operator_base.h"

#include "../common/evaluate_result.h"
#include "../common/file.h"
#include "../common/hyperscan/scanner.h"
#include "../common/log.h"
#include "../common/regex_prefilter.h"
#include "../common/string.h"

namespace Wge {
namespace Operator {
/**
 * Performs a case-insensitive match of the provided phrases against the desired input value. The
 * operator uses a set-based matching algorithm (Aho-Corasick), which means that it will match any
 * number of keywords in parallel. When matching of a large number of keywords is needed, this
 * operator performs much better than a regular expression.
 *
 * The file format is as follows:
 * - Each line represents a separate pattern.
 * - Lines starting with "##!^ " are treated as prefixes. The patterns that follow will be prefixed
 * with this value, but the previous patterns will not be affected.
 * - Lines starting with "##!$ " are treated as suffixes. The patterns that follow will be suffixed
 * with this value, but the previous patterns will not be affected.
 * - Lines starting with "##!+ i" enable case-insensitive matching. The patterns that follow will be
 * case-insensitive, but the previous patterns will not be affected. Default is enabled.
 * - Lines starting with "##!+ -i" disable case-insensitive matching. The patterns that follow will
 * be case-sensitive, but the previous patterns will not be affected.
 * - Lines starting with "##!+ l" enable literal matching. The all patterns in the file will be
 * affected. Default is enable.
 * - Lines starting with "##!+ -l" disable literal matching. The all patterns in the file will be
 * affected.
 */
class PmFromFile final : public OperatorBase {
  DECLARE_OPERATOR_NAME(pmFromFile);

public:
  PmFromFile(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not), curr_rule_file_path_(curr_rule_file_path),
        expression_list_(true) {
    // Make the file path absolute.
    std::string file_path = Common::File::makeFilePath(curr_rule_file_path, literal_value_);

    // Load the expression list
    std::ifstream ifs(file_path);
    if (ifs.is_open()) {
      expression_list_.load(ifs, true, true, true, false, false);
      initPrefilter();
    } else {
      WGE_LOG_ERROR("Failed to open hyperscan database file: {}", file_path);
    }
  }

  PmFromFile(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
             std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not), expression_list_(true) {
    // Not supported macro expansion
    UNREACHABLE();
  }

public:
  // The PmFromFile operator must be called init before call the evaluate function
  void init(const std::string& serialize_dir);

  size_t minLen() const { return min_len_; }
  bool hasReqMask() const { return has_req_mask_; }
  const Common::ByteMask256& reqMask() const { return req_mask_; }

public:
  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const PmFromFile* obj = reinterpret_cast<const PmFromFile*>(user_data);
          if (!obj->scanner_) {
            results.emplace_back(false);
            return;
          }
          if (left_operand.size() < obj->min_len_)
            [[unlikely]] {
              results.emplace_back(false);
              return;
            }
          if (obj->has_req_mask_ && !obj->req_mask_.intersects(t.getByteMask(left_operand)))
            [[likely]] {
              results.emplace_back(false);
              return;
            }

          // The hyperscan scanner is thread-safe, so we can use the same scanner for all
          // transactions.
          // Actually, the scanner uses a thread-local scratch space to avoid the overhead of
          // creating a scratch space for each transaction.
          std::pair<unsigned long long, unsigned long long> result(0, 0);
          obj->scanner_->registMatchCallback(
              [](uint64_t id, unsigned long long from, unsigned long long to, unsigned int flags,
                 void* user_data) -> int {
                std::pair<unsigned long long, unsigned long long>* result =
                    static_cast<std::pair<unsigned long long, unsigned long long>*>(user_data);
                result->first = from;
                result->second = to;
                return 1;
              },
              &result);
          obj->scanner_->blockScan(left_operand);

          bool matched = result.first != result.second;
          if (matched) {
            results.emplace_back(true, std::string_view{left_operand.data() + result.first,
                                                        result.second - result.first});
          } else {
            results.emplace_back(false);
          }
        },
        const_cast<PmFromFile*>(this));
  }

private:
  void initPrefilter() {
    if (!expression_list_.literal() || expression_list_.size() == 0) {
      return;
    }
    const size_t n = expression_list_.size();
    const char** exprs = expression_list_.exprRawData();
    const size_t* lens = expression_list_.exprLenRawData();
    const unsigned int* flags = expression_list_.flagsRawData();
    if (!exprs || !lens || !flags) {
      return;
    }
    size_t min_l = std::numeric_limits<size_t>::max();
    Common::ByteMask256 union_mask;
    for (size_t i = 0; i < n; ++i) {
      const size_t len = lens[i];
      if (len == 0) {
        return; // Empty pattern matches any input; disable prefilter.
      }
      min_l = std::min(min_l, len);
      const unsigned char* s = reinterpret_cast<const unsigned char*>(exprs[i]);
      const bool caseless = (flags[i] & HS_FLAG_CASELESS) != 0;
      const bool utf8 = (flags[i] & HS_FLAG_UTF8) != 0;
      Common::ByteMask256 best_byte;
      int best_score = 1000000;
      for (size_t j = 0; j < len; ++j) {
        const unsigned char c = s[j];
        Common::ByteMask256 m;
        if (caseless && ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z'))) {
          const uint8_t lo = Common::asciiToLower(c);
          m.set(lo);
          m.set(static_cast<uint8_t>(lo - ('a' - 'A')));
          if (utf8 && (lo == 's' || lo == 'k')) {
            m.setNonAscii();
          }
        } else {
          m.set(c);
          if (caseless && utf8 && c >= 128) {
            m.setNonAscii();
          }
        }
        const int score = m.selectivityScore();
        if (score < best_score) {
          best_score = score;
          best_byte = m;
        }
      }
      union_mask.orWith(best_byte);
    }
    min_len_ = min_l;
    const int pop = union_mask.popcount();
    if (pop > 0 && pop < 254) {
      req_mask_ = union_mask;
      has_req_mask_ = true;
    }
  }

  std::unique_ptr<Common::Hyperscan::Scanner> scanner_;
  size_t min_len_{0};
  bool has_req_mask_{false};
  Common::ByteMask256 req_mask_;

  // Cache the hyperscan database
  static std::unordered_map<std::string, std::shared_ptr<Common::Hyperscan::HsDataBase>>
      database_cache_;
  static std::mutex database_cache_mutex_;

  std::string_view curr_rule_file_path_;
  Common::Hyperscan::ExpressionList expression_list_;
};
} // namespace Operator
} // namespace Wge