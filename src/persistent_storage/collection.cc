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
#include "collection.h"

#include <time.h>

namespace Wge {
namespace PersistentStorage {
Collection::Collection() : create_time_(::time(nullptr)), last_update_time_(create_time_) {}

void Collection::set(const std::string& key, const Common::Variant& value) {
  std::lock_guard<std::mutex> lock(kv_mutex_);

  StoredVariant stored_value;
  if (IS_INT_VARIANT(value)) {
    stored_value = std::get<int64_t>(value);
  } else if (IS_STRING_VIEW_VARIANT(value)) {
    stored_value = std::string(std::get<std::string_view>(value));
  }

  kv_[key] = std::move(stored_value);
  last_update_time_ = ::time(nullptr);
  ++update_counter_;
}

Collection::StoredVariant Collection::get(std::string_view key) const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  auto iter = kv_.find(key);
  if (iter != kv_.end()) {
    return iter->second;
  }

  return std::monostate{};
}

void Collection::travel(
    std::function<bool(const std::string&, const Common::Variant&)> func) const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  for (const auto& [key, value] : kv_) {
    Common::Variant view_variant;
    if (std::holds_alternative<int64_t>(value)) {
      view_variant = std::get<int64_t>(value);
    } else if (std::holds_alternative<std::string>(value)) {
      view_variant = std::string_view(std::get<std::string>(value));
    }
    if (!func(key, view_variant)) {
      break;
    }
  }
}
} // namespace PersistentStorage
} // namespace Wge