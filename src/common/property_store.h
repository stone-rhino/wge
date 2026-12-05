/**
 * Copyright (c) 2024-2026 Stone Rhino and contributors.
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
#include <cstring>
#include <expected>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include "property_tree.h"

namespace Wge {
namespace Common {
/**
 * PropertyStore class manages a PropertyTree and its associated pointer-stable string memory pool.
 *
 * Safety guarantees:
 * - String values are allocated inside non-moving heap chunks (StringArena), so appending strings
 *   or moving a PropertyStore never invalidates std::string_view values stored in PropertyTree.
 * - Moving a PropertyStore rebinds PropertyTree parent pointers so no child retains a dangling
 *   pointer to a moved-from root.
 * - loadFromJsonString() is transactional: malformed or over-nested JSON leaves existing state
 *   untouched.
 */
class PropertyStore {
public:
  static constexpr size_t kDefaultMaxJsonDepth = 128;

  PropertyStore() = default;
  PropertyStore(const PropertyStore&) = delete;
  PropertyStore& operator=(const PropertyStore&) = delete;
  PropertyStore(PropertyStore&& other)
      : string_pool_(std::move(other.string_pool_)),
        property_tree_(std::move(other.property_tree_)) {
    other.property_tree_.clear();
    property_tree_.rebindParentPointers(nullptr);
  }
  PropertyStore& operator=(PropertyStore&& other) {
    if (this != &other) {
      property_tree_.clear();
      string_pool_ = std::move(other.string_pool_);
      property_tree_ = std::move(other.property_tree_);
      other.property_tree_.clear();
      property_tree_.rebindParentPointers(nullptr);
    }
    return *this;
  }

public:
  /**
   * Constructs / replaces the PropertyStore contents from a JSON string.
   * @param json_string JSON string representing the property tree
   * @param max_depth Maximum allowed JSON container nesting depth (0 = unlimited)
   * @return an expected object containing true if successful, or an error string if failed
   * @note The json values are stored in Common::Variant as follows:
   * - string: string_view (backed by pointer-stable StringArena)
   * - number: int64_t (multiplied by 100 if it is a floating point number)
   * - boolean: int64_t (1 for true, 0 for false)
   * - null: std::monostate
   */
  std::expected<bool, std::string> loadFromJsonString(const std::string& json_string,
                                                      size_t max_depth = kDefaultMaxJsonDepth);

  /**
   * Clears the property tree and the string pool.
   */
  void clear() {
    property_tree_.clear();
    string_pool_.clear();
  }

  /**
   * Gets the property tree.
   * @return reference to the PropertyTree
   */
  PropertyTree& getPropertyTree() { return property_tree_; }

  /**
   * Gets the property tree (const version).
   * @return const reference to the PropertyTree
   */
  const PropertyTree& getPropertyTree() const { return property_tree_; }

private:
  class StringArena {
  public:
    StringArena() = default;
    StringArena(const StringArena&) = delete;
    StringArena& operator=(const StringArena&) = delete;
    StringArena(StringArena&&) noexcept = default;
    StringArena& operator=(StringArena&&) noexcept = default;

    void reserve(size_t initial_bytes) {
      if (chunks_.empty() && initial_bytes > 0) {
        allocateChunk(std::max(initial_bytes, kDefaultChunkSize));
      }
    }

    std::string_view append(std::string_view sv) {
      if (sv.empty()) {
        return {};
      }
      if (chunks_.empty() || chunks_.back().capacity - chunks_.back().used < sv.size()) {
        allocateChunk(std::max(kDefaultChunkSize, sv.size()));
      }
      Chunk& chunk = chunks_.back();
      char* dst = chunk.data.get() + chunk.used;
      std::memcpy(dst, sv.data(), sv.size());
      chunk.used += sv.size();
      return std::string_view(dst, sv.size());
    }

    void clear() noexcept { chunks_.clear(); }

  private:
    static constexpr size_t kDefaultChunkSize = 4096;

    struct Chunk {
      std::unique_ptr<char[]> data;
      size_t capacity{0};
      size_t used{0};
    };

    void allocateChunk(size_t size) {
      chunks_.push_back(Chunk{std::make_unique<char[]>(size), size, 0});
    }

    std::vector<Chunk> chunks_;
  };

  static void convertPtreeToPropertyTree(const boost::property_tree::ptree& src,
                                         Common::PropertyTree& dest, StringArena& pool);
  static Common::PropertyTreeValue convertValue(const std::string& value,
                                                Common::PropertyTree* parent, StringArena& pool);

private:
  // Declaration order matters: string_pool_ MUST be declared before property_tree_ so that
  // property_tree_ (which holds string_views into string_pool_) is destroyed first.
  StringArena string_pool_;
  PropertyTree property_tree_;
};

} // namespace Common
} // namespace Wge
