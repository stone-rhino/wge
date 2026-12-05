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
#include <cstdint>
#include <expected>
#include <memory>
#include <mutex>
#include <string>
#include <type_traits>
#include <utility>

#include "engine.h"

namespace Wge {

/**
 * Lock-free RCU-style hot-reload manager for immutable Engine snapshots.
 *
 * Designed for Envoy inline proxies where worker threads serve live traffic concurrently while the
 * control plane compiles and publishes updated SecLang rulesets:
 * - Worker hot path calls load() or acquireTransaction() using an atomic shared_ptr load with zero
 *   mutex contention.
 * - In-flight transactions safely retain a shared_ptr<const Engine> via TransactionLease (or manual
 *   EnginePtr pin) so old engines stay alive until the last in-flight transaction finishes.
 * - Control-plane reloads are serialized via reload_mutex_ and fail atomically without disturbing
 *   the active snapshot.
 */
class EngineSnapshotManager final {
public:
  using EnginePtr = std::shared_ptr<const Engine>;

  struct SnapshotInfo {
    uint64_t version{0};
    uint64_t reload_success_count{0};
    uint64_t reload_failure_count{0};
  };

  /**
   * RAII transaction lease that pins the owning Engine snapshot for the full lifetime of the
   * Transaction. Because Transaction stores a `const Engine&`, destroying `tx_` before `engine_`
   * guarantees zero use-after-free even across concurrent ruleset hot-reloads.
   */
  class TransactionLease final {
  public:
    TransactionLease() = default;
    TransactionLease(EnginePtr engine, TransactionPtr tx) noexcept
        : engine_(std::move(engine)), tx_(std::move(tx)) {}

    ~TransactionLease() {
      // Explicitly destroy Transaction before releasing the Engine snapshot reference.
      tx_.reset();
      engine_.reset();
    }

    TransactionLease(const TransactionLease&) = delete;
    TransactionLease& operator=(const TransactionLease&) = delete;

    TransactionLease(TransactionLease&& other) noexcept
        : engine_(std::move(other.engine_)), tx_(std::move(other.tx_)) {}

    TransactionLease& operator=(TransactionLease&& other) noexcept {
      if (this != &other) {
        tx_.reset();
        engine_.reset();
        engine_ = std::move(other.engine_);
        tx_ = std::move(other.tx_);
      }
      return *this;
    }

    [[nodiscard]] explicit operator bool() const noexcept { return tx_ != nullptr; }
    [[nodiscard]] Transaction* get() const noexcept { return tx_.get(); }
    [[nodiscard]] Transaction* operator->() const noexcept { return tx_.get(); }
    [[nodiscard]] Transaction& operator*() const noexcept { return *tx_; }
    [[nodiscard]] const EnginePtr& engine() const noexcept { return engine_; }

  private:
    // Declaration order ensures tx_ is destroyed before engine_.
    EnginePtr engine_;
    TransactionPtr tx_;
  };

public:
  EngineSnapshotManager() = default;

  explicit EngineSnapshotManager(EnginePtr initial_engine) noexcept {
    if (initial_engine) {
      current_.store(std::move(initial_engine), std::memory_order_release);
      version_.store(1, std::memory_order_release);
    }
  }

  EngineSnapshotManager(const EngineSnapshotManager&) = delete;
  EngineSnapshotManager& operator=(const EngineSnapshotManager&) = delete;
  EngineSnapshotManager(EngineSnapshotManager&&) = delete;
  EngineSnapshotManager& operator=(EngineSnapshotManager&&) = delete;

public:
  /**
   * Lock-free atomic load of the currently active Engine snapshot.
   */
  [[nodiscard]] EnginePtr load() const noexcept { return current_.load(std::memory_order_acquire); }

  /**
   * Lock-free acquisition of a Transaction pinned to the current Engine snapshot.
   * Returns an empty TransactionLease if no Engine snapshot is currently loaded.
   */
  [[nodiscard]] TransactionLease acquireTransaction() const {
    EnginePtr eng = load();
    if (!eng) {
      return {};
    }
    TransactionPtr tx = eng->makeTransaction();
    return TransactionLease(std::move(eng), std::move(tx));
  }

  /**
   * Atomically swap in a pre-built Engine snapshot and return the previous snapshot.
   */
  EnginePtr swap(EnginePtr next_engine) noexcept {
    EnginePtr prev = current_.exchange(std::move(next_engine), std::memory_order_acq_rel);
    version_.fetch_add(1, std::memory_order_acq_rel);
    return prev;
  }

  /**
   * Clear the active snapshot to nullptr and return the previous snapshot.
   */
  EnginePtr reset() noexcept { return swap(nullptr); }

  /**
   * Build and atomically publish a new Engine snapshot using `builder`.
   *
   * `builder` must be invocable with zero arguments and return either
   * `std::expected<std::shared_ptr<Engine>, std::string>` or
   * `std::expected<std::shared_ptr<const Engine>, std::string>`.
   *
   * On failure or null result, the previously active Engine snapshot remains intact.
   * @return New monotonically increasing snapshot version on success, or error string on failure.
   */
  template <typename Builder>
  std::expected<uint64_t, std::string> reloadFrom(Builder&& builder) {
    std::lock_guard<std::mutex> lock(reload_mutex_);

    auto built = builder();
    if (!built.has_value()) {
      reload_failure_count_.fetch_add(1, std::memory_order_relaxed);
      return std::unexpected<std::string>(std::move(built.error()));
    }

    EnginePtr next = std::move(*built);
    if (!next) {
      reload_failure_count_.fetch_add(1, std::memory_order_relaxed);
      return std::unexpected<std::string>("Engine snapshot builder returned nullptr");
    }

    current_.store(std::move(next), std::memory_order_release);
    const uint64_t new_version = version_.fetch_add(1, std::memory_order_acq_rel) + 1;
    reload_success_count_.fetch_add(1, std::memory_order_relaxed);
    return new_version;
  }

  /**
   * Convenience control-plane helper: construct a new Engine, load SecLang directives, initialize
   * it, and atomically publish it as the active snapshot.
   */
  std::expected<uint64_t, std::string>
  reloadFromDirectives(const std::string& directives,
                       spdlog::level::level_enum log_level = spdlog::level::off,
                       const std::string& log_file = "") {
    return reloadFrom([&]() -> std::expected<std::shared_ptr<Engine>, std::string> {
      auto engine = std::make_shared<Engine>(log_level, log_file);
      auto res = engine->load(directives);
      if (!res.has_value()) {
        return std::unexpected<std::string>(std::move(res.error()));
      }
      engine->init();
      return engine;
    });
  }

  /**
   * Convenience control-plane helper: construct a new Engine, load SecLang directives from file,
   * initialize it, and atomically publish it as the active snapshot.
   */
  std::expected<uint64_t, std::string>
  reloadFromFile(const std::string& file_path,
                 spdlog::level::level_enum log_level = spdlog::level::off,
                 const std::string& log_file = "") {
    return reloadFrom([&]() -> std::expected<std::shared_ptr<Engine>, std::string> {
      auto engine = std::make_shared<Engine>(log_level, log_file);
      auto res = engine->loadFromFile(file_path);
      if (!res.has_value()) {
        return std::unexpected<std::string>(std::move(res.error()));
      }
      engine->init();
      return engine;
    });
  }

  [[nodiscard]] bool hasEngine() const noexcept {
    return current_.load(std::memory_order_acquire) != nullptr;
  }

  [[nodiscard]] uint64_t version() const noexcept {
    return version_.load(std::memory_order_acquire);
  }

  [[nodiscard]] SnapshotInfo info() const noexcept {
    return SnapshotInfo{version_.load(std::memory_order_acquire),
                        reload_success_count_.load(std::memory_order_relaxed),
                        reload_failure_count_.load(std::memory_order_relaxed)};
  }

private:
  std::atomic<EnginePtr> current_;
  std::atomic<uint64_t> version_{0};
  std::atomic<uint64_t> reload_success_count_{0};
  std::atomic<uint64_t> reload_failure_count_{0};
  mutable std::mutex reload_mutex_;
};

} // namespace Wge
