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

#include "../persistent_storage/storage.h"
#include "../transaction.h"

namespace Wge {
namespace Variable {
class PersistentCollectionBase : public CollectionBase {

public:
  PersistentCollectionBase(std::string&& sub_name, bool is_not, bool is_counter,
                           std::string_view curr_rule_file_path,
                           PersistentStorage::Storage::Type type)
      : CollectionBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path), type_(type) {}

  PersistentCollectionBase(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not,
                           bool is_counter, std::string_view curr_rule_file_path,
                           PersistentStorage::Storage::Type type)
      : CollectionBase(std::move(sub_name_macro), is_not, is_counter, curr_rule_file_path),
        type_(type) {}

protected:
  void evaluateCollectionCounter(Transaction& t, Common::EvaluateResults& result) const override {
    result.emplace_back(static_cast<int64_t>(size(t)));
  }

  void evaluateSpecifyCounter(Transaction& t, Common::EvaluateResults& result) const override {
    int64_t count = 0;
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        Common::Variant value = get(t, sub_name_);
        if (!IS_EMPTY_VARIANT(value)) {
          ++count;
        }
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto main_name = mainName();
      travel(t, [&](const std::string& key, const Common::Variant& value) {
        if (!hasExceptVariable(t, main_name, key))
          [[likely]] {
            if (match(key)) {
              ++count;
            }
          }
        return true;
      });
    } break;
    case SubNameType::Macro: {
      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          std::string_view sub_name = std::get<std::string_view>(r.variant_);
          Common::Variant value = get(t, sub_name);
          if (!IS_EMPTY_VARIANT(value))
            [[likely]] { ++count; }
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
    auto main_name = mainName();
    travel(t, [&](const std::string& key, const Common::Variant& value) {
      if (!hasExceptVariable(t, main_name, key))
        [[likely]] {
          Common::Variant owned_value = value;
          if (IS_STRING_VIEW_VARIANT(value)) {
            owned_value = t.internString(std::string(std::get<std::string_view>(value)));
          }
          result.emplace_back(owned_value, t.internString(std::string(key)));
        }
      return true;
    });
  }

  void evaluateSpecify(Transaction& t, Common::EvaluateResults& result) const override {
    switch (subNameType()) {
      [[likely]] case SubNameType::Literal : {
        Common::Variant value = get(t, sub_name_);
        if (!IS_EMPTY_VARIANT(value))
          [[likely]] { result.emplace_back(value); }
      }
      break;
    case SubNameType::Regex:
    case SubNameType::RegexFile: {
      auto main_name = mainName();
      travel(t, [&](const std::string& key, const Common::Variant& value) {
        if (!hasExceptVariable(t, main_name, key))
          [[likely]] {
            if (match(key)) {
              Common::Variant owned_value = value;
              if (IS_STRING_VIEW_VARIANT(value)) {
                owned_value = t.internString(std::string(std::get<std::string_view>(value)));
              }
              result.emplace_back(owned_value, t.internString(std::string(key)));
            }
          }
        return true;
      });
    } break;
    case SubNameType::Macro: {
      Common::EvaluateResults macro_result;
      evaluateMacro(t, macro_result);
      for (auto& r : macro_result) {
        assert(IS_STRING_VIEW_VARIANT(r.variant_));
        if (IS_STRING_VIEW_VARIANT(r.variant_)) {
          std::string_view sub_name = std::get<std::string_view>(r.variant_);
          Common::Variant value = get(t, sub_name);
          if (!IS_EMPTY_VARIANT(value))
            [[likely]] { result.emplace_back(value); }
        }
      }
    } break;
    default:
      UNREACHABLE();
      break;
    }
  }

public:
  size_t size(Transaction& t) const {
    std::string_view collection_name = t.getPersistentStorageKey(type_);
    auto collection = t.getEngine().storage().getCollection(type_, collection_name);
    if (collection) {
      return collection->size();
    } else {
      return 0;
    }
  }

  void travel(Transaction& t,
              std::function<bool(const std::string&, const Common::Variant&)> func) const {
    std::string_view collection_name = t.getPersistentStorageKey(type_);
    auto collection = t.getEngine().storage().getCollection(type_, collection_name);
    if (collection) {
      collection->travel(func);
    }
  }

  Common::Variant get(Transaction& t, std::string_view key) const {
    std::string_view collection_name = t.getPersistentStorageKey(type_);
    auto collection = t.getEngine().storage().getCollection(type_, collection_name);
    if (collection) {
      auto stored = collection->get(key);
      if (std::holds_alternative<int64_t>(stored)) {
        return std::get<int64_t>(stored);
      } else if (std::holds_alternative<std::string>(stored)) {
        return t.internString(std::move(std::get<std::string>(stored)));
      }
    }
    return EMPTY_VARIANT;
  }

private:
  PersistentStorage::Storage::Type type_;
};
} // namespace Variable
} // namespace Wge