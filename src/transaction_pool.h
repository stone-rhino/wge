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
#include <cstddef>
#include <cstdint>
#include <mutex>
#include <utility>
#include <vector>

#include "engine.h"
#include "transaction.h"

namespace Wge {

class LocalTransactionPool;
class TransactionPool;

/**
 * RAII lease holding a pooled Transaction.
 * Automatically calls Transaction::reset() and returns the Transaction to its owning pool on
 * destruction (releasing any references to request-scoped buffers/callbacks immediately).
 *
 * Lifetime contract: the owning LocalTransactionPool / TransactionPool must outlive all
 * PooledTransaction handles acquired from it.
 */
class PooledTransaction final {
public:
  PooledTransaction() noexcept = default;

  PooledTransaction(PooledTransaction&& other) noexcept
      : tx_(std::move(other.tx_)), local_pool_(other.local_pool_),
        shared_pool_(other.shared_pool_) {
    other.local_pool_ = nullptr;
    other.shared_pool_ = nullptr;
  }

  PooledTransaction& operator=(PooledTransaction&& other) noexcept {
    if (this != &other) {
      releaseToPool();
      tx_ = std::move(other.tx_);
      local_pool_ = other.local_pool_;
      shared_pool_ = other.shared_pool_;
      other.local_pool_ = nullptr;
      other.shared_pool_ = nullptr;
    }
    return *this;
  }

  PooledTransaction(const PooledTransaction&) = delete;
  PooledTransaction& operator=(const PooledTransaction&) = delete;

  ~PooledTransaction() { releaseToPool(); }

  Transaction* get() const noexcept { return tx_.get(); }
  Transaction* operator->() const noexcept { return tx_.get(); }
  Transaction& operator*() const noexcept { return *tx_; }
  explicit operator bool() const noexcept { return tx_ != nullptr; }

  /**
   * Explicitly return the transaction to the pool before scope exit.
   */
  void release() { releaseToPool(); }

private:
  friend class LocalTransactionPool;
  friend class TransactionPool;

  PooledTransaction(TransactionPtr&& tx, LocalTransactionPool* pool) noexcept
      : tx_(std::move(tx)), local_pool_(pool) {}

  PooledTransaction(TransactionPtr&& tx, TransactionPool* pool) noexcept
      : tx_(std::move(tx)), shared_pool_(pool) {}

  inline void releaseToPool();

  TransactionPtr tx_;
  LocalTransactionPool* local_pool_{nullptr};
  TransactionPool* shared_pool_{nullptr};
};

/**
 * Single-threaded, zero-lock, zero-atomic Transaction pool ideal for per-worker-thread Envoy
 * event loops. Uses no thread_local storage (100% libwge.so unload safe).
 *
 * Transactions are reset on return to the pool so idle pooled instances never retain references
 * to completed request buffers or callbacks, and acquire() returns an already-clean Transaction.
 */
class LocalTransactionPool final {
public:
  explicit LocalTransactionPool(const Engine& engine, size_t max_pooled = 16)
      : engine_(engine), max_pooled_(max_pooled) {
    pool_.reserve(max_pooled_);
  }

  LocalTransactionPool(const LocalTransactionPool&) = delete;
  LocalTransactionPool& operator=(const LocalTransactionPool&) = delete;

  PooledTransaction acquire() {
    if (!pool_.empty())
      [[likely]] {
        TransactionPtr tx = std::move(pool_.back());
        pool_.pop_back();
        ++hits_;
        return PooledTransaction(std::move(tx), this);
      }
    ++misses_;
    return PooledTransaction(engine_.makeTransaction(), this);
  }

  void returnTransaction(TransactionPtr&& tx) {
    if (!tx) {
      return;
    }
    if (pool_.size() < max_pooled_)
      [[likely]] {
        tx->reset();
        pool_.emplace_back(std::move(tx));
      }
  }

  size_t size() const noexcept { return pool_.size(); }
  size_t maxPooled() const noexcept { return max_pooled_; }
  uint64_t hits() const noexcept { return hits_; }
  uint64_t misses() const noexcept { return misses_; }
  void clear() noexcept { pool_.clear(); }

private:
  const Engine& engine_;
  size_t max_pooled_;
  std::vector<TransactionPtr> pool_;
  uint64_t hits_{0};
  uint64_t misses_{0};
};

/**
 * Thread-safe bounded Transaction pool for multi-threaded services sharing one Engine.
 * Transaction::reset() and fallback Engine::makeTransaction() / destruction run outside the mutex
 * to minimize critical-section contention across worker threads. Uses no thread_local storage.
 */
class TransactionPool final {
public:
  explicit TransactionPool(const Engine& engine, size_t max_pooled = 64)
      : engine_(engine), max_pooled_(max_pooled) {
    pool_.reserve(max_pooled_);
  }

  TransactionPool(const TransactionPool&) = delete;
  TransactionPool& operator=(const TransactionPool&) = delete;

  PooledTransaction acquire() {
    TransactionPtr tx;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (!pool_.empty())
        [[likely]] {
          tx = std::move(pool_.back());
          pool_.pop_back();
        }
    }
    if (tx)
      [[likely]] {
        hits_.fetch_add(1, std::memory_order_relaxed);
        return PooledTransaction(std::move(tx), this);
      }
    misses_.fetch_add(1, std::memory_order_relaxed);
    return PooledTransaction(engine_.makeTransaction(), this);
  }

  void returnTransaction(TransactionPtr&& tx) {
    if (!tx) {
      return;
    }
    // Reset outside the mutex so parallel worker threads don't contend during reset.
    tx->reset();
    TransactionPtr overflow_drop;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      if (pool_.size() < max_pooled_)
        [[likely]] { pool_.emplace_back(std::move(tx)); }
      else {
        overflow_drop = std::move(tx);
      }
    }
    // overflow_drop destroyed outside the lock if pool was already at capacity.
  }

  size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return pool_.size();
  }
  size_t maxPooled() const noexcept { return max_pooled_; }
  uint64_t hits() const noexcept { return hits_.load(std::memory_order_relaxed); }
  uint64_t misses() const noexcept { return misses_.load(std::memory_order_relaxed); }

  void clear() {
    std::vector<TransactionPtr> to_drop;
    {
      std::lock_guard<std::mutex> lock(mutex_);
      to_drop.swap(pool_);
    }
  }

private:
  const Engine& engine_;
  size_t max_pooled_;
  mutable std::mutex mutex_;
  std::vector<TransactionPtr> pool_;
  std::atomic<uint64_t> hits_{0};
  std::atomic<uint64_t> misses_{0};
};

inline void PooledTransaction::releaseToPool() {
  if (!tx_) {
    return;
  }
  if (local_pool_) {
    LocalTransactionPool* p = local_pool_;
    local_pool_ = nullptr;
    p->returnTransaction(std::move(tx_));
  } else if (shared_pool_) {
    TransactionPool* p = shared_pool_;
    shared_pool_ = nullptr;
    p->returnTransaction(std::move(tx_));
  } else {
    tx_.reset();
  }
}

} // namespace Wge
