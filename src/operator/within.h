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

#include <cstring>

#include "operator_base.h"

#include "../common/evaluate_result.h"
#include "../common/hyperscan/scanner.h"
#include "../common/log.h"
#include "../common/lru_cache.hpp"
#include "../common/string.h"

namespace Wge {
namespace Operator {
/**
 * Returns true if the input value (the needle) is found anywhere within the @within parameter (the
 * haystack). Macro expansion is performed on the parameter string before comparison.
 */
class Within final : public OperatorBase {
  DECLARE_OPERATOR_NAME(within);

public:
  Within(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    // Split the literal value into tokens.
    std::vector<std::string_view> tokens = Common::SplitTokens(literal_value_);

    // Fast path for small literal token lists avoids Hyperscan invocation overhead.
    size_t non_empty_count = 0;
    for (auto token : tokens) {
      if (!token.empty()) {
        ++non_empty_count;
      }
    }
    if (non_empty_count <= kSmallTokenLimit) {
      small_lower_tokens_.reserve(non_empty_count);
      for (auto token : tokens) {
        if (!token.empty()) {
          std::string lower;
          lower.reserve(token.size());
          for (char c : token) {
            lower.push_back(
                static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(c))));
          }
          small_lower_tokens_.emplace_back(std::move(lower));
        }
      }
      use_small_tokens_ = true;
      return;
    }

    // Calculate the order independent hash value of all tokens.
    int64_t hash = calcOrderIndependentHash(tokens);

    // Load the hyperscan database and create a scanner.
    // We cache the hyperscan database to avoid loading(complie) the same database multiple times.
    database_cache_.access(
        hash,
        [&](const std::shared_ptr<Common::Hyperscan::HsDataBase>& hs_db) {
          scanner_ = std::make_unique<Common::Hyperscan::Scanner>(hs_db);
        },
        [&]() {
          auto hs_db = std::make_shared<Common::Hyperscan::HsDataBase>(tokens, true, true, true,
                                                                       false, false);
          scanner_ = std::make_unique<Common::Hyperscan::Scanner>(hs_db);
          return hs_db;
        });
  }

  Within(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
         std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {}

public:
  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    if (!macro_ && use_small_tokens_)
      [[likely]] {
        if (!std::holds_alternative<std::string_view>(operand)) {
          results.emplace_back(false);
          return;
        }
        std::string_view left_operand = std::get<std::string_view>(operand);
        for (const auto& lower_token : small_lower_tokens_) {
          size_t pos = findIgnoreCaseLowerNeedle(left_operand, lower_token);
          if (pos != std::string_view::npos) {
            results.emplace_back(true, left_operand.substr(pos, lower_token.size()));
            return;
          }
        }
        results.emplace_back(false);
        return;
      }

    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const Within* obj = reinterpret_cast<const Within*>(user_data);

          Common::Hyperscan::Scanner* scanner = obj->scanner_.get();
          std::unique_ptr<Common::Hyperscan::Scanner> macro_scanner;

          // If there is a macro, check small-token fast path before building a Hyperscan DB.
          if (scanner == nullptr) {
            std::string_view stack_tokens[kSmallTokenLimit];
            size_t token_count = 0;
            bool overflow = false;
            size_t pos = 0;
            while (pos < right_operand.size()) {
              size_t next = right_operand.find(' ', pos);
              std::string_view tok = (next == std::string_view::npos)
                                         ? right_operand.substr(pos)
                                         : right_operand.substr(pos, next - pos);
              if (!tok.empty()) {
                if (token_count < kSmallTokenLimit) {
                  stack_tokens[token_count++] = tok;
                } else {
                  overflow = true;
                  break;
                }
              }
              if (next == std::string_view::npos) {
                break;
              }
              pos = next + 1;
            }

            if (!overflow)
              [[likely]] {
                for (size_t i = 0; i < token_count; ++i) {
                  size_t found = findIgnoreCase(left_operand, stack_tokens[i]);
                  if (found != std::string_view::npos) {
                    results.emplace_back(true, left_operand.substr(found, stack_tokens[i].size()));
                    return;
                  }
                }
                results.emplace_back(false);
                return;
              }

            // Split the literal value into tokens.
            std::vector<std::string_view> tokens = Common::SplitTokens(right_operand);

            // Calculate the order independent hash value of all tokens.
            int64_t hash = calcOrderIndependentHash(tokens);

            // Load the hyperscan database and create a scanner.
            // We cache the hyperscan database to avoid loading(complie) the same database
            // multiple times.
            database_cache_.access(
                hash,
                [&](const std::shared_ptr<Common::Hyperscan::HsDataBase>& hs_db) {
                  macro_scanner = std::make_unique<Common::Hyperscan::Scanner>(hs_db);
                },
                [&]() {
                  return std::make_shared<Common::Hyperscan::HsDataBase>(tokens, true, true, true,
                                                                         false, false);
                });
            scanner = macro_scanner.get();
          }

          // The hyperscan scanner is thread-safe, so we can use the same scanner for all
          // transactions. Actually, the scanner uses a thread-local scratch space to avoid the
          // overhead of creating a scratch space for each transaction.
          std::pair<unsigned long long, unsigned long long> result(0, 0);
          scanner->registMatchCallback(
              [](uint64_t id, unsigned long long from, unsigned long long to, unsigned int flags,
                 void* user_data) -> int {
                std::pair<unsigned long long, unsigned long long>* result =
                    static_cast<std::pair<unsigned long long, unsigned long long>*>(user_data);
                result->first = from;
                result->second = to;
                return 1;
              },
              &result);

          scanner->blockScan(left_operand);
          bool matched = result.first != result.second;
          if (matched) {
            results.emplace_back(true, std::string_view{left_operand.data() + result.first,
                                                        result.second - result.first});
          } else {
            results.emplace_back(false);
          }
        },
        const_cast<Within*>(this));
  }

private:
  static constexpr size_t kSmallTokenLimit = 16;

  static inline size_t findIgnoreCaseLowerNeedle(std::string_view haystack,
                                                 std::string_view lower_needle) {
    const size_t n = haystack.size();
    const size_t m = lower_needle.size();
    if (m == 0) {
      return 0;
    }
    if (n < m) {
      return std::string_view::npos;
    }
    const char* h = haystack.data();
    const char* p = lower_needle.data();
    const unsigned char first = static_cast<unsigned char>(p[0]);
    const size_t limit = n - m;
    if (first >= 'a' && first <= 'z') {
      for (size_t i = 0; i <= limit; ++i) {
        if ((static_cast<unsigned char>(h[i]) | 0x20U) == first) {
          size_t j = 1;
          while (j < m && Common::asciiToLower(static_cast<unsigned char>(h[i + j])) ==
                              static_cast<unsigned char>(p[j])) {
            ++j;
          }
          if (j == m) {
            return i;
          }
        }
      }
    } else {
      size_t i = 0;
      while (i <= limit) {
        const void* found = ::memchr(h + i, first, limit - i + 1);
        if (!found) {
          return std::string_view::npos;
        }
        i = static_cast<size_t>(static_cast<const char*>(found) - h);
        size_t j = 1;
        while (j < m && Common::asciiToLower(static_cast<unsigned char>(h[i + j])) ==
                            static_cast<unsigned char>(p[j])) {
          ++j;
        }
        if (j == m) {
          return i;
        }
        ++i;
      }
    }
    return std::string_view::npos;
  }

  static inline size_t findIgnoreCase(std::string_view haystack, std::string_view needle) {
    const size_t n = haystack.size();
    const size_t m = needle.size();
    if (m == 0) {
      return 0;
    }
    if (n < m) {
      return std::string_view::npos;
    }
    const char* h = haystack.data();
    const char* p = needle.data();
    const unsigned char first = Common::asciiToLower(static_cast<unsigned char>(p[0]));
    const size_t limit = n - m;
    for (size_t i = 0; i <= limit; ++i) {
      if (Common::asciiToLower(static_cast<unsigned char>(h[i])) == first) {
        size_t j = 1;
        while (j < m && Common::asciiToLower(static_cast<unsigned char>(h[i + j])) ==
                            Common::asciiToLower(static_cast<unsigned char>(p[j]))) {
          ++j;
        }
        if (j == m) {
          return i;
        }
      }
    }
    return std::string_view::npos;
  }

  static int64_t calcOrderIndependentHash(const std::vector<std::string_view>& tokens) {
    uint64_t hash = 0;
    std::vector<size_t> token_hashes;
    token_hashes.reserve(tokens.size());
    for (auto token : tokens) {
      token_hashes.emplace_back(std::hash<std::string_view>{}(token));
    }
    std::sort(token_hashes.begin(), token_hashes.end());
    for (auto token_hash : token_hashes) {
      hash = hash * 31ULL + static_cast<uint64_t>(token_hash);
    }
    return static_cast<int64_t>(hash);
  }

private:
  std::unique_ptr<Common::Hyperscan::Scanner> scanner_;
  std::vector<std::string> small_lower_tokens_;
  bool use_small_tokens_{false};

  // Cache the hyperscan database
  // key: order independent hash value of all tokens
  // value: hyperscan database
  static Common::LruCache<int64_t, std::shared_ptr<Common::Hyperscan::HsDataBase>, 101>
      database_cache_;
};
} // namespace Operator
} // namespace Wge