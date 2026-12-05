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
#include "storage.h"

#include <mutex>
#include <vector>

namespace Wge {
namespace PersistentStorage {

Storage::Storage(const Config& config)
    : max_collections_per_type_(config.max_collections_per_type),
      max_entries_per_collection_(config.max_entries_per_collection),
      collection_ttl_ms_(config.collection_ttl.count() > 0 ? config.collection_ttl.count() : 0),
      default_entry_ttl_ms_(config.default_entry_ttl.count() > 0 ? config.default_entry_ttl.count()
                                                                 : 0) {}

void Storage::loadFromFile(const std::string& file) {
  (void)file;
  // TODO: Implement
  throw "Not implemented!";
}

void Storage::storeToFile(const std::string& file) {
  (void)file;
  // TODO: Implement
  throw "Not implemented!";
}

void Storage::eraseNodeLocked(TypeShard& shard, CollectionMap::iterator iter) {
  auto list_it = iter->second;
  if (list_it->expires_at != TimePoint::max() && shard.expiring_count > 0) {
    --shard.expiring_count;
  }
  shard.index.erase(iter);
  shard.lru_list.erase(list_it);
}

size_t Storage::sweepExpiredLocked(TypeShard& shard, TimePoint now) {
  if (shard.expiring_count == 0) {
    return 0;
  }

  size_t removed = 0;
  for (auto it = shard.lru_list.begin(); it != shard.lru_list.end();) {
    if (isExpired(it->expires_at, now)) {
      auto map_it = shard.index.find(std::string_view(it->name));
      if (map_it != shard.index.end()) {
        shard.index.erase(map_it);
      }
      if (shard.expiring_count > 0) {
        --shard.expiring_count;
      }
      it = shard.lru_list.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }

  if (removed > 0) {
    expired_collections_.fetch_add(removed, std::memory_order_relaxed);
  }
  return removed;
}

void Storage::evictIfNeededLocked(TypeShard& shard, size_t max_collections, TimePoint now) {
  if (max_collections == 0 || shard.index.size() < max_collections) {
    return;
  }

  // Reclaim expired collections before evicting live ones.
  if (shard.expiring_count > 0) {
    sweepExpiredLocked(shard, now);
  }

  size_t evicted = 0;
  while (shard.index.size() >= max_collections && !shard.lru_list.empty()) {
    auto back_it = std::prev(shard.lru_list.end());
    auto map_it = shard.index.find(std::string_view(back_it->name));
    if (map_it != shard.index.end()) {
      eraseNodeLocked(shard, map_it);
    } else {
      if (back_it->expires_at != TimePoint::max() && shard.expiring_count > 0) {
        --shard.expiring_count;
      }
      shard.lru_list.erase(back_it);
    }
    ++evicted;
  }

  if (evicted > 0) {
    evicted_collections_.fetch_add(evicted, std::memory_order_relaxed);
  }
}

void Storage::initCollection(Type type, std::string_view collection_name) {
  (void)getOrCreateCollection(type, collection_name, Clock::now());
}

Collection* Storage::collection(Type type, std::string_view collection_name) {
  return getCollection(type, collection_name, Clock::now()).get();
}

std::shared_ptr<Collection> Storage::getCollection(Type type, std::string_view collection_name,
                                                   TimePoint now) {
  if (!isValidType(type)) {
    return nullptr;
  }

  auto& shard = shards_[static_cast<size_t>(type)];
  const size_t max_cols = max_collections_per_type_.load(std::memory_order_acquire);

  if (max_cols == 0) {
    bool expired_hit = false;
    {
      std::shared_lock<std::shared_mutex> slock(shard.mutex);
      auto iter = shard.index.find(collection_name);
      if (iter == shard.index.end()) {
        return nullptr;
      }
      if (!isExpired(iter->second->expires_at, now)) {
        return iter->second->collection;
      }
      expired_hit = true;
    }

    if (expired_hit) {
      std::unique_lock<std::shared_mutex> ulock(shard.mutex);
      auto iter = shard.index.find(collection_name);
      if (iter == shard.index.end()) {
        return nullptr;
      }
      if (isExpired(iter->second->expires_at, now)) {
        eraseNodeLocked(shard, iter);
        expired_collections_.fetch_add(1, std::memory_order_relaxed);
        return nullptr;
      }
      return iter->second->collection;
    }
    return nullptr;
  }

  // LRU tracking active: acquire exclusive lock to promote hit to MRU.
  std::unique_lock<std::shared_mutex> ulock(shard.mutex);
  auto iter = shard.index.find(collection_name);
  if (iter == shard.index.end()) {
    return nullptr;
  }
  auto list_it = iter->second;
  if (isExpired(list_it->expires_at, now)) {
    eraseNodeLocked(shard, iter);
    expired_collections_.fetch_add(1, std::memory_order_relaxed);
    return nullptr;
  }

  shard.lru_list.splice(shard.lru_list.begin(), shard.lru_list, list_it);
  return list_it->collection;
}

std::shared_ptr<Collection>
Storage::getOrCreateCollection(Type type, std::string_view collection_name, TimePoint now) {
  if (!isValidType(type)) {
    return nullptr;
  }

  auto& shard = shards_[static_cast<size_t>(type)];
  const size_t max_cols = max_collections_per_type_.load(std::memory_order_acquire);
  const int64_t col_ttl_ms = collection_ttl_ms_.load(std::memory_order_acquire);

  // Lock-friendly fast path when unbounded and non-expiring.
  if (max_cols == 0 && col_ttl_ms == 0) {
    std::shared_lock<std::shared_mutex> slock(shard.mutex);
    auto iter = shard.index.find(collection_name);
    if (iter != shard.index.end() && !isExpired(iter->second->expires_at, now)) {
      return iter->second->collection;
    }
  }

  std::unique_lock<std::shared_mutex> ulock(shard.mutex);
  // Reload limits after acquiring exclusive lock so concurrent setConfig() updates take effect.
  const size_t locked_max_cols = max_collections_per_type_.load(std::memory_order_acquire);
  const int64_t locked_col_ttl_ms = collection_ttl_ms_.load(std::memory_order_acquire);

  if (shard.expiring_count > 0 && ++shard.writes_since_sweep >= kSweepInterval) {
    shard.writes_since_sweep = 0;
    sweepExpiredLocked(shard, now);
  }

  auto iter = shard.index.find(collection_name);
  if (iter != shard.index.end()) {
    auto list_it = iter->second;
    if (isExpired(list_it->expires_at, now)) {
      eraseNodeLocked(shard, iter);
      expired_collections_.fetch_add(1, std::memory_order_relaxed);
    } else {
      shard.lru_list.splice(shard.lru_list.begin(), shard.lru_list, list_it);
      if (locked_col_ttl_ms > 0) {
        if (list_it->expires_at == TimePoint::max()) {
          ++shard.expiring_count;
        }
        list_it->expires_at = computeExpiry(locked_col_ttl_ms, now);
      }
      return list_it->collection;
    }
  }

  evictIfNeededLocked(shard, locked_max_cols, now);

  const size_t max_entries = max_entries_per_collection_.load(std::memory_order_acquire);
  const int64_t entry_ttl_ms = default_entry_ttl_ms_.load(std::memory_order_acquire);
  auto col = std::make_shared<Collection>(std::string(collection_name), max_entries,
                                          std::chrono::milliseconds{entry_ttl_ms});
  const TimePoint expires_at = computeExpiry(locked_col_ttl_ms, now);

  shard.lru_list.emplace_front(CollectionNode{std::string(collection_name), col, expires_at});
  auto list_it = shard.lru_list.begin();
  shard.index.emplace(std::string_view(list_it->name), list_it);
  if (expires_at != TimePoint::max()) {
    ++shard.expiring_count;
  }

  return col;
}

bool Storage::eraseCollection(Type type, std::string_view collection_name) {
  if (!isValidType(type)) {
    return false;
  }

  auto& shard = shards_[static_cast<size_t>(type)];
  std::unique_lock<std::shared_mutex> ulock(shard.mutex);
  auto iter = shard.index.find(collection_name);
  if (iter == shard.index.end()) {
    return false;
  }
  eraseNodeLocked(shard, iter);
  return true;
}

size_t Storage::purgeExpired(Type type, TimePoint now) {
  if (!isValidType(type)) {
    return 0;
  }

  auto& shard = shards_[static_cast<size_t>(type)];
  size_t removed = 0;
  std::vector<std::shared_ptr<Collection>> live_collections;

  {
    std::unique_lock<std::shared_mutex> ulock(shard.mutex);
    removed += sweepExpiredLocked(shard, now);
    live_collections.reserve(shard.lru_list.size());
    for (const auto& node : shard.lru_list) {
      live_collections.push_back(node.collection);
    }
  }

  for (const auto& col : live_collections) {
    removed += col->purgeExpired(now);
  }
  return removed;
}

size_t Storage::purgeExpired(TimePoint now) {
  size_t removed = 0;
  for (size_t i = 0; i < static_cast<size_t>(Type::SizeOfType); ++i) {
    removed += purgeExpired(static_cast<Type>(i), now);
  }
  return removed;
}

size_t Storage::collectionCount(Type type, TimePoint now) const {
  if (!isValidType(type)) {
    return 0;
  }

  const auto& shard = shards_[static_cast<size_t>(type)];
  std::shared_lock<std::shared_mutex> slock(shard.mutex);
  if (shard.expiring_count == 0) {
    return shard.index.size();
  }

  size_t count = 0;
  for (const auto& node : shard.lru_list) {
    if (!isExpired(node.expires_at, now)) {
      ++count;
    }
  }
  return count;
}

void Storage::setConfig(const Config& config) {
  max_collections_per_type_.store(config.max_collections_per_type, std::memory_order_release);
  max_entries_per_collection_.store(config.max_entries_per_collection, std::memory_order_release);
  collection_ttl_ms_.store(config.collection_ttl.count() > 0 ? config.collection_ttl.count() : 0,
                           std::memory_order_release);
  default_entry_ttl_ms_.store(
      config.default_entry_ttl.count() > 0 ? config.default_entry_ttl.count() : 0,
      std::memory_order_release);

  const auto now = Clock::now();
  for (auto& shard : shards_) {
    std::vector<std::shared_ptr<Collection>> live_collections;
    {
      std::unique_lock<std::shared_mutex> ulock(shard.mutex);
      if (config.max_collections_per_type > 0 &&
          shard.index.size() > config.max_collections_per_type) {
        if (shard.expiring_count > 0) {
          sweepExpiredLocked(shard, now);
        }
        size_t evicted = 0;
        while (shard.index.size() > config.max_collections_per_type && !shard.lru_list.empty()) {
          auto back_it = std::prev(shard.lru_list.end());
          auto map_it = shard.index.find(std::string_view(back_it->name));
          if (map_it != shard.index.end()) {
            eraseNodeLocked(shard, map_it);
          } else {
            shard.lru_list.erase(back_it);
          }
          ++evicted;
        }
        if (evicted > 0) {
          evicted_collections_.fetch_add(evicted, std::memory_order_relaxed);
        }
      }

      live_collections.reserve(shard.lru_list.size());
      for (const auto& node : shard.lru_list) {
        live_collections.push_back(node.collection);
      }
    }

    for (const auto& col : live_collections) {
      col->setMaxEntries(config.max_entries_per_collection);
      col->setDefaultEntryTtl(config.default_entry_ttl);
    }
  }
}

Storage::Config Storage::config() const {
  return Config{max_collections_per_type_.load(std::memory_order_acquire),
                max_entries_per_collection_.load(std::memory_order_acquire),
                std::chrono::milliseconds{collection_ttl_ms_.load(std::memory_order_acquire)},
                std::chrono::milliseconds{default_entry_ttl_ms_.load(std::memory_order_acquire)}};
}

Storage::Stats Storage::stats() const noexcept {
  return Stats{evicted_collections_.load(std::memory_order_relaxed),
               expired_collections_.load(std::memory_order_relaxed)};
}

} // namespace PersistentStorage
} // namespace Wge
