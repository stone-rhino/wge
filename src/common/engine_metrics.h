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

#include "evaluation_budget.h"

namespace Wge {
namespace Common {

/**
 * Point-in-time snapshot of EngineMetrics counters for Envoy Prometheus / Stats scraping.
 */
struct EngineMetricsSnapshot {
  uint64_t transactions_total{0};
  uint64_t transactions_interrupted{0};
  uint64_t budget_tripped{0};
  uint64_t anti_dos_triggered{0};
  uint64_t rules_evaluated{0};
  uint64_t rules_gated_skipped{0};
};

/**
 * Lightweight, lock-free engine-wide observability counters using relaxed atomics.
 * Cache-line aligned to avoid false sharing with adjacent Engine fields on multi-core Envoy
 * workers.
 */
class alignas(64) EngineMetrics final {
public:
  EngineMetrics() = default;
  EngineMetrics(const EngineMetrics&) = delete;
  EngineMetrics& operator=(const EngineMetrics&) = delete;
  EngineMetrics(EngineMetrics&&) = delete;
  EngineMetrics& operator=(EngineMetrics&&) = delete;

  /**
   * Record per-transaction observability counters using relaxed atomics.
   * Only touches rare-event counters when triggered to minimize cache-line traffic.
   */
  void recordTransaction(const TransactionStats& stats, bool interrupted,
                         bool anti_dos = false) noexcept {
    transactions_total_.fetch_add(1, std::memory_order_relaxed);
    if (interrupted) [[unlikely]] {
      transactions_interrupted_.fetch_add(1, std::memory_order_relaxed);
    }
    if (stats.budget_tripped) [[unlikely]] {
      budget_tripped_.fetch_add(1, std::memory_order_relaxed);
    }
    if (anti_dos) [[unlikely]] {
      anti_dos_triggered_.fetch_add(1, std::memory_order_relaxed);
    }
    if (stats.rules_evaluated > 0) {
      rules_evaluated_.fetch_add(stats.rules_evaluated, std::memory_order_relaxed);
    }
    if (stats.rules_gated_skipped > 0) {
      rules_gated_skipped_.fetch_add(stats.rules_gated_skipped, std::memory_order_relaxed);
    }
  }

  void recordAntiDos(uint64_t count = 1) noexcept {
    anti_dos_triggered_.fetch_add(count, std::memory_order_relaxed);
  }

  void recordBudgetTrip(uint64_t count = 1) noexcept {
    budget_tripped_.fetch_add(count, std::memory_order_relaxed);
  }

  void recordInterrupted(uint64_t count = 1) noexcept {
    transactions_interrupted_.fetch_add(count, std::memory_order_relaxed);
  }

  [[nodiscard]] EngineMetricsSnapshot snapshot() const noexcept {
    return EngineMetricsSnapshot{
        transactions_total_.load(std::memory_order_relaxed),
        transactions_interrupted_.load(std::memory_order_relaxed),
        budget_tripped_.load(std::memory_order_relaxed),
        anti_dos_triggered_.load(std::memory_order_relaxed),
        rules_evaluated_.load(std::memory_order_relaxed),
        rules_gated_skipped_.load(std::memory_order_relaxed),
    };
  }

  void reset() noexcept {
    transactions_total_.store(0, std::memory_order_relaxed);
    transactions_interrupted_.store(0, std::memory_order_relaxed);
    budget_tripped_.store(0, std::memory_order_relaxed);
    anti_dos_triggered_.store(0, std::memory_order_relaxed);
    rules_evaluated_.store(0, std::memory_order_relaxed);
    rules_gated_skipped_.store(0, std::memory_order_relaxed);
  }

private:
  std::atomic<uint64_t> transactions_total_{0};
  std::atomic<uint64_t> transactions_interrupted_{0};
  std::atomic<uint64_t> budget_tripped_{0};
  std::atomic<uint64_t> anti_dos_triggered_{0};
  std::atomic<uint64_t> rules_evaluated_{0};
  std::atomic<uint64_t> rules_gated_skipped_{0};
};

} // namespace Common
} // namespace Wge
