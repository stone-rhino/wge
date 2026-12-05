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
#include <limits>

namespace Wge {
namespace Common {

/**
 * Action to take when a transaction exceeds its CPU step or wall-clock evaluation budget.
 */
enum class BudgetExceededPolicy : uint8_t {
  // Stop evaluating further rules and allow the request through (default for latency-sensitive
  // Envoy worker threads).
  FailOpen = 0,
  // Stop evaluating further rules and reject/block the request (for high-security endpoints).
  FailClosed = 1,
};

/**
 * Reason why an EvaluationBudget circuit breaker tripped.
 */
enum class BudgetTripReason : uint8_t {
  None = 0,
  StepLimit = 1,
  TimeLimit = 2,
};

/**
 * Per-transaction CPU step and wall-clock deadline guardrail configuration.
 * All-zero limits mean disabled (zero hot-path overhead).
 */
struct EvaluationBudgetConfig {
  // Maximum evaluation steps (e.g. rule/operator evaluations) allowed per transaction. 0 = unlimited.
  uint64_t max_steps{0};
  // Maximum monotonic wall-clock duration in nanoseconds per transaction. 0 = unlimited.
  uint64_t max_duration_ns{0};
  // Amortize steady_clock::now() reads by checking the clock once every N consumed steps.
  uint32_t clock_check_stride{16};
  // Amortize inner-loop variable collection budget checks once every N iterations.
  uint32_t check_interval_steps_{16};
  // Fail-open or fail-closed policy when the circuit breaker trips.
  BudgetExceededPolicy policy{BudgetExceededPolicy::FailOpen};

  [[nodiscard]] constexpr bool enabled() const noexcept {
    return max_steps > 0 || max_duration_ns > 0;
  }

  [[nodiscard]] constexpr uint32_t effectiveCheckInterval() const noexcept {
    return check_interval_steps_ > 0 ? check_interval_steps_ : 1u;
  }
};

/**
 * Lightweight per-transaction observability counters ready for Envoy Prometheus / Stats export.
 * Designed as a plain POD-like struct so Transaction::reset() clears it in O(1) with zero allocs.
 */
struct TransactionStats {
  uint64_t rules_evaluated{0};
  uint64_t rules_gated_skipped{0};
  uint64_t operator_evals{0};
  bool budget_tripped{false};
  int8_t budget_trip_phase{0};
  uint64_t total_eval_ns{0};

  void reset() noexcept {
    rules_evaluated = 0;
    rules_gated_skipped = 0;
    operator_evals = 0;
    budget_tripped = false;
    budget_trip_phase = 0;
    total_eval_ns = 0;
  }
};

/**
 * Thread-safe aggregate metrics for EvaluationBudget across Envoy worker threads.
 */
struct EvaluationBudgetMetrics {
  struct Snapshot {
    uint64_t transactions_checked{0};
    uint64_t step_limit_trips{0};
    uint64_t time_limit_trips{0};
    uint64_t fail_open_decisions{0};
    uint64_t fail_closed_decisions{0};
    uint64_t total_steps_consumed{0};
  };

  std::atomic<uint64_t> transactions_checked{0};
  std::atomic<uint64_t> step_limit_trips{0};
  std::atomic<uint64_t> time_limit_trips{0};
  std::atomic<uint64_t> fail_open_decisions{0};
  std::atomic<uint64_t> fail_closed_decisions{0};
  std::atomic<uint64_t> total_steps_consumed{0};

  [[nodiscard]] Snapshot snapshot() const noexcept {
    return Snapshot{transactions_checked.load(std::memory_order_relaxed),
                    step_limit_trips.load(std::memory_order_relaxed),
                    time_limit_trips.load(std::memory_order_relaxed),
                    fail_open_decisions.load(std::memory_order_relaxed),
                    fail_closed_decisions.load(std::memory_order_relaxed),
                    total_steps_consumed.load(std::memory_order_relaxed)};
  }

  void reset() noexcept {
    transactions_checked.store(0, std::memory_order_relaxed);
    step_limit_trips.store(0, std::memory_order_relaxed);
    time_limit_trips.store(0, std::memory_order_relaxed);
    fail_open_decisions.store(0, std::memory_order_relaxed);
    fail_closed_decisions.store(0, std::memory_order_relaxed);
    total_steps_consumed.store(0, std::memory_order_relaxed);
  }
};

/**
 * Lightweight, per-transaction CPU step & wall-clock circuit breaker designed to prevent a single
 * pathological payload from stalling an Envoy worker thread.
 *
 * When disabled (default config: max_steps == 0 && max_duration_ns == 0), consume() compiles down
 * to a single predicted branch with zero clock reads or atomic writes.
 */
class EvaluationBudget {
public:
  using Clock = std::chrono::steady_clock;
  using TimePoint = Clock::time_point;

  explicit EvaluationBudget(EvaluationBudgetConfig config = {},
                            EvaluationBudgetMetrics* metrics = nullptr) noexcept
      : config_(config), metrics_(metrics) {}

  ~EvaluationBudget() { finish(); }

  EvaluationBudget(const EvaluationBudget&) = delete;
  EvaluationBudget& operator=(const EvaluationBudget&) = delete;

  EvaluationBudget(EvaluationBudget&& other) noexcept
      : config_(other.config_), metrics_(other.metrics_), start_time_(other.start_time_),
        steps_consumed_(other.steps_consumed_),
        steps_since_clock_check_(other.steps_since_clock_check_), started_(other.started_),
        tripped_(other.tripped_), finished_(other.finished_), trip_reason_(other.trip_reason_),
        trip_phase_(other.trip_phase_) {
    other.metrics_ = nullptr;
    other.finished_ = true;
  }

  EvaluationBudget& operator=(EvaluationBudget&& other) noexcept {
    if (this != &other) {
      finish();
      config_ = other.config_;
      metrics_ = other.metrics_;
      start_time_ = other.start_time_;
      steps_consumed_ = other.steps_consumed_;
      steps_since_clock_check_ = other.steps_since_clock_check_;
      started_ = other.started_;
      tripped_ = other.tripped_;
      finished_ = other.finished_;
      trip_reason_ = other.trip_reason_;
      trip_phase_ = other.trip_phase_;
      other.metrics_ = nullptr;
      other.finished_ = true;
    }
    return *this;
  }

  /**
   * Explicitly mark the start timestamp for wall-clock deadline tracking.
   */
  void start(TimePoint now = Clock::now()) noexcept {
    start_time_ = now;
    started_ = true;
    steps_since_clock_check_ = 0;
  }

  /**
   * Reset the budget for reuse with the same config/metrics target (e.g. Transaction::reset()).
   */
  void reset() noexcept { reset(config_, metrics_); }

  /**
   * Reset the budget for reuse with a new config/metrics target.
   */
  void reset(EvaluationBudgetConfig config, EvaluationBudgetMetrics* metrics = nullptr) noexcept {
    finish();
    config_ = config;
    metrics_ = metrics;
    start_time_ = TimePoint{};
    steps_consumed_ = 0;
    steps_since_clock_check_ = 0;
    started_ = false;
    tripped_ = false;
    finished_ = false;
    trip_reason_ = BudgetTripReason::None;
    trip_phase_ = 0;
  }

  /**
   * Consume `steps` evaluation units and check whether the transaction remains within budget.
   * @param steps Evaluation units to charge
   * @param phase Optional WAF phase (1-5) recorded if this call trips the breaker
   * @return true if evaluation may continue, false if the budget has been exceeded.
   */
  [[nodiscard]] bool consume(uint64_t steps = 1, int8_t phase = 0) noexcept {
    if (!config_.enabled()) [[likely]] {
      return true;
    }
    if (tripped_) [[unlikely]] {
      return false;
    }

    steps_consumed_ = saturatingAdd(steps_consumed_, steps);
    if (config_.max_steps > 0 && steps_consumed_ > config_.max_steps) [[unlikely]] {
      trip(BudgetTripReason::StepLimit, phase);
      return false;
    }

    if (config_.max_duration_ns > 0) {
      if (!started_) [[unlikely]] {
        start_time_ = Clock::now();
        started_ = true;
        steps_since_clock_check_ = 0;
        return true;
      }
      steps_since_clock_check_ = saturatingAdd(steps_since_clock_check_, steps);
      const uint64_t stride =
          config_.clock_check_stride == 0 ? 1ULL : static_cast<uint64_t>(config_.clock_check_stride);
      if (steps_since_clock_check_ >= stride) {
        steps_since_clock_check_ = 0;
        return checkTime(Clock::now(), phase);
      }
    }

    return true;
  }

  /**
   * Amortized inner-loop helper for large variable collections (e.g. 5,000 ARGS entries).
   * Accumulates `pending_steps` locally and only charges EvaluationBudget every
   * `check_interval_steps_` iterations, avoiding repeated clock/limit checks per element.
   */
  [[nodiscard]] bool consumeInner(uint64_t& pending_steps, int8_t phase = 0) noexcept {
    if (!config_.enabled()) [[likely]] {
      return true;
    }
    if (tripped_) [[unlikely]] {
      return false;
    }
    ++pending_steps;
    if (pending_steps >= static_cast<uint64_t>(config_.effectiveCheckInterval())) [[unlikely]] {
      const uint64_t batch = pending_steps;
      pending_steps = 0;
      return consume(batch, phase);
    }
    return true;
  }

  /**
   * Flush any remaining inner-loop `pending_steps` after exiting a collection loop.
   */
  [[nodiscard]] bool flushInner(uint64_t& pending_steps, int8_t phase = 0) noexcept {
    if (pending_steps == 0 || !config_.enabled()) [[likely]] {
      pending_steps = 0;
      return !tripped_;
    }
    const uint64_t batch = pending_steps;
    pending_steps = 0;
    return consume(batch, phase);
  }

  /**
   * Deterministic-clock variant of consume() for unit testing or callers with cached timestamps.
   */
  [[nodiscard]] bool consumeAt(uint64_t steps, TimePoint now, int8_t phase = 0) noexcept {
    if (!config_.enabled()) [[likely]] {
      return true;
    }
    if (tripped_) [[unlikely]] {
      return false;
    }

    steps_consumed_ = saturatingAdd(steps_consumed_, steps);
    if (config_.max_steps > 0 && steps_consumed_ > config_.max_steps) [[unlikely]] {
      trip(BudgetTripReason::StepLimit, phase);
      return false;
    }

    if (config_.max_duration_ns > 0) {
      if (!started_) [[unlikely]] {
        start_time_ = now;
        started_ = true;
        steps_since_clock_check_ = 0;
        return true;
      }
      steps_since_clock_check_ = saturatingAdd(steps_since_clock_check_, steps);
      const uint64_t stride =
          config_.clock_check_stride == 0 ? 1ULL : static_cast<uint64_t>(config_.clock_check_stride);
      if (steps_since_clock_check_ >= stride) {
        steps_since_clock_check_ = 0;
        return checkTime(now, phase);
      }
    }

    return true;
  }

  /**
   * Explicitly check the wall-clock deadline (e.g. before entering an expensive phase/operator).
   * @return true if within deadline, false if exceeded.
   */
  [[nodiscard]] bool checkTime(TimePoint now = Clock::now(), int8_t phase = 0) noexcept {
    if (tripped_) [[unlikely]] {
      return false;
    }
    if (config_.max_duration_ns == 0) {
      return true;
    }
    if (!started_) {
      start_time_ = now;
      started_ = true;
      return true;
    }

    if (now > start_time_) {
      const auto elapsed =
          std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time_).count();
      if (elapsed >= 0 && static_cast<uint64_t>(elapsed) >= config_.max_duration_ns) [[unlikely]] {
        trip(BudgetTripReason::TimeLimit, phase);
        return false;
      }
    }
    return true;
  }

  /**
   * Flush accumulated step/transaction counters to the attached EvaluationBudgetMetrics (idempotent).
   */
  void finish() noexcept {
    if (finished_) {
      return;
    }
    finished_ = true;
    if (metrics_ && config_.enabled()) {
      metrics_->transactions_checked.fetch_add(1, std::memory_order_relaxed);
      metrics_->total_steps_consumed.fetch_add(steps_consumed_, std::memory_order_relaxed);
    }
  }

  [[nodiscard]] bool enabled() const noexcept { return config_.enabled(); }
  [[nodiscard]] bool isTripped() const noexcept { return tripped_; }
  [[nodiscard]] BudgetTripReason tripReason() const noexcept { return trip_reason_; }
  [[nodiscard]] int8_t tripPhase() const noexcept { return trip_phase_; }
  [[nodiscard]] BudgetExceededPolicy policy() const noexcept { return config_.policy; }
  [[nodiscard]] bool shouldBlockOnTrip() const noexcept {
    return tripped_ && config_.policy == BudgetExceededPolicy::FailClosed;
  }
  [[nodiscard]] uint64_t stepsConsumed() const noexcept { return steps_consumed_; }
  [[nodiscard]] uint64_t remainingSteps() const noexcept {
    if (config_.max_steps == 0) {
      return std::numeric_limits<uint64_t>::max();
    }
    return steps_consumed_ >= config_.max_steps ? 0 : (config_.max_steps - steps_consumed_);
  }
  [[nodiscard]] uint64_t elapsedNs(TimePoint now = Clock::now()) const noexcept {
    if (!started_ || now <= start_time_) {
      return 0;
    }
    return static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(now - start_time_).count());
  }
  [[nodiscard]] const EvaluationBudgetConfig& config() const noexcept { return config_; }

private:
  static uint64_t saturatingAdd(uint64_t a, uint64_t b) noexcept {
    if (a > std::numeric_limits<uint64_t>::max() - b) {
      return std::numeric_limits<uint64_t>::max();
    }
    return a + b;
  }

  void trip(BudgetTripReason reason, int8_t phase) noexcept {
    if (tripped_) {
      return;
    }
    tripped_ = true;
    trip_reason_ = reason;
    trip_phase_ = phase;
    if (metrics_) {
      if (reason == BudgetTripReason::StepLimit) {
        metrics_->step_limit_trips.fetch_add(1, std::memory_order_relaxed);
      } else if (reason == BudgetTripReason::TimeLimit) {
        metrics_->time_limit_trips.fetch_add(1, std::memory_order_relaxed);
      }
      if (config_.policy == BudgetExceededPolicy::FailClosed) {
        metrics_->fail_closed_decisions.fetch_add(1, std::memory_order_relaxed);
      } else {
        metrics_->fail_open_decisions.fetch_add(1, std::memory_order_relaxed);
      }
    }
  }

private:
  EvaluationBudgetConfig config_;
  EvaluationBudgetMetrics* metrics_{nullptr};
  TimePoint start_time_{};
  uint64_t steps_consumed_{0};
  uint64_t steps_since_clock_check_{0};
  bool started_{false};
  bool tripped_{false};
  bool finished_{false};
  BudgetTripReason trip_reason_{BudgetTripReason::None};
  int8_t trip_phase_{0};
};

} // namespace Common
} // namespace Wge
