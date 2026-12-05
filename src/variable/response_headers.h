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

namespace Wge {
namespace Variable {
class ResponseHeadersBase : public CollectionBase {
public:
  ResponseHeadersBase(std::string&& sub_name, bool is_not, bool is_counter,
                      std::string_view curr_rule_file_path, bool is_names = false)
      : CollectionBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path),
        is_names_(is_names) {}

  ResponseHeadersBase(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not,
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
    result.emplace_back(static_cast<int64_t>(t.httpExtractor().response_header_count_));
  }

  void evaluateSpecifyCounter(Transaction& t, Common::EvaluateResults& result) const override {
    int64_t count = 0;
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        count += t.httpExtractor().response_header_find_(sub_name_).size();
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto main_name = mainName();
      for (const auto& [key, value] : t.getResponseHeadersList()) {
        if (!hasExceptVariable(t, main_name, key))
          [[likely]] {
            if (match(key)) {
              ++count;
            }
          }
      }
    } break;
    case SubNameType::Macro: {
      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          std::string_view sub_name = std::get<std::string_view>(r.variant_);
          std::vector<std::string_view> values = t.httpExtractor().response_header_find_(
              std::string(sub_name.data(), sub_name.size()));
          for (auto& value : values) {
            ++count;
          }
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
    const auto& headers = t.getResponseHeadersList();
    if (headers.empty()) {
      return;
    }
    result.reserve(result.size() + headers.size());
    if (!hasAnyExcept(t))
      [[likely]] {
        for (const auto& [key, value] : headers) {
          addResultItem(result, key, value);
        }
        return;
      }
    auto main_name = mainName();
    for (const auto& [key, value] : headers) {
      if (!hasExceptVariable(t, main_name, key))
        [[likely]] { addResultItem(result, key, value); }
    }
  }

  void evaluateSpecify(Transaction& t, Common::EvaluateResults& result) const override {
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        std::vector<std::string_view> values = t.httpExtractor().response_header_find_(sub_name_);
        for (auto& value : values) {
          addResultItem(result, sub_name_, value);
        }
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto main_name = mainName();
      for (const auto& [key, value] : t.getResponseHeadersList()) {
        if (!hasExceptVariable(t, main_name, key))
          [[likely]] {
            if (match(key)) {
              addResultItem(result, key, value);
            }
          }
      }
    } break;
    case SubNameType::Macro: {
      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          std::string_view sub_name = std::get<std::string_view>(r.variant_);
          std::vector<std::string_view> values = t.httpExtractor().response_header_find_(
              std::string(sub_name.data(), sub_name.size()));
          for (auto& value : values) {
            addResultItem(result, sub_name_, value);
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

class ResponseHeaders final : public ResponseHeadersBase {
  DECLARE_VIRABLE_NAME(RESPONSE_HEADERS);

public:
  ResponseHeaders(std::string&& sub_name, bool is_not, bool is_counter,
                  std::string_view curr_rule_file_path)
      : ResponseHeadersBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path, false) {}

  ResponseHeaders(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not,
                  bool is_counter, std::string_view curr_rule_file_path)
      : ResponseHeadersBase(std::move(sub_name_macro), is_not, is_counter, curr_rule_file_path,
                            false) {}
};
} // namespace Variable
} // namespace Wge