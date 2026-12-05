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

#include <array>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <memory>
#include <shared_mutex>
#include <string>
#include <string_view>
#include <unordered_map>

#include "collection.h"

namespace Wge {
namespace PersistentStorage {
/**
 * The persistent storage is used to store the data that needs to be persisted across requests.
 * At this time it is only possible to have five types of collections: GLOBAL, RESOURCE, IP,
 * SESSION, USER.
 *
 * Production Envoy hardening:
 * - Bounded max_collections_per_type with O(1) LRU eviction to prevent OOM under key flooding.
 * - Bounded max_entries_per_collection with O(1) LRU eviction per Collection.
 * - Optional collection-level and entry-level monotonic TTL expiration with lazy + periodic sweep.
 * - Reference-counted getCollection() / getOrCreateCollection() returning std::shared_ptr so
 *   eviction never causes use-after-free on in-flight worker transactions.
 */
class Storage {
public:
  enum class Type { GLOBAL = 0, RESOURCE, IP, SESSION, USER, SizeOfType };

  using Clock = Collection::Clock;
  using TimePoint = Collection::TimePoint;

  struct Config {
    // Maximum number of collections retained per Storage::Type (0 = unlimited).
    size_t max_collections_per_type{0};
    // Maximum number of live KV entries (and sliding-window keys) per Collection (0 = unlimited).
    size_t max_entries_per_collection{0};
    // Default collection expiration TTL (0ms = no expiration).
    std::chrono::milliseconds collection_ttl{0};
    // Default per-entry expiration TTL applied to new entries in collections (0ms = no expiration).
    std::chrono::milliseconds default_entry_ttl{0};
  };

  struct Stats {
    uint64_t evicted_collections{0};
    uint64_t expired_collections{0};
  };

public:
  Storage() = default;
  explicit Storage(const Config& config);

  void loadFromFile(const std::string& file);
  void storeToFile(const std::string& file);

public:
  /**
   * Backwards-compatible collection creation API.
   */
  void initCollection(Type type, std::string_view collection_name);

  /**
   * Backwards-compatible raw pointer lookup API.
   * @note When concurrent collection eviction or collection TTL is enabled, prefer
   * getCollection() / getOrCreateCollection() which return an owning std::shared_ptr<Collection>.
   */
  Collection* collection(Type type, std::string_view collection_name);

  /**
   * Thread-safe reference-counted collection lookup. Returns nullptr if missing or expired.
   */
  std::shared_ptr<Collection> getCollection(Type type, std::string_view collection_name,
                                            TimePoint now = Clock::now());

  /**
   * Thread-safe reference-counted lookup-or-create. Reclaims expired collections and enforces
   * max_collections_per_type LRU eviction if configured.
   */
  std::shared_ptr<Collection> getOrCreateCollection(Type type, std::string_view collection_name,
                                                    TimePoint now = Clock::now());

  /**
   * Explicitly remove a collection by type and name.
   */
  bool eraseCollection(Type type, std::string_view collection_name);

  /**
   * Purge expired collections of the specified type (and expired entries inside live collections).
   * @return Total number of expired collections + expired entries removed.
   */
  size_t purgeExpired(Type type, TimePoint now = Clock::now());

  /**
   * Purge expired collections and entries across all storage types.
   */
  size_t purgeExpired(TimePoint now = Clock::now());

  /**
   * Return number of live (non-expired) collections for the specified type.
   */
  size_t collectionCount(Type type, TimePoint now = Clock::now()) const;

  /**
   * Dynamically update storage bounds and TTL configuration.
   */
  void setConfig(const Config& config);
  Config config() const;

  /**
   * Read eviction / expiration statistics counters.
   */
  Stats stats() const noexcept;

private:
  struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
  };

  struct CollectionNode {
    std::string name;
    std::shared_ptr<Collection> collection;
    TimePoint expires_at{TimePoint::max()};
  };

  using CollectionMap = std::unordered_map<std::string_view, std::list<CollectionNode>::iterator,
                                           TransparentStringHash, std::equal_to<>>;

  struct TypeShard {
    mutable std::shared_mutex mutex;
    // lru_list MUST be declared before index so index string_views are destroyed before list nodes.
    std::list<CollectionNode> lru_list;
    CollectionMap index;
    size_t expiring_count{0};
    uint32_t writes_since_sweep{0};
  };

  static constexpr uint32_t kSweepInterval = 64;

  static bool isValidType(Type type) noexcept {
    return static_cast<size_t>(type) < static_cast<size_t>(Type::SizeOfType);
  }

  static bool isExpired(TimePoint expires_at, TimePoint now) noexcept {
    return expires_at != TimePoint::max() && now >= expires_at;
  }

  static TimePoint computeExpiry(int64_t ttl_ms, TimePoint now) noexcept {
    if (ttl_ms <= 0) {
      return TimePoint::max();
    }
    constexpr int64_t kMaxDurMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(TimePoint::duration::max()).count();
    if (ttl_ms >= kMaxDurMs) {
      return TimePoint::max();
    }
    const auto ttl_dur =
        std::chrono::duration_cast<TimePoint::duration>(std::chrono::milliseconds{ttl_ms});
    if (now >= TimePoint{} && ttl_dur >= TimePoint::max() - now) {
      return TimePoint::max();
    }
    return now + ttl_dur;
  }

  void eraseNodeLocked(TypeShard& shard, CollectionMap::iterator iter);
  size_t sweepExpiredLocked(TypeShard& shard, TimePoint now);
  void evictIfNeededLocked(TypeShard& shard, size_t max_collections, TimePoint now);

private:
  std::array<TypeShard, static_cast<size_t>(Type::SizeOfType)> shards_;

  std::atomic<size_t> max_collections_per_type_{0};
  std::atomic<size_t> max_entries_per_collection_{0};
  std::atomic<int64_t> collection_ttl_ms_{0};
  std::atomic<int64_t> default_entry_ttl_ms_{0};

  std::atomic<uint64_t> evicted_collections_{0};
  std::atomic<uint64_t> expired_collections_{0};
};
} // namespace PersistentStorage
} // namespace Wge
