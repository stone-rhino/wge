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
#include "collection.h"

#include <ctime>
#include <limits>
#include <utility>

namespace Wge {
namespace PersistentStorage {

namespace {
int64_t saturatingAdd(int64_t a, int64_t b) noexcept {
  if (b > 0 && a > std::numeric_limits<int64_t>::max() - b) {
    return std::numeric_limits<int64_t>::max();
  }
  if (b < 0 && a < std::numeric_limits<int64_t>::min() - b) {
    return std::numeric_limits<int64_t>::min();
  }
  return a + b;
}

uint64_t saturatingAddU64(uint64_t a, uint64_t b) noexcept {
  if (a > std::numeric_limits<uint64_t>::max() - b) {
    return std::numeric_limits<uint64_t>::max();
  }
  return a + b;
}

void computeWindowBucket(Collection::TimePoint now, int64_t window_ms, int64_t& cur_idx,
                         int64_t& offset_ms) noexcept {
  const int64_t now_ms =
      std::chrono::duration_cast<std::chrono::milliseconds>(now.time_since_epoch()).count();
  cur_idx = (now_ms >= 0) ? (now_ms / window_ms) : ((now_ms - window_ms + 1) / window_ms);
  offset_ms = now_ms - cur_idx * window_ms;
}
} // namespace

Collection::Collection() : create_time_(::time(nullptr)), last_update_time_(create_time_) {}

Collection::Collection(std::string key, size_t max_entries,
                       std::chrono::milliseconds default_entry_ttl)
    : key_(std::move(key)), create_time_(::time(nullptr)), last_update_time_(create_time_),
      max_entries_(max_entries),
      default_entry_ttl_ms_(default_entry_ttl.count() > 0 ? default_entry_ttl.count() : 0) {}

void Collection::eraseKvLocked(KvMap::iterator iter) const {
  auto list_it = iter->second;
  if (list_it->expires_at != TimePoint::max() && expiring_entry_count_ > 0) {
    --expiring_entry_count_;
  }
  kv_.erase(iter);
  lru_list_.erase(list_it);
}

size_t Collection::sweepExpiredKvLocked(TimePoint now) const {
  if (expiring_entry_count_ == 0) {
    return 0;
  }

  size_t removed = 0;
  for (auto it = lru_list_.begin(); it != lru_list_.end();) {
    if (isExpired(it->expires_at, now)) {
      auto map_it = kv_.find(std::string_view(it->key));
      if (map_it != kv_.end()) {
        kv_.erase(map_it);
      }
      if (expiring_entry_count_ > 0) {
        --expiring_entry_count_;
      }
      it = lru_list_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }

  if (removed > 0) {
    expired_count_.fetch_add(removed, std::memory_order_relaxed);
  }
  return removed;
}

void Collection::evictKvIfNeededLocked(size_t max_entries, TimePoint now) {
  if (max_entries == 0 || kv_.size() < max_entries) {
    return;
  }

  // Reclaim expired entries before evicting live ones.
  if (expiring_entry_count_ > 0) {
    sweepExpiredKvLocked(now);
  }

  size_t evicted = 0;
  while (kv_.size() >= max_entries && !lru_list_.empty()) {
    auto back_it = std::prev(lru_list_.end());
    auto map_it = kv_.find(std::string_view(back_it->key));
    if (map_it != kv_.end()) {
      eraseKvLocked(map_it);
    } else {
      if (back_it->expires_at != TimePoint::max() && expiring_entry_count_ > 0) {
        --expiring_entry_count_;
      }
      lru_list_.erase(back_it);
    }
    ++evicted;
  }

  if (evicted > 0) {
    evicted_count_.fetch_add(evicted, std::memory_order_relaxed);
  }
}

void Collection::eraseWindowLocked(WindowMap::iterator iter) const {
  auto list_it = iter->second;
  windows_.erase(iter);
  window_lru_.erase(list_it);
}

size_t Collection::sweepExpiredWindowsLocked(TimePoint now) const {
  size_t removed = 0;
  for (auto it = window_lru_.begin(); it != window_lru_.end();) {
    if (isExpired(it->expires_at, now)) {
      auto map_it = windows_.find(std::string_view(it->key));
      if (map_it != windows_.end()) {
        windows_.erase(map_it);
      }
      it = window_lru_.erase(it);
      ++removed;
    } else {
      ++it;
    }
  }
  if (removed > 0) {
    expired_count_.fetch_add(removed, std::memory_order_relaxed);
  }
  return removed;
}

void Collection::evictWindowsIfNeededLocked(size_t max_entries, TimePoint now) {
  if (max_entries == 0 || windows_.size() < max_entries) {
    return;
  }

  sweepExpiredWindowsLocked(now);

  size_t evicted = 0;
  while (windows_.size() >= max_entries && !window_lru_.empty()) {
    auto back_it = std::prev(window_lru_.end());
    auto map_it = windows_.find(std::string_view(back_it->key));
    if (map_it != windows_.end()) {
      eraseWindowLocked(map_it);
    } else {
      window_lru_.erase(back_it);
    }
    ++evicted;
  }

  if (evicted > 0) {
    evicted_count_.fetch_add(evicted, std::memory_order_relaxed);
  }
}

void Collection::set(const std::string& key, const Common::Variant& value) {
  const auto ttl = defaultEntryTtl();
  set(key, value, ttl, Clock::now());
}

void Collection::set(const std::string& key, const Common::Variant& value,
                     std::chrono::milliseconds ttl, TimePoint now) {
  std::lock_guard<std::mutex> lock(kv_mutex_);

  StoredVariant stored_value;
  if (IS_INT_VARIANT(value)) {
    stored_value = std::get<int64_t>(value);
  } else if (IS_STRING_VIEW_VARIANT(value)) {
    stored_value = std::string(std::get<std::string_view>(value));
  }

  const TimePoint new_expiry = computeExpiry(ttl, now);
  if (expiring_entry_count_ > 0 && ++write_ops_since_sweep_ >= kSweepInterval) {
    write_ops_since_sweep_ = 0;
    sweepExpiredKvLocked(now);
  }

  auto iter = kv_.find(std::string_view(key));
  if (iter != kv_.end()) {
    auto list_it = iter->second;
    const bool had_expiry = (list_it->expires_at != TimePoint::max());
    const bool has_expiry = (new_expiry != TimePoint::max());
    if (had_expiry && !has_expiry && expiring_entry_count_ > 0) {
      --expiring_entry_count_;
    } else if (!had_expiry && has_expiry) {
      ++expiring_entry_count_;
    }
    list_it->value = std::move(stored_value);
    list_it->expires_at = new_expiry;
    lru_list_.splice(lru_list_.begin(), lru_list_, list_it);
  } else {
    const size_t limit = max_entries_.load(std::memory_order_acquire);
    evictKvIfNeededLocked(limit, now);
    lru_list_.emplace_front(EntryNode{key, std::move(stored_value), new_expiry});
    auto list_it = lru_list_.begin();
    kv_.emplace(std::string_view(list_it->key), list_it);
    if (new_expiry != TimePoint::max()) {
      ++expiring_entry_count_;
    }
  }

  last_update_time_ = ::time(nullptr);
  ++update_counter_;
  is_new_ = false;
}

bool Collection::setExpire(std::string_view key, std::chrono::milliseconds ttl, TimePoint now) {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  auto iter = kv_.find(key);
  if (iter == kv_.end()) {
    return false;
  }

  auto list_it = iter->second;
  if (isExpired(list_it->expires_at, now)) {
    eraseKvLocked(iter);
    expired_count_.fetch_add(1, std::memory_order_relaxed);
    return false;
  }

  const TimePoint new_expiry = computeExpiry(ttl, now);
  const bool had_expiry = (list_it->expires_at != TimePoint::max());
  const bool has_expiry = (new_expiry != TimePoint::max());
  if (had_expiry && !has_expiry && expiring_entry_count_ > 0) {
    --expiring_entry_count_;
  } else if (!had_expiry && has_expiry) {
    ++expiring_entry_count_;
  }
  list_it->expires_at = new_expiry;
  lru_list_.splice(lru_list_.begin(), lru_list_, list_it);
  return true;
}

int64_t Collection::increment(const std::string& key, int64_t delta, std::chrono::milliseconds ttl,
                              TimePoint now) {
  std::lock_guard<std::mutex> lock(kv_mutex_);

  if (expiring_entry_count_ > 0 && ++write_ops_since_sweep_ >= kSweepInterval) {
    write_ops_since_sweep_ = 0;
    sweepExpiredKvLocked(now);
  }

  int64_t result = delta;
  auto iter = kv_.find(std::string_view(key));
  if (iter != kv_.end()) {
    auto list_it = iter->second;
    if (isExpired(list_it->expires_at, now)) {
      eraseKvLocked(iter);
      expired_count_.fetch_add(1, std::memory_order_relaxed);
      iter = kv_.end();
    } else {
      int64_t current =
          std::holds_alternative<int64_t>(list_it->value) ? std::get<int64_t>(list_it->value) : 0;
      result = saturatingAdd(current, delta);
      list_it->value = result;
      if (ttl.count() > 0) {
        if (list_it->expires_at == TimePoint::max()) {
          ++expiring_entry_count_;
        }
        list_it->expires_at = computeExpiry(ttl, now);
      }
      lru_list_.splice(lru_list_.begin(), lru_list_, list_it);
    }
  }

  if (iter == kv_.end()) {
    const auto effective_ttl = (ttl.count() > 0) ? ttl : defaultEntryTtl();
    const TimePoint new_expiry = computeExpiry(effective_ttl, now);
    const size_t limit = max_entries_.load(std::memory_order_acquire);
    evictKvIfNeededLocked(limit, now);
    lru_list_.emplace_front(EntryNode{key, result, new_expiry});
    auto list_it = lru_list_.begin();
    kv_.emplace(std::string_view(list_it->key), list_it);
    if (new_expiry != TimePoint::max()) {
      ++expiring_entry_count_;
    }
  }

  last_update_time_ = ::time(nullptr);
  ++update_counter_;
  is_new_ = false;
  return result;
}

bool Collection::erase(std::string_view key) {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  auto iter = kv_.find(key);
  if (iter == kv_.end()) {
    return false;
  }
  eraseKvLocked(iter);
  return true;
}

Collection::StoredVariant Collection::get(std::string_view key) const {
  return getAt(key, Clock::now());
}

Collection::StoredVariant Collection::getAt(std::string_view key, TimePoint now) const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  auto iter = kv_.find(key);
  if (iter == kv_.end()) {
    return std::monostate{};
  }

  auto list_it = iter->second;
  if (isExpired(list_it->expires_at, now)) {
    eraseKvLocked(iter);
    expired_count_.fetch_add(1, std::memory_order_relaxed);
    return std::monostate{};
  }

  lru_list_.splice(lru_list_.begin(), lru_list_, list_it);
  return list_it->value;
}

size_t Collection::size() const { return sizeAt(Clock::now()); }

size_t Collection::sizeAt(TimePoint now) const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  if (expiring_entry_count_ > 0) {
    sweepExpiredKvLocked(now);
  }
  return kv_.size();
}

size_t Collection::purgeExpired(TimePoint now) {
  size_t removed = 0;
  {
    std::lock_guard<std::mutex> lock(kv_mutex_);
    removed += sweepExpiredKvLocked(now);
  }
  {
    std::lock_guard<std::mutex> lock(window_mutex_);
    removed += sweepExpiredWindowsLocked(now);
  }
  return removed;
}

void Collection::travel(
    std::function<bool(const std::string&, const Common::Variant&)> func) const {
  travelAt(std::move(func), Clock::now());
}

void Collection::travelAt(std::function<bool(const std::string&, const Common::Variant&)> func,
                          TimePoint now) const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  if (expiring_entry_count_ > 0) {
    sweepExpiredKvLocked(now);
  }

  for (const auto& node : lru_list_) {
    Common::Variant view_variant;
    if (std::holds_alternative<int64_t>(node.value)) {
      view_variant = std::get<int64_t>(node.value);
    } else if (std::holds_alternative<std::string>(node.value)) {
      view_variant = std::string_view(std::get<std::string>(node.value));
    }
    if (!func(node.key, view_variant)) {
      break;
    }
  }
}

Collection::SlidingWindowResult
Collection::incrementSlidingWindow(std::string_view key, std::chrono::milliseconds window_size,
                                   uint64_t limit, uint64_t delta, TimePoint now) {
  if (window_size.count() <= 0) {
    return {};
  }

  const int64_t window_ms = window_size.count();
  int64_t cur_idx = 0;
  int64_t offset_ms = 0;
  computeWindowBucket(now, window_ms, cur_idx, offset_ms);

  std::lock_guard<std::mutex> lock(window_mutex_);
  if (++window_ops_since_sweep_ >= kSweepInterval) {
    window_ops_since_sweep_ = 0;
    sweepExpiredWindowsLocked(now);
  }

  const auto window_ttl = (window_size.count() > std::numeric_limits<int64_t>::max() / 2)
                              ? std::chrono::milliseconds::max()
                              : (window_size * 2);
  const TimePoint window_expiry = computeExpiry(window_ttl, now);

  std::list<SlidingWindowNode>::iterator list_it;
  auto iter = windows_.find(key);
  if (iter != windows_.end()) {
    list_it = iter->second;
    if (cur_idx == list_it->window_index) {
      list_it->current_count = saturatingAddU64(list_it->current_count, delta);
    } else if (cur_idx == list_it->window_index + 1) {
      list_it->previous_count = list_it->current_count;
      list_it->current_count = delta;
      list_it->window_index = cur_idx;
    } else {
      list_it->previous_count = 0;
      list_it->current_count = delta;
      list_it->window_index = cur_idx;
    }
    list_it->expires_at = window_expiry;
    window_lru_.splice(window_lru_.begin(), window_lru_, list_it);
  } else {
    const size_t max_entries = max_entries_.load(std::memory_order_acquire);
    evictWindowsIfNeededLocked(max_entries, now);
    window_lru_.emplace_front(
        SlidingWindowNode{std::string(key), cur_idx, delta, 0, window_expiry});
    list_it = window_lru_.begin();
    windows_.emplace(std::string_view(list_it->key), list_it);
  }

  const double prev_weight =
      1.0 - (static_cast<double>(offset_ms) / static_cast<double>(window_ms));
  const double estimated = static_cast<double>(list_it->previous_count) * prev_weight +
                           static_cast<double>(list_it->current_count);
  const bool exceeded = (limit > 0) && (estimated > static_cast<double>(limit));

  return SlidingWindowResult{estimated, list_it->current_count, list_it->previous_count, exceeded};
}

double Collection::getSlidingWindowCount(std::string_view key,
                                         std::chrono::milliseconds window_size,
                                         TimePoint now) const {
  if (window_size.count() <= 0) {
    return 0.0;
  }

  const int64_t window_ms = window_size.count();
  int64_t cur_idx = 0;
  int64_t offset_ms = 0;
  computeWindowBucket(now, window_ms, cur_idx, offset_ms);

  std::lock_guard<std::mutex> lock(window_mutex_);
  auto iter = windows_.find(key);
  if (iter == windows_.end()) {
    return 0.0;
  }

  auto list_it = iter->second;
  if (isExpired(list_it->expires_at, now)) {
    eraseWindowLocked(iter);
    expired_count_.fetch_add(1, std::memory_order_relaxed);
    return 0.0;
  }

  uint64_t prev_count = 0;
  uint64_t cur_count = 0;
  if (cur_idx == list_it->window_index) {
    prev_count = list_it->previous_count;
    cur_count = list_it->current_count;
  } else if (cur_idx == list_it->window_index + 1) {
    prev_count = list_it->current_count;
    cur_count = 0;
  } else {
    eraseWindowLocked(iter);
    expired_count_.fetch_add(1, std::memory_order_relaxed);
    return 0.0;
  }

  const double prev_weight =
      1.0 - (static_cast<double>(offset_ms) / static_cast<double>(window_ms));
  return static_cast<double>(prev_count) * prev_weight + static_cast<double>(cur_count);
}

void Collection::setMaxEntries(size_t max_entries) {
  max_entries_.store(max_entries, std::memory_order_release);
  if (max_entries == 0) {
    return;
  }

  const auto now = Clock::now();
  {
    std::lock_guard<std::mutex> lock(kv_mutex_);
    if (kv_.size() > max_entries) {
      if (expiring_entry_count_ > 0) {
        sweepExpiredKvLocked(now);
      }
      size_t evicted = 0;
      while (kv_.size() > max_entries && !lru_list_.empty()) {
        auto back_it = std::prev(lru_list_.end());
        auto map_it = kv_.find(std::string_view(back_it->key));
        if (map_it != kv_.end()) {
          eraseKvLocked(map_it);
        } else {
          lru_list_.erase(back_it);
        }
        ++evicted;
      }
      if (evicted > 0) {
        evicted_count_.fetch_add(evicted, std::memory_order_relaxed);
      }
    }
  }
  {
    std::lock_guard<std::mutex> lock(window_mutex_);
    if (windows_.size() > max_entries) {
      sweepExpiredWindowsLocked(now);
      size_t evicted = 0;
      while (windows_.size() > max_entries && !window_lru_.empty()) {
        auto back_it = std::prev(window_lru_.end());
        auto map_it = windows_.find(std::string_view(back_it->key));
        if (map_it != windows_.end()) {
          eraseWindowLocked(map_it);
        } else {
          window_lru_.erase(back_it);
        }
        ++evicted;
      }
      if (evicted > 0) {
        evicted_count_.fetch_add(evicted, std::memory_order_relaxed);
      }
    }
  }
}

time_t Collection::createTime() const { return create_time_; }

bool Collection::isNew() const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  return is_new_;
}

const std::string& Collection::key() const { return key_; }

time_t Collection::lastUpdateTime() const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  return last_update_time_;
}

uint32_t Collection::timeout() const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  return timeout_;
}

void Collection::setTimeout(uint32_t timeout_sec) {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  timeout_ = timeout_sec;
}

uint64_t Collection::updateCounter() const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  return update_counter_;
}

uint64_t Collection::updateRate() const {
  std::lock_guard<std::mutex> lock(kv_mutex_);
  const time_t elapsed = ::time(nullptr) - create_time_;
  if (elapsed <= 0) {
    return update_counter_;
  }
  return (update_counter_ * 60) / static_cast<uint64_t>(elapsed);
}

} // namespace PersistentStorage
} // namespace Wge
