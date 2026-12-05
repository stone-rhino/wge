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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <functional>
#include <list>
#include <mutex>
#include <string>
#include <string_view>
#include <unordered_map>
#include <variant>

#include "../common/evaluate_result.h"

namespace Wge {
namespace PersistentStorage {
class Collection {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;
  using StoredVariant = std::variant<std::monostate, int64_t, std::string>;

  struct SlidingWindowResult {
    double estimated_count{0.0};
    uint64_t current_window_count{0};
    uint64_t previous_window_count{0};
    bool exceeded{false};
  };

public:
  Collection();
  explicit Collection(std::string key, size_t max_entries = 0,
                      std::chrono::milliseconds default_entry_ttl = std::chrono::milliseconds{0});

public:
  /**
   * Set a key/value pair in the collection using the collection's default entry TTL.
   * @param key The key to set
   * @param value The value to set
   */
  void set(const std::string& key, const Common::Variant& value);

  /**
   * Set a key/value pair in the collection with an explicit TTL.
   * @param key The key to set
   * @param value The value to set
   * @param ttl Time-to-live for this entry; <= 0ms means no expiration
   * @param now Monotonic timestamp for deterministic expiration calculation
   */
  void set(const std::string& key, const Common::Variant& value, std::chrono::milliseconds ttl,
           TimePoint now = Clock::now());

  /**
   * Update the expiration TTL of an existing non-expired entry.
   * @param key The key whose TTL should be updated
   * @param ttl New TTL from `now`; <= 0ms removes expiration
   * @param now Monotonic timestamp
   * @return true if the key existed and was not expired, false otherwise
   */
  bool setExpire(std::string_view key, std::chrono::milliseconds ttl, TimePoint now = Clock::now());

  /**
   * Atomically increment an integer entry (initializing to `delta` if missing, expired, or
   * non-integer).
   * @param key The key to increment
   * @param delta Amount to add (may be negative)
   * @param ttl Optional TTL; if > 0ms sets/refreshes expiry, if 0ms uses default_entry_ttl
   * @param now Monotonic timestamp
   * @return The resulting integer value
   */
  int64_t increment(const std::string& key, int64_t delta = 1,
                    std::chrono::milliseconds ttl = std::chrono::milliseconds{0},
                    TimePoint now = Clock::now());

  /**
   * Remove a key from the collection.
   * @param key The key to remove
   * @return true if the key was present and removed
   */
  bool erase(std::string_view key);

  /**
   * Get a value from the collection by key (lazily expires stale entries and updates LRU).
   * @param key Specifies the key to get
   * @return An owned copy of the value associated with the key, or std::monostate if missing or
   * expired
   */
  StoredVariant get(std::string_view key) const;

  /**
   * Deterministic-clock variant of get().
   */
  StoredVariant getAt(std::string_view key, TimePoint now) const;

  /**
   * Get the number of live (non-expired) key/value pairs in the collection.
   * @return The number of key/value pairs in the collection.
   */
  size_t size() const;

  /**
   * Deterministic-clock variant of size().
   */
  size_t sizeAt(TimePoint now) const;

  /**
   * Purge all expired entries (both KV entries and stale sliding windows).
   * @param now Monotonic timestamp
   * @return Number of expired entries removed
   */
  size_t purgeExpired(TimePoint now = Clock::now());

  /**
   * Iterate over all live (non-expired) key/value pairs in the collection.
   * @param func A function to call for each key/value pair. The function should return true to
   * continue iterating, or false to stop.
   */
  void travel(std::function<bool(const std::string&, const Common::Variant&)> func) const;

  /**
   * Deterministic-clock variant of travel().
   */
  void travelAt(std::function<bool(const std::string&, const Common::Variant&)> func,
                TimePoint now) const;

  // Sliding-window rate-limit / counter helpers (O(1) time & memory per key)
public:
  /**
   * Record `delta` events in a two-bucket sliding window counter for `key`.
   * @param key Counter key
   * @param window_size Window duration (must be > 0ms)
   * @param limit Optional threshold; if > 0, result.exceeded is true when estimated_count > limit
   * @param delta Number of events to add (default 1)
   * @param now Monotonic timestamp
   * @return Current sliding window estimate and bucket counts
   */
  SlidingWindowResult incrementSlidingWindow(std::string_view key,
                                             std::chrono::milliseconds window_size,
                                             uint64_t limit = 0, uint64_t delta = 1,
                                             TimePoint now = Clock::now());

  /**
   * Read the current sliding window estimated count without mutating the count.
   * @param key Counter key
   * @param window_size Window duration (must be > 0ms)
   * @param now Monotonic timestamp
   * @return Estimated event count across the sliding window, or 0.0 if absent/expired
   */
  double getSlidingWindowCount(std::string_view key, std::chrono::milliseconds window_size,
                               TimePoint now = Clock::now()) const;

  // Bounded capacity & TTL configuration
public:
  /**
   * Configure maximum live KV entries (and sliding window keys) retained by this collection.
   * 0 means unlimited (backwards-compatible default). If shrinking below current size, excess
   * least-recently-used entries are immediately evicted.
   */
  void setMaxEntries(size_t max_entries);
  size_t maxEntries() const noexcept { return max_entries_.load(std::memory_order_acquire); }

  /**
   * Configure default per-entry TTL for calls to set(key, value). 0ms means no expiration.
   */
  void setDefaultEntryTtl(std::chrono::milliseconds ttl) noexcept {
    default_entry_ttl_ms_.store(ttl.count() > 0 ? ttl.count() : 0, std::memory_order_release);
  }
  std::chrono::milliseconds defaultEntryTtl() const noexcept {
    return std::chrono::milliseconds{default_entry_ttl_ms_.load(std::memory_order_acquire)};
  }

  uint64_t evictedCount() const noexcept { return evicted_count_.load(std::memory_order_relaxed); }
  uint64_t expiredCount() const noexcept { return expired_count_.load(std::memory_order_relaxed); }

  // Built-in attributes
public:
  /**
   * Get timestamp of the creation of the collection.
   * @return The number of seconds since 1970/1/1
   */
  time_t createTime() const;

  /**
   * Check whether the collection is new.
   * @return True if the collection is new (not yet persisted) otherwise returns false.
   */
  bool isNew() const;

  /**
   * @return The value of the initcol variable
   */
  const std::string& key() const;

  /**
   * Get timestamp of the last update to the collection.
   * @return The number of seconds since 1970/1/1
   */
  time_t lastUpdateTime() const;

  /**
   * date/time in seconds when the collection will be updated on disk from memory (if no other
   * updates occur). This variable may be set if you wish to specify an explicit expiration time
   * (default is 3600 seconds). The TIMEOUT is updated every time that the values of an entry is
   * changed.
   */
  uint32_t timeout() const;
  void setTimeout(uint32_t timeout_sec);

  /**
   * @return How many times the collection has been updated since creation.
   */
  uint64_t updateCounter() const;

  /**
   * @return The average rate updates per minute since creation.
   */
  uint64_t updateRate() const;

private:
  struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
  };

  struct EntryNode {
    std::string key;
    StoredVariant value;
    TimePoint expires_at{TimePoint::max()};
  };

  struct SlidingWindowNode {
    std::string key;
    int64_t window_index{0};
    uint64_t current_count{0};
    uint64_t previous_count{0};
    TimePoint expires_at{TimePoint::max()};
  };

  using KvMap = std::unordered_map<std::string_view, std::list<EntryNode>::iterator,
                                   TransparentStringHash, std::equal_to<>>;
  using WindowMap = std::unordered_map<std::string_view, std::list<SlidingWindowNode>::iterator,
                                       TransparentStringHash, std::equal_to<>>;

  static constexpr uint32_t kSweepInterval = 64;

  static bool isExpired(TimePoint expires_at, TimePoint now) noexcept {
    return expires_at != TimePoint::max() && now >= expires_at;
  }

  static TimePoint computeExpiry(std::chrono::milliseconds ttl, TimePoint now) noexcept {
    if (ttl.count() <= 0) {
      return TimePoint::max();
    }
    constexpr int64_t kMaxDurMs =
        std::chrono::duration_cast<std::chrono::milliseconds>(TimePoint::duration::max()).count();
    if (ttl.count() >= kMaxDurMs) {
      return TimePoint::max();
    }
    const auto ttl_dur = std::chrono::duration_cast<TimePoint::duration>(ttl);
    if (now >= TimePoint{} && ttl_dur >= TimePoint::max() - now) {
      return TimePoint::max();
    }
    return now + ttl_dur;
  }

  void eraseKvLocked(KvMap::iterator iter) const;
  size_t sweepExpiredKvLocked(TimePoint now) const;
  void evictKvIfNeededLocked(size_t max_entries, TimePoint now);

  void eraseWindowLocked(WindowMap::iterator iter) const;
  size_t sweepExpiredWindowsLocked(TimePoint now) const;
  void evictWindowsIfNeededLocked(size_t max_entries, TimePoint now);

private:
  std::string key_;
  time_t create_time_{0};
  bool is_new_{true};
  time_t last_update_time_{0};
  uint32_t timeout_{3600};
  uint64_t update_counter_{0};

  std::atomic<size_t> max_entries_{0};
  std::atomic<int64_t> default_entry_ttl_ms_{0};
  mutable std::atomic<uint64_t> evicted_count_{0};
  mutable std::atomic<uint64_t> expired_count_{0};

  // Declaration order matters: lru_list_ owns the std::string keys referenced by kv_ string_views,
  // so lru_list_ MUST be declared before kv_ (destroyed after kv_).
  mutable std::list<EntryNode> lru_list_;
  mutable KvMap kv_;
  mutable size_t expiring_entry_count_{0};
  uint32_t write_ops_since_sweep_{0};
  mutable std::mutex kv_mutex_;

  // Separate lock and LRU list for sliding-window rate-limit counters.
  mutable std::list<SlidingWindowNode> window_lru_;
  mutable WindowMap windows_;
  uint32_t window_ops_since_sweep_{0};
  mutable std::mutex window_mutex_;
};
} // namespace PersistentStorage
} // namespace Wge
