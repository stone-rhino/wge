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

#include "collection_base.h"
#include "request_headers.h"

namespace Wge {
namespace Variable {
class RequestCookiesBase : public CollectionBase {
public:
  RequestCookiesBase(std::string&& sub_name, bool is_not, bool is_counter,
                     std::string_view curr_rule_file_path, bool is_names = false)
      : CollectionBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path),
        is_names_(is_names) {}

  RequestCookiesBase(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not,
                     bool is_counter, std::string_view curr_rule_file_path, bool is_names = false)
      : CollectionBase(std::move(sub_name_macro), is_not, is_counter, curr_rule_file_path),
        is_names_(is_names) {}

protected:
  inline void addResultItem(Common::EvaluateResults& result, std::string_view key,
                            std::string_view value) const {
    result.emplace_back(is_names_ ? key : value, key);
  }

protected:
  void evaluateCollectionCounter(Transaction& t, Common::EvaluateResults& result) const override {
    result.emplace_back(static_cast<int64_t>(t.getCookiesList().size()));
  }

  void evaluateSpecifyCounter(Transaction& t, Common::EvaluateResults& result) const override {
    int64_t count = 0;
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : { count += t.getCookies().count(sub_name_); }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto main_name = mainName();
      for (const auto& elem : t.getCookiesList()) {
        if (!hasExceptVariable(t, main_name, elem.first))
          [[likely]] {
            if (match(elem.first)) {
              ++count;
            }
          }
      }
    } break;
    case SubNameType::Macro: {
      const auto& cookies = t.getCookies();
      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          count += cookies.count(std::get<std::string_view>(r.variant_));
        }
      }
    } break;
    default:
      UNREACHABLE();
      break;
    }

    result.emplace_back(count);
  }

  void evaluateCollection(Transaction& t, Common::EvaluateResults& result) const override {
    const auto& cookies = t.getCookiesList();
    if (cookies.empty()) {
      return;
    }
    result.reserve(result.size() + cookies.size());
    if (!hasAnyExcept(t))
      [[likely]] {
        for (const auto& elem : cookies) {
          addResultItem(result, elem.first, elem.second);
        }
        return;
      }
    auto main_name = mainName();
    for (const auto& elem : cookies) {
      if (!hasExceptVariable(t, main_name, elem.first))
        [[likely]] { addResultItem(result, elem.first, elem.second); }
    }
  }

  void evaluateSpecify(Transaction& t, Common::EvaluateResults& result) const override {
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        const auto& cookies = t.getCookies();
        auto range = cookies.equal_range(sub_name_);
        for (auto it = range.first; it != range.second; ++it) {
          addResultItem(result, it->first, it->second);
        }
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto main_name = mainName();
      for (const auto& elem : t.getCookiesList()) {
        if (!hasExceptVariable(t, main_name, elem.first))
          [[likely]] {
            if (match(elem.first)) {
              addResultItem(result, elem.first, elem.second);
            }
          }
      }
    } break;
    case SubNameType::Macro: {
      const auto& cookies = t.getCookies();
      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          auto range = cookies.equal_range(std::get<std::string_view>(r.variant_));
          for (auto it = range.first; it != range.second; ++it) {
            addResultItem(result, it->first, it->second);
          }
        }
      }
    } break;
    default:
      UNREACHABLE();
      break;
    }
  }
private:
  bool is_names_{false};
};

class RequestCookies final : public RequestCookiesBase {
  DECLARE_VIRABLE_NAME(REQUEST_COOKIES);

public:
  RequestCookies(std::string&& sub_name, bool is_not, bool is_counter,
                 std::string_view curr_rule_file_path)
      : RequestCookiesBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path, false) {}

  RequestCookies(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not,
                 bool is_counter, std::string_view curr_rule_file_path)
      : RequestCookiesBase(std::move(sub_name_macro), is_not, is_counter, curr_rule_file_path,
                           false) {}
};
} // namespace Variable
} // namespace Wge