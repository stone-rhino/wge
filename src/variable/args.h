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

#include <string>
#include <string_view>

#include "args_get.h"
#include "args_post.h"
#include "collection_base.h"

namespace Wge {
namespace Variable {
class ArgsBase : public CollectionBase {
public:
  ArgsBase(std::string&& sub_name, bool is_not, bool is_counter,
           std::string_view curr_rule_file_path, bool is_names = false)
      : CollectionBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path),
        is_names_(is_names) {}

  ArgsBase(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not, bool is_counter,
           std::string_view curr_rule_file_path, bool is_names = false)
      : CollectionBase(std::move(sub_name_macro), is_not, is_counter, curr_rule_file_path),
        is_names_(is_names) {}

protected:
  inline void addResultItem(Common::EvaluateResults& result, std::string_view key,
                            std::string_view value) const {
    result.emplace_back(is_names_ ? key : value, key);
  }

protected:
  void evaluateCollectionCounter(Transaction& t, Common::EvaluateResults& result) const override {
    auto& line_query_params = t.getRequestLineInfo().query_params_.getLinked();
    auto& body_query_params = getBodyQueryParams(t);

    result.emplace_back(static_cast<int64_t>(line_query_params.size() + body_query_params.size()));
  }

  void evaluateSpecifyCounter(Transaction& t, Common::EvaluateResults& result) const override {
    int64_t count = 0;
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        auto& line_query_params_map = t.getRequestLineInfo().query_params_.get();
        auto& body_query_params_map = getBodyQueryParamsMap(t);

        count += line_query_params_map.count(sub_name_);
        count += body_query_params_map.count(sub_name_);
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto& line_query_params = t.getRequestLineInfo().query_params_.getLinked();
      auto& body_query_params = getBodyQueryParams(t);
      auto main_name = mainName();

      for (auto& elem : line_query_params) {
        if (!hasExceptVariable(t, main_name, elem.first))
          [[likely]] {
            if (match(elem.first)) {
              ++count;
            }
          }
      }
      for (auto& elem : body_query_params) {
        if (!hasExceptVariable(t, main_name, elem.first))
          [[likely]] {
            if (match(elem.first)) {
              ++count;
            }
          }
      }
    } break;
    case SubNameType::Macro: {
      auto& line_query_params_map = t.getRequestLineInfo().query_params_.get();
      auto& body_query_params_map = getBodyQueryParamsMap(t);

      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          count += line_query_params_map.count(std::get<std::string_view>(r.variant_));
          count += body_query_params_map.count(std::get<std::string_view>(r.variant_));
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
    auto& line_query_params = t.getRequestLineInfo().query_params_.getLinked();
    auto& body_query_params = getBodyQueryParams(t);
    const size_t total = line_query_params.size() + body_query_params.size();
    if (total == 0) {
      return;
    }

    result.reserve(result.size() + total);
    if (!hasAnyExcept(t))
      [[likely]] {
        for (const auto& elem : line_query_params) {
          addResultItem(result, elem.first, elem.second);
        }
        for (const auto& elem : body_query_params) {
          addResultItem(result, elem.first, elem.second);
        }
        return;
      }

    auto main_name = mainName();
    for (const auto& elem : line_query_params) {
      if (!hasExceptVariable(t, main_name, elem.first))
        [[likely]] { addResultItem(result, elem.first, elem.second); }
    }
    for (const auto& elem : body_query_params) {
      if (!hasExceptVariable(t, main_name, elem.first))
        [[likely]] { addResultItem(result, elem.first, elem.second); }
    }
  }

  void evaluateSpecify(Transaction& t, Common::EvaluateResults& result) const override {
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        auto& line_query_params_map = t.getRequestLineInfo().query_params_.get();
        auto& body_query_params_map = getBodyQueryParamsMap(t);

        auto range = line_query_params_map.equal_range(sub_name_);
        for (auto iter = range.first; iter != range.second; ++iter) {
          addResultItem(result, iter->first, iter->second);
        }
        auto range2 = body_query_params_map.equal_range(sub_name_);
        for (auto iter = range2.first; iter != range2.second; ++iter) {
          addResultItem(result, iter->first, iter->second);
        }
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto& line_query_params = t.getRequestLineInfo().query_params_.getLinked();
      auto& body_query_params = getBodyQueryParams(t);
      auto main_name = mainName();

      for (auto& elem : line_query_params) {
        if (!hasExceptVariable(t, main_name, elem.first))
          [[likely]] {
            if (match(elem.first)) {
              addResultItem(result, elem.first, elem.second);
            }
          }
      }
      for (auto& elem : body_query_params) {
        if (!hasExceptVariable(t, main_name, elem.first))
          [[likely]] {
            if (match(elem.first)) {
              addResultItem(result, elem.first, elem.second);
            }
          }
      }
    } break;
    case SubNameType::Macro: {
      auto& line_query_params_map = t.getRequestLineInfo().query_params_.get();
      auto& body_query_params_map = getBodyQueryParamsMap(t);

      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          auto range = line_query_params_map.equal_range(std::get<std::string_view>(r.variant_));
          for (auto iter = range.first; iter != range.second; ++iter) {
            addResultItem(result, iter->first, iter->second);
          }
          auto range2 = body_query_params_map.equal_range(std::get<std::string_view>(r.variant_));
          for (auto iter = range2.first; iter != range2.second; ++iter) {
            addResultItem(result, iter->first, iter->second);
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
  const std::vector<std::pair<std::string_view, std::string_view>>&
  getBodyQueryParams(Transaction& t) const {
    switch (t.getRequestBodyProcessor()) {
    case BodyProcessorType::UrlEncoded:
      return t.getBodyQueryParam().getLinked();
    case BodyProcessorType::MultiPart:
      return t.getBodyMultiPart().getNameValueLinked();
    case BodyProcessorType::Json:
      return t.getBodyJson().getKeyValuesLinked();
    default:
      return t.getBodyQueryParam().getLinked();
    }
  }

  const std::unordered_multimap<std::string_view, std::string_view>&
  getBodyQueryParamsMap(Transaction& t) const {
    switch (t.getRequestBodyProcessor()) {
    case BodyProcessorType::UrlEncoded:
      return t.getBodyQueryParam().get();
    case BodyProcessorType::MultiPart:
      return t.getBodyMultiPart().getNameValue();
    case BodyProcessorType::Json:
      return t.getBodyJson().getKeyValues();
    default:
      return t.getBodyQueryParam().get();
    }
  }

private:
  bool is_names_{false};
};

class Args final : public ArgsBase {
  DECLARE_VIRABLE_NAME(ARGS);

public:
  Args(std::string&& sub_name, bool is_not, bool is_counter, std::string_view curr_rule_file_path)
      : ArgsBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path, false) {}

  Args(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not, bool is_counter,
       std::string_view curr_rule_file_path)
      : ArgsBase(std::move(sub_name_macro), is_not, is_counter, curr_rule_file_path, false) {}
};
} // namespace Variable
} // namespace Wge