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
#include "transform_base.h"

#include <mutex>
#include <string_view>
#include <unordered_map>

#include "../common/empty_string.h"
#include "../common/log.h"
#include "../engine.h"
#include "../variable/variable_base.h"

namespace Wge {
namespace Transformation {
void TransformBase::initCacheMeta() const {
  static std::mutex id_mutex;
  static std::unordered_map<std::string_view, uint8_t> name_to_id;

  std::lock_guard<std::mutex> lock(id_mutex);
  if (cache_id_.load(std::memory_order_relaxed) != 0) {
    return;
  }
  transform_empty_cached_ = transformEmpty();
  std::string_view n = name();
  auto [it, inserted] = name_to_id.emplace(n, static_cast<uint8_t>(name_to_id.size() + 1));
  assert(it->second != 0);
  cache_id_.store(it->second, std::memory_order_release);
}

bool TransformBase::evaluate(Transaction& t, const Variable::VariableBase* variable,
                             const Common::EvaluateElement& input,
                             Common::EvaluateElement& output) const {
  assert(variable);

  const uint8_t id = cacheId();
  std::string_view input_data_view = std::get<std::string_view>(input.variant_);
  if (input_data_view.empty() && !transform_empty_cached_)
    [[unlikely]] { return false; }

  auto& transform_cache = t.getTransformCache();
  const char* key_ptr = input_data_view.data() ? input_data_view.data() : EMPTY_STRING.data();
  const uint64_t size_and_id = (static_cast<uint64_t>(input_data_view.size()) << 8) | id;
  std::string_view cached_val;
  if (transform_cache.find(key_ptr, size_and_id, cached_val))
    [[likely]] {
      WGE_LOG_TRACE(
          "transform cache hit: {} {}",
          [&]() {
            if (input.variable_sub_name_.empty()) {
              return std::string(variable->fullName().main_name_);
            } else {
              return std::format("{}:{}", variable->fullName().main_name_,
                                 input.variable_sub_name_);
            }
          }(),
          name());

      // The transformation has been evaluated before.
      if (cached_val.data() != nullptr)
        [[likely]] {
          output.variant_ = cached_val;
          output.variable_sub_name_ = input.variable_sub_name_;
          output.ptree_node_ = input.ptree_node_;
          return true;
        }
      else {
        return false;
      }
    }

  // Evaluate the transformation and store the result in the cache
  std::string output_buffer;
  bool ret = evaluate(input_data_view, output_buffer);
  if (ret) {
    const uint64_t max_bytes = t.getEngine().config().max_transform_output_bytes_;
    if (max_bytes > 0 && output_buffer.size() > max_bytes)
      [[unlikely]] { output_buffer.resize(static_cast<size_t>(max_bytes)); }
    std::string_view interned = t.internString(std::move(output_buffer));
    if (interned.data() == nullptr) {
      interned = EMPTY_STRING;
    }
    transform_cache.insert(key_ptr, size_and_id, interned);
    output.variant_ = interned;
    output.variable_sub_name_ = input.variable_sub_name_;
    output.ptree_node_ = input.ptree_node_;
  } else {
    // Store default-constructed string_view (data() == nullptr) to cache a no-op/failed transform
    transform_cache.insert(key_ptr, size_and_id, std::string_view{});
  }

  return ret;
}
} // namespace Transformation
} // namespace Wge
