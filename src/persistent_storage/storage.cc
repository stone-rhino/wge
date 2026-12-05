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
#include "storage.h"

#include <mutex>

namespace Wge {
namespace PersistentStorage {

void Storage::loadFromFile(const std::string& file) {
  // TODO: Implement
  throw "Not implemented!";
}

void Storage::storeToFile(const std::string& file) {
  // TODO: Implement
  throw "Not implemented!";
}

void Storage::initCollection(Type type, std::string_view collection_name) {
  auto& collections = collections_[static_cast<size_t>(type)];
  auto& mutex = collections_mutex_[static_cast<size_t>(type)];
  {
    std::shared_lock<std::shared_mutex> lock(mutex);
    if (collections.find(collection_name) != collections.end()) {
      return;
    }
  }
  std::unique_lock<std::shared_mutex> lock(mutex);
  if (collections.find(collection_name) == collections.end()) {
    collections.try_emplace(std::string(collection_name));
  }
}

Collection* Storage::collection(Type type, std::string_view collection_name) {
  std::shared_lock<std::shared_mutex> lock(collections_mutex_[static_cast<size_t>(type)]);
  auto& collections = collections_[static_cast<size_t>(type)];
  auto iter = collections.find(collection_name);
  if (iter != collections.end()) {
    return &iter->second;
  }

  return nullptr;
}

} // namespace PersistentStorage
} // namespace Wge