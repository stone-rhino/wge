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
#include <atomic>
#include <chrono>
#include <cstdint>
#include <limits>
#include <memory>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "common/evaluation_budget.h"
#include "common/property_store.h"
#include "common/redaction.h"
#include "common/streaming_matcher.h"
#include "engine.h"
#include "engine_snapshot.h"
#include "persistent_storage/storage.h"

namespace Wge {
namespace Integration {

using namespace std::chrono_literals;

// ============================================================================
// 1. PersistentStorage TTL, Bounded LRU Eviction, Sliding-Window Counters
// ============================================================================

TEST(EnvoyHardeningTest, PersistentStorageEntryTtlAndLazySweep) {
  PersistentStorage::Collection col("ip_10.0.0.1");
  const auto t0 = PersistentStorage::Collection::Clock::now();

  col.set("short_key", std::string_view("v1"), 100ms, t0);
  col.set("long_key", std::string_view("v2"), 500ms, t0);
  col.set("perm_key", int64_t{42}, 0ms, t0);

  EXPECT_EQ(col.sizeAt(t0 + 50ms), 3u);
  auto v1 = col.getAt("short_key", t0 + 50ms);
  ASSERT_TRUE(std::holds_alternative<std::string>(v1));
  EXPECT_EQ(std::get<std::string>(v1), "v1");

  // Lazy expiration on read at t0 + 100ms.
  auto v1_exp = col.getAt("short_key", t0 + 100ms);
  EXPECT_TRUE(std::holds_alternative<std::monostate>(v1_exp));
  EXPECT_EQ(col.expiredCount(), 1u);
  EXPECT_EQ(col.sizeAt(t0 + 100ms), 2u);

  // Huge TTL saturates safely to TimePoint::max() without signed overflow UB.
  col.set("huge_ttl_key", std::string_view("forever"), std::chrono::milliseconds::max(), t0);
  auto huge_v = col.getAt("huge_ttl_key", t0 + 100000ms);
  ASSERT_TRUE(std::holds_alternative<std::string>(huge_v));
  EXPECT_EQ(std::get<std::string>(huge_v), "forever");
  EXPECT_TRUE(col.erase("huge_ttl_key"));

  // Extend long_key via setExpire.
  EXPECT_TRUE(col.setExpire("long_key", 1000ms, t0 + 200ms));
  EXPECT_FALSE(col.setExpire("short_key", 1000ms, t0 + 200ms));
  EXPECT_TRUE(std::holds_alternative<std::string>(col.getAt("long_key", t0 + 800ms)));

  // travelAt must skip expired entries.
  std::vector<std::string> visited;
  col.travelAt(
      [&](const std::string& k, const Common::Variant&) {
        visited.push_back(k);
        return true;
      },
      t0 + 1300ms);
  ASSERT_EQ(visited.size(), 1u);
  EXPECT_EQ(visited[0], "perm_key");
}

TEST(EnvoyHardeningTest, PersistentStorageBoundedLruEviction) {
  // Collection-level LRU eviction.
  PersistentStorage::Collection col("session_1", /*max_entries=*/3);
  const auto t0 = PersistentStorage::Collection::Clock::now();

  col.set("k1", int64_t{1}, 0ms, t0);
  col.set("k2", int64_t{2}, 0ms, t0);
  col.set("k3", int64_t{3}, 0ms, t0);

  // Touch k1 so k2 becomes least-recently-used.
  auto hit = col.getAt("k1", t0);
  ASSERT_TRUE(std::holds_alternative<int64_t>(hit));
  EXPECT_EQ(std::get<int64_t>(hit), 1);

  // Inserting k4 must evict k2, keeping k1, k3, k4.
  col.set("k4", int64_t{4}, 0ms, t0);
  EXPECT_EQ(col.sizeAt(t0), 3u);
  EXPECT_EQ(col.evictedCount(), 1u);
  EXPECT_TRUE(std::holds_alternative<std::monostate>(col.getAt("k2", t0)));
  EXPECT_TRUE(std::holds_alternative<int64_t>(col.getAt("k1", t0)));
  EXPECT_TRUE(std::holds_alternative<int64_t>(col.getAt("k3", t0)));
  EXPECT_TRUE(std::holds_alternative<int64_t>(col.getAt("k4", t0)));

  // Storage-level bounded collection eviction + TTL + shared_ptr survival (no UAF).
  PersistentStorage::Storage::Config cfg;
  cfg.max_collections_per_type = 4;
  cfg.max_entries_per_collection = 3;
  cfg.collection_ttl = 1000ms;
  cfg.default_entry_ttl = 500ms;
  PersistentStorage::Storage storage(cfg);

  auto pinned_ip0 = storage.getOrCreateCollection(PersistentStorage::Storage::Type::IP, "ip_0", t0);
  ASSERT_NE(pinned_ip0, nullptr);
  pinned_ip0->set("tag", std::string_view("pinned"), 0ms, t0);

  // Flood 100 unique IP keys; storage must stay strictly bounded to <= 4.
  for (int i = 1; i <= 100; ++i) {
    auto c = storage.getOrCreateCollection(PersistentStorage::Storage::Type::IP,
                                           "ip_" + std::to_string(i), t0);
    ASSERT_NE(c, nullptr);
    c->set("hits", int64_t{i}, 500ms, t0);
  }

  EXPECT_EQ(storage.collectionCount(PersistentStorage::Storage::Type::IP, t0), 4u);
  EXPECT_GE(storage.stats().evicted_collections, 97u);

  // ip_0 was evicted from Storage, yet our pinned shared_ptr remains completely valid (no UAF).
  EXPECT_EQ(storage.getCollection(PersistentStorage::Storage::Type::IP, "ip_0", t0), nullptr);
  auto tag = pinned_ip0->getAt("tag", t0);
  ASSERT_TRUE(std::holds_alternative<std::string>(tag));
  EXPECT_EQ(std::get<std::string>(tag), "pinned");

  // After collection_ttl elapses, purgeExpired reclaims all remaining collections.
  EXPECT_GE(storage.purgeExpired(PersistentStorage::Storage::Type::IP, t0 + 1500ms), 4u);
  EXPECT_EQ(storage.collectionCount(PersistentStorage::Storage::Type::IP, t0 + 1500ms), 0u);
}

TEST(EnvoyHardeningTest, PersistentStorageSlidingWindowCounters) {
  PersistentStorage::Collection col("ip_rl", /*max_entries=*/16);
  // Align t0 cleanly to a 1000ms window boundary for deterministic weight checks.
  const auto base = PersistentStorage::Collection::TimePoint(std::chrono::seconds(100));

  for (int i = 0; i < 10; ++i) {
    auto res = col.incrementSlidingWindow("login", 1000ms, /*limit=*/10, /*delta=*/1, base + 100ms);
    EXPECT_FALSE(res.exceeded);
  }
  EXPECT_NEAR(col.getSlidingWindowCount("login", 1000ms, base + 500ms), 10.0, 1e-6);

  // Halfway into the next window (base + 1500ms): previous weight = 0.5 -> 5.0 + 3 = 8.0.
  auto mid = col.incrementSlidingWindow("login", 1000ms, /*limit=*/10, /*delta=*/3, base + 1500ms);
  EXPECT_EQ(mid.previous_window_count, 10u);
  EXPECT_EQ(mid.current_window_count, 3u);
  EXPECT_NEAR(mid.estimated_count, 8.0, 1e-6);
  EXPECT_FALSE(mid.exceeded);

  // Add 3 more at same timestamp -> 5.0 + 6 = 11.0 > limit 10.
  auto over = col.incrementSlidingWindow("login", 1000ms, /*limit=*/10, /*delta=*/3, base + 1500ms);
  EXPECT_NEAR(over.estimated_count, 11.0, 1e-6);
  EXPECT_TRUE(over.exceeded);

  // Huge window_size saturates safely without signed overflow UB.
  auto huge_w = col.incrementSlidingWindow("huge_win", std::chrono::milliseconds::max(), 10, 1,
                                           base + 100ms);
  EXPECT_EQ(huge_w.current_window_count, 1u);

  // After 2 full windows without traffic, count decays to 0.
  EXPECT_DOUBLE_EQ(col.getSlidingWindowCount("login", 1000ms, base + 4000ms), 0.0);
}

TEST(EnvoyHardeningTest, PersistentStorageAtomicIncrementAndAttributes) {
  PersistentStorage::Collection col("user_42");
  const auto t0 = PersistentStorage::Collection::Clock::now();

  EXPECT_EQ(col.key(), "user_42");
  EXPECT_TRUE(col.isNew());
  EXPECT_EQ(col.timeout(), 3600u);
  col.setTimeout(600);
  EXPECT_EQ(col.timeout(), 600u);

  EXPECT_EQ(col.increment("score", 5, 200ms, t0), 5);
  EXPECT_EQ(col.increment("score", 3, 0ms, t0 + 50ms), 8);
  EXPECT_FALSE(col.isNew());
  EXPECT_EQ(col.updateCounter(), 2u);

  // After TTL expires, increment starts fresh from delta.
  EXPECT_EQ(col.increment("score", 2, 200ms, t0 + 300ms), 2);

  // Saturating arithmetic avoids signed overflow UB.
  col.set("maxed", std::numeric_limits<int64_t>::max(), 0ms, t0);
  EXPECT_EQ(col.increment("maxed", 10, 0ms, t0), std::numeric_limits<int64_t>::max());
}

TEST(EnvoyHardeningTest, PersistentStorageConcurrentFlood8Threads) {
  PersistentStorage::Storage::Config cfg;
  cfg.max_collections_per_type = 32;
  cfg.max_entries_per_collection = 16;
  cfg.collection_ttl = 50ms;
  cfg.default_entry_ttl = 50ms;
  PersistentStorage::Storage storage(cfg);

  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 200; ++i) {
        std::string ip = "10.0." + std::to_string(t) + "." + std::to_string(i);
        auto col = storage.getOrCreateCollection(PersistentStorage::Storage::Type::IP, ip);
        ASSERT_NE(col, nullptr);
        std::string payload = "req_" + std::to_string(t) + "_" + std::to_string(i);
        col->set("last_req", std::string_view(payload));
        col->increment("hits", 1, 50ms);
        (void)col->incrementSlidingWindow("rps", 100ms, 50, 1);
        auto fetched = col->get("last_req");
        if (std::holds_alternative<std::string>(fetched)) {
          EXPECT_TRUE(std::get<std::string>(fetched).starts_with("req_"));
        }
        if (i % 50 == 0) {
          storage.purgeExpired(PersistentStorage::Storage::Type::IP);
        }
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  EXPECT_LE(storage.collectionCount(PersistentStorage::Storage::Type::IP), 32u);
}

// ============================================================================
// 2. PropertyStore / PropertyTree UAF, Move Safety & Malformed JSON Hardening
// ============================================================================

TEST(EnvoyHardeningTest, PropertyStoreArenaStabilityReloadAndMove) {
  Common::PropertyStore store;

  // First load with short strings (would trigger std::string SSO invalidation on move)
  // AND large strings spanning multiple 4KB arena chunks.
  std::string big_str(6000, 'X');
  std::string json1 = R"({"short": "ok", "nested": {"child": "abc", "big": ")" + big_str +
                      R"("}, "arr": ["s1", "s2", "s3"]})";
  auto r1 = store.loadFromJsonString(json1);
  ASSERT_TRUE(r1.has_value()) << r1.error();

  // Move store into a new instance and destroy the moved-from store via scope exit.
  Common::PropertyStore moved_store;
  {
    Common::PropertyStore temp;
    auto rt = temp.loadFromJsonString(json1);
    ASSERT_TRUE(rt.has_value());
    moved_store = std::move(temp);
    EXPECT_TRUE(temp.getPropertyTree().empty());
  }

  // Verify every string_view and parent pointer remains valid after move (ASan verifies zero UAF).
  const auto& root = moved_store.getPropertyTree();
  EXPECT_EQ(root.parent(), nullptr);

  const auto& short_node = static_cast<const Common::PropertyTree&>(root.get_child("short"));
  EXPECT_EQ(short_node.parent(), &root);
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(short_node.data()));
  EXPECT_EQ(std::get<std::string_view>(short_node.data()), "ok");

  const auto& nested = static_cast<const Common::PropertyTree&>(root.get_child("nested"));
  EXPECT_EQ(nested.parent(), &root);
  const auto& child = static_cast<const Common::PropertyTree&>(nested.get_child("child"));
  EXPECT_EQ(child.parent(), &nested);
  EXPECT_EQ(std::get<std::string_view>(child.data()), "abc");

  const auto& big = static_cast<const Common::PropertyTree&>(nested.get_child("big"));
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(big.data()));
  EXPECT_EQ(std::get<std::string_view>(big.data()), big_str);

  // Repeated loadFromJsonString on the same store replaces state cleanly without dangling views.
  auto r2 = moved_store.loadFromJsonString(R"({"v": "second_version", "count": 99})");
  ASSERT_TRUE(r2.has_value()) << r2.error();
  EXPECT_FALSE(static_cast<bool>(moved_store.getPropertyTree().get_child_optional("short")));
  EXPECT_EQ(std::get<std::string_view>(moved_store.getPropertyTree().get_child("v").data()),
            "second_version");
  EXPECT_EQ(std::get<int64_t>(moved_store.getPropertyTree().get_child("count").data()), 99);
}

TEST(EnvoyHardeningTest, PropertyStoreNumberEdgeCasesAndMalformedJson) {
  Common::PropertyStore store;
  const std::string json = std::string(R"({
    "dash": "-",
    "neg_dot": "-.5",
    "overflow_int": "999999999999999999999999999999",
    "utf8_str": ")") + "caf\xc3\xa9-\xe4\xb8\xad\xe6\x96\x87" +
                           std::string(R"(",
    "valid_int": -42,
    "valid_float": 3.14,
    "flag_true": true,
    "flag_false": false,
    "nothing": null
  })");
  auto res = store.loadFromJsonString(json);
  ASSERT_TRUE(res.has_value()) << res.error();

  const auto& tree = store.getPropertyTree();
  // "-" and "-.5" and int64 overflow must stay strings (not silently become 0).
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(tree.get_child("dash").data()));
  EXPECT_EQ(std::get<std::string_view>(tree.get_child("dash").data()), "-");
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(tree.get_child("neg_dot").data()));
  EXPECT_EQ(std::get<std::string_view>(tree.get_child("neg_dot").data()), "-.5");
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(tree.get_child("overflow_int").data()));
  EXPECT_EQ(std::get<std::string_view>(tree.get_child("overflow_int").data()),
            "999999999999999999999999999999");
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(tree.get_child("utf8_str").data()));
  EXPECT_EQ(std::get<int64_t>(tree.get_child("valid_int").data()), -42);
  EXPECT_EQ(std::get<int64_t>(tree.get_child("valid_float").data()), 314);
  EXPECT_EQ(std::get<int64_t>(tree.get_child("flag_true").data()), 1);
  EXPECT_EQ(std::get<int64_t>(tree.get_child("flag_false").data()), 0);
  EXPECT_TRUE(IS_EMPTY_VARIANT(tree.get_child("nothing").data()));

  // Malformed JSON must fail AND preserve previous valid state transactionally.
  auto bad = store.loadFromJsonString("{ invalid json");
  EXPECT_FALSE(bad.has_value());
  EXPECT_EQ(std::get<int64_t>(store.getPropertyTree().get_child("valid_int").data()), -42);

  // Overly deeply nested JSON must be rejected before Boost's recursive parser runs.
  std::string deep;
  for (int i = 0; i < 200; ++i) {
    deep += R"({"a":)";
  }
  deep += "1";
  for (int i = 0; i < 200; ++i) {
    deep += "}";
  }
  auto deep_res = store.loadFromJsonString(deep, /*max_depth=*/64);
  EXPECT_FALSE(deep_res.has_value());
  EXPECT_EQ(std::get<int64_t>(store.getPropertyTree().get_child("valid_int").data()), -42);
}

// ============================================================================
// 3. EngineSnapshotManager Lock-Free RCU Hot-Reload
// ============================================================================

TEST(EnvoyHardeningTest, EngineSnapshotManagerHotReloadAndFailurePreservesActive) {
  EngineSnapshotManager manager;
  EXPECT_FALSE(manager.hasEngine());
  EXPECT_FALSE(static_cast<bool>(manager.acquireTransaction()));

  const std::string rules_v1 = R"(
      SecRuleEngine On
      SecRule ARGS:q "@streq hello" "id:1001,phase:1,pass,t:none,setvar:tx.rule_ver=1")";
  const std::string rules_v2 = R"(
      SecRuleEngine On
      SecRule ARGS:q "@streq hello" "id:1001,phase:1,pass,t:none,setvar:tx.rule_ver=2")";

  auto v1 = manager.reloadFromDirectives(rules_v1);
  ASSERT_TRUE(v1.has_value()) << v1.error();
  EXPECT_EQ(*v1, 1u);

  // Hold an in-flight v1 transaction across the hot-reload to v2.
  auto inflight_v1 = manager.acquireTransaction();
  ASSERT_TRUE(static_cast<bool>(inflight_v1));

  auto v2 = manager.reloadFromDirectives(rules_v2);
  ASSERT_TRUE(v2.has_value()) << v2.error();
  EXPECT_EQ(*v2, 2u);

  // Execute in-flight v1 transaction after v2 is published: must still evaluate v1 safely.
  inflight_v1->processUri("/test?q=hello", "GET", "1.1");
  inflight_v1->processRequestHeaders(nullptr, nullptr, 0);
  ASSERT_TRUE(inflight_v1->hasVariable("", "rule_ver"));
  EXPECT_EQ(std::get<int64_t>(inflight_v1->getVariable("", "rule_ver")), 1);

  // New transaction sees v2.
  auto tx_v2 = manager.acquireTransaction();
  ASSERT_TRUE(static_cast<bool>(tx_v2));
  tx_v2->processUri("/test?q=hello", "GET", "1.1");
  tx_v2->processRequestHeaders(nullptr, nullptr, 0);
  ASSERT_TRUE(tx_v2->hasVariable("", "rule_ver"));
  EXPECT_EQ(std::get<int64_t>(tx_v2->getVariable("", "rule_ver")), 2);

  // Failed reload must not disturb active v2 snapshot.
  auto bad = manager.reloadFromDirectives("SecRule INVALID SYNTAX @@@");
  EXPECT_FALSE(bad.has_value());
  EXPECT_EQ(manager.version(), 2u);
  auto info = manager.info();
  EXPECT_EQ(info.reload_success_count, 2u);
  EXPECT_EQ(info.reload_failure_count, 1u);
}

TEST(EnvoyHardeningTest, EngineSnapshotManagerConcurrentHotReload8Threads) {
  auto make_rules = [](int ver) {
    return "SecRuleEngine On\n"
           "SecRule ARGS:x \"@rx ^attack_[0-9]+$\" "
           "\"id:2001,phase:1,pass,t:none,setvar:tx.ver=" +
           std::to_string(ver) + "\"\n";
  };

  EngineSnapshotManager manager;
  ASSERT_TRUE(manager.reloadFromDirectives(make_rules(1)).has_value());

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> total_tx{0};
  std::vector<std::thread> workers;

  for (int w = 0; w < 8; ++w) {
    workers.emplace_back([&, w]() {
      int iter = 0;
      while (!stop.load(std::memory_order_acquire) || iter < 40) {
        auto lease = manager.acquireTransaction();
        ASSERT_TRUE(static_cast<bool>(lease));
        std::string uri = "/api?x=attack_" + std::to_string(w * 100 + (iter % 50));
        lease->processUri(uri, "GET", "1.1");
        lease->processRequestHeaders(nullptr, nullptr, 0);
        ASSERT_TRUE(lease->hasVariable("", "ver"));
        const int64_t ver = std::get<int64_t>(lease->getVariable("", "ver"));
        EXPECT_GE(ver, 1);
        EXPECT_LE(ver, 11);
        total_tx.fetch_add(1, std::memory_order_relaxed);
        ++iter;
      }
    });
  }

  // Control plane reloads on the main thread while 8 worker threads continuously evaluate traffic.
  for (int ver = 2; ver <= 11; ++ver) {
    auto r = manager.reloadFromDirectives(make_rules(ver));
    ASSERT_TRUE(r.has_value()) << r.error();
    std::this_thread::yield();
  }

  stop.store(true, std::memory_order_release);
  for (auto& th : workers) {
    th.join();
  }

  EXPECT_EQ(manager.version(), 11u);
  EXPECT_GE(total_tx.load(), 320u);
}

// ============================================================================
// 4. EvaluationBudget CPU Step / Wall-Clock Circuit Breaker
// ============================================================================

TEST(EnvoyHardeningTest, EvaluationBudgetDisabledStepAndTimeLimits) {
  // Disabled budget: never trips.
  {
    Common::EvaluationBudget disabled;
    EXPECT_FALSE(disabled.enabled());
    for (int i = 0; i < 1000; ++i) {
      EXPECT_TRUE(disabled.consume(10));
    }
    EXPECT_FALSE(disabled.isTripped());
  }

  // Step limit with FailOpen vs FailClosed + metrics.
  Common::EvaluationBudgetMetrics metrics;
  {
    Common::EvaluationBudgetConfig cfg;
    cfg.max_steps = 5;
    cfg.policy = Common::BudgetExceededPolicy::FailOpen;
    Common::EvaluationBudget budget(cfg, &metrics);

    for (int i = 0; i < 5; ++i) {
      EXPECT_TRUE(budget.consume(1));
    }
    EXPECT_EQ(budget.remainingSteps(), 0u);
    EXPECT_FALSE(budget.consume(1));
    EXPECT_TRUE(budget.isTripped());
    EXPECT_EQ(budget.tripReason(), Common::BudgetTripReason::StepLimit);
    EXPECT_FALSE(budget.shouldBlockOnTrip());
  }

  {
    Common::EvaluationBudgetConfig cfg;
    cfg.max_duration_ns = 5'000'000; // 5ms
    cfg.clock_check_stride = 4;
    cfg.policy = Common::BudgetExceededPolicy::FailClosed;
    Common::EvaluationBudget budget(cfg, &metrics);

    const auto t0 = Common::EvaluationBudget::Clock::now();
    budget.start(t0);
    EXPECT_TRUE(budget.consumeAt(1, t0 + 1ms));
    EXPECT_TRUE(budget.consumeAt(1, t0 + 2ms));
    EXPECT_TRUE(budget.consumeAt(1, t0 + 3ms));
    // 4th step hits clock_check_stride and sees 6ms >= 5ms -> trips TimeLimit.
    EXPECT_FALSE(budget.consumeAt(1, t0 + 6ms));
    EXPECT_TRUE(budget.isTripped());
    EXPECT_EQ(budget.tripReason(), Common::BudgetTripReason::TimeLimit);
    EXPECT_TRUE(budget.shouldBlockOnTrip());
  }

  auto snap = metrics.snapshot();
  EXPECT_EQ(snap.transactions_checked, 2u);
  EXPECT_EQ(snap.step_limit_trips, 1u);
  EXPECT_EQ(snap.time_limit_trips, 1u);
  EXPECT_EQ(snap.fail_open_decisions, 1u);
  EXPECT_EQ(snap.fail_closed_decisions, 1u);
  EXPECT_EQ(snap.total_steps_consumed, 10u);
}

TEST(EnvoyHardeningTest, EvaluationBudgetConcurrentMetrics8Threads) {
  Common::EvaluationBudgetMetrics metrics;
  Common::EvaluationBudgetConfig cfg;
  cfg.max_steps = 10;
  cfg.policy = Common::BudgetExceededPolicy::FailOpen;

  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 100; ++i) {
        Common::EvaluationBudget budget(cfg, &metrics);
        for (int s = 0; s < 11; ++s) {
          (void)budget.consume(1);
        }
        EXPECT_TRUE(budget.isTripped());
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }

  auto snap = metrics.snapshot();
  EXPECT_EQ(snap.transactions_checked, 800u);
  EXPECT_EQ(snap.step_limit_trips, 800u);
  EXPECT_EQ(snap.fail_open_decisions, 800u);
  EXPECT_EQ(snap.total_steps_consumed, 8800u);
}

TEST(EnvoyHardeningTest, EvaluationBudgetWiredIntoTransactionProcess) {
  const std::string rules = R"(
      SecRuleEngine On
      SecRule ARGS:q "@streq hit" "id:6001,phase:1,pass,t:none,setvar:tx.r1=1"
      SecRule ARGS:q "@streq hit" "id:6002,phase:1,pass,t:none,setvar:tx.r2=1"
      SecRule ARGS:q "@streq hit" "id:6003,phase:1,deny,t:none,setvar:tx.r3=1")";

  // FailOpen: stop after 2 evaluated rules and allow request through.
  {
    Engine engine(spdlog::level::off);
    ASSERT_TRUE(engine.load(rules).has_value());
    engine.init();

    Common::EvaluationBudgetConfig cfg;
    cfg.max_steps = 2;
    cfg.policy = Common::BudgetExceededPolicy::FailOpen;
    engine.setEvaluationBudget(cfg);

    {
      auto tx = engine.makeTransaction();
      tx->processUri("/test?q=hit", "GET", "1.1");
      const bool allowed = tx->processRequestHeaders(nullptr, nullptr, 0);
      EXPECT_TRUE(allowed);
      EXPECT_TRUE(tx->evaluationBudget().isTripped());
      EXPECT_EQ(tx->evaluationBudget().tripReason(), Common::BudgetTripReason::StepLimit);
      EXPECT_TRUE(tx->hasVariable("", "r1"));
      EXPECT_TRUE(tx->hasVariable("", "r2"));
      EXPECT_FALSE(tx->hasVariable("", "r3"));
    }

    auto snap = engine.evaluationBudgetMetrics().snapshot();
    EXPECT_EQ(snap.transactions_checked, 1u);
    EXPECT_EQ(snap.step_limit_trips, 1u);
    EXPECT_EQ(snap.fail_open_decisions, 1u);
  }

  // FailClosed: stop after 1 evaluated rule and reject request.
  {
    Engine engine(spdlog::level::off);
    ASSERT_TRUE(engine.load(rules).has_value());
    engine.init();

    Common::EvaluationBudgetConfig cfg;
    cfg.max_steps = 1;
    cfg.policy = Common::BudgetExceededPolicy::FailClosed;
    engine.setEvaluationBudget(cfg);

    {
      auto tx = engine.makeTransaction();
      tx->processUri("/test?q=hit", "GET", "1.1");
      const bool allowed = tx->processRequestHeaders(nullptr, nullptr, 0);
      EXPECT_FALSE(allowed);
      EXPECT_TRUE(tx->evaluationBudget().isTripped());
      EXPECT_TRUE(tx->evaluationBudget().shouldBlockOnTrip());
      EXPECT_TRUE(tx->hasVariable("", "r1"));
      EXPECT_FALSE(tx->hasVariable("", "r2"));
    }

    auto snap = engine.evaluationBudgetMetrics().snapshot();
    EXPECT_EQ(snap.transactions_checked, 1u);
    EXPECT_EQ(snap.step_limit_trips, 1u);
    EXPECT_EQ(snap.fail_closed_decisions, 1u);
  }
}

// ============================================================================
// 5. RedactionPlan Overlap Merge, In-Place Masking & Reversible DLP Tokens
// ============================================================================

TEST(EnvoyHardeningTest, RedactionOverlapMergeStaticAndInPlaceMask) {
  const std::string input = "user=alice@example.com;ssn=123-45-6789;ok=1";
  Common::RedactionPlan plan;
  // Overlapping spans on email with different priorities.
  plan.addSpan(5, 16, "EMAIL_PART", /*priority=*/1, "[LOW]");
  plan.addSpan(10, 22, "EMAIL", /*priority=*/5, "[EMAIL]");
  // Adjacent non-overlapping spans stay separate; out-of-bounds span is clamped; empty span dropped.
  plan.addSpan(27, 38, "SSN", /*priority=*/3);
  plan.addSpan(38, 38, "EMPTY");
  plan.addSpan(100, 200, "OOB");

  auto merged = plan.mergeSpans(input.size());
  ASSERT_EQ(merged.size(), 2u);
  EXPECT_EQ(merged[0].start, 5u);
  EXPECT_EQ(merged[0].end, 22u);
  EXPECT_EQ(merged[0].category, "EMAIL");
  EXPECT_EQ(merged[1].start, 27u);
  EXPECT_EQ(merged[1].end, 38u);
  EXPECT_EQ(merged[1].category, "SSN");

  auto static_res = plan.applyStatic(input, "[REDACTED]");
  EXPECT_EQ(static_res.output, "user=[EMAIL];ssn=[REDACTED];ok=1");
  EXPECT_EQ(static_res.bytes_redacted, 17u + 11u);

  std::string inplace = input;
  const size_t masked = plan.applyInPlace(inplace, '*');
  EXPECT_EQ(masked, 28u);
  EXPECT_EQ(inplace, "user=*****************;ssn=***********;ok=1");
}

TEST(EnvoyHardeningTest, RedactionReversibleTokenizationAndCollisionAvoidance) {
  // Input already contains literal "[EMAIL_1]" AND repeats the same secret twice.
  const std::string input =
      "Note [EMAIL_1]: contact bob@corp.io or bob@corp.io, secret=[SSN_1], ssn=999-88-7777";
  const size_t e1 = input.find("bob@corp.io");
  const size_t e2 = input.find("bob@corp.io", e1 + 1);
  const size_t s1 = input.find("999-88-7777");

  Common::RedactionPlan plan;
  plan.addSpan(e1, e1 + 11, "EMAIL");
  plan.addSpan(e2, e2 + 11, "EMAIL");
  plan.addSpan(s1, s1 + 11, "SSN");

  auto res = plan.applyReversible(input, /*deduplicate_values=*/true);
  // "[EMAIL_1]" and "[SSN_1]" exist literally in input, so generator skips to _2!
  EXPECT_EQ(res.output,
            "Note [EMAIL_1]: contact [EMAIL_2] or [EMAIL_2], secret=[SSN_1], ssn=[SSN_2]");
  EXPECT_EQ(res.token_to_original.size(), 2u);
  EXPECT_EQ(res.token_to_original.at("[EMAIL_2]"), "bob@corp.io");
  EXPECT_EQ(res.token_to_original.at("[SSN_2]"), "999-88-7777");

  // Single-pass restore must recover the exact original string without touching literal tokens.
  EXPECT_EQ(res.restore(res.output), input);

  // Also test restoring an LLM response that echoes tokens back in a different order.
  const std::string llm_reply = "I emailed [EMAIL_2] regarding [SSN_2] (see [EMAIL_1]).";
  EXPECT_EQ(res.restore(llm_reply),
            "I emailed bob@corp.io regarding 999-88-7777 (see [EMAIL_1]).");

  // Category containing ']' (e.g. "A]B" -> "[A]B_1]") must still restore accurately.
  const std::string bracket_in = "secret=top_secret_val";
  Common::RedactionPlan bracket_plan;
  bracket_plan.addSpan(7, bracket_in.size(), "A]B");
  auto bracket_res = bracket_plan.applyReversible(bracket_in);
  EXPECT_EQ(bracket_res.output, "secret=[A]B_1]");
  EXPECT_EQ(bracket_res.restore(bracket_res.output), bracket_in);
}

// ============================================================================
// 6. StreamingMatcher HS_MODE_STREAM Chunked / SSE Scanning & DLP Integration
// ============================================================================

TEST(EnvoyHardeningTest, StreamingMatcherChunkBoundaryAndDlpRedaction) {
  std::vector<Common::StreamingPattern> patterns = {
      {/*id=*/1, "sk-[A-Za-z0-9]{16}", /*literal=*/false, /*caseless=*/false,
       /*som_leftmost=*/true, /*single_match=*/false, /*dotall=*/false},
      {/*id=*/2, "[0-9]{3}-[0-9]{2}-[0-9]{4}", false, false, true, false, false},
      {/*id=*/3, "CONFIDENTIAL", /*literal=*/true, /*caseless=*/true, true, false, false},
  };

  auto matcher_res = Common::StreamingMatcher::compile(patterns);
  ASSERT_TRUE(matcher_res.has_value()) << matcher_res.error();
  auto matcher = *matcher_res;
  EXPECT_GT(matcher->streamStateSize(), 0u);
  EXPECT_EQ(matcher->patternCount(), 3u);

  const std::string full_payload =
      "data: token=sk-AbCdEf1234567890 next=123-45-6789 tag=confidential!\n";

  // Feed payload in tiny 3-byte chunks splitting right across every pattern boundary.
  auto stream_res = matcher->openStream();
  ASSERT_TRUE(stream_res.has_value()) << stream_res.error();
  auto stream = std::move(*stream_res);

  std::vector<Common::StreamMatch> matches;
  for (size_t off = 0; off < full_payload.size(); off += 3) {
    auto n = stream.scanCollect(std::string_view(full_payload).substr(off, 3), matches);
    ASSERT_TRUE(n.has_value()) << n.error();
  }
  ASSERT_TRUE(stream.closeCollect(matches).has_value());
  EXPECT_FALSE(stream.isOpen());
  EXPECT_EQ(stream.bytesScanned(), full_payload.size());

  // Feed detected streaming spans directly into RedactionPlan!
  Common::RedactionPlan plan;
  for (const auto& m : matches) {
    const std::string cat = (m.id == 1) ? "API_KEY" : (m.id == 2 ? "SSN" : "SECRET");
    plan.addSpan(static_cast<size_t>(m.from), static_cast<size_t>(m.to), cat);
  }

  auto redacted = plan.applyReversible(full_payload);
  EXPECT_EQ(redacted.output, "data: token=[API_KEY_1] next=[SSN_1] tag=[SECRET_1]!\n");
  EXPECT_EQ(redacted.restore(redacted.output), full_payload);
}

TEST(EnvoyHardeningTest, StreamingMatcherByteLimitResetAndErrorHandling) {
  // Invalid empty pattern list & invalid regex must fail cleanly without leaking.
  EXPECT_FALSE(Common::StreamingMatcher::compile({}).has_value());
  EXPECT_FALSE(Common::StreamingMatcher::compile({{1, "(unclosed", false}}).has_value());

  Common::StreamingMatcherConfig cfg;
  cfg.max_stream_bytes = 12;
  auto matcher_res = Common::StreamingMatcher::compile(
      {{1, "SECRET", /*literal=*/true, false, true, false, false}}, cfg);
  ASSERT_TRUE(matcher_res.has_value()) << matcher_res.error();
  auto matcher = *matcher_res;

  auto stream_res = matcher->openStream();
  ASSERT_TRUE(stream_res.has_value());
  auto stream = std::move(*stream_res);

  std::vector<Common::StreamMatch> hits;
  // "hello SECRET world" has SECRET at bytes [6, 12); byte limit 12 scans "hello SECRET" only.
  auto scanned = stream.scanCollect("hello SECRET world", hits);
  ASSERT_TRUE(scanned.has_value());
  EXPECT_EQ(*scanned, 12u);
  EXPECT_TRUE(stream.byteLimitExceeded());
  ASSERT_EQ(hits.size(), 1u);
  EXPECT_EQ(hits[0].from, 6u);
  EXPECT_EQ(hits[0].to, 12u);

  // Reset reuses the open stream cleanly.
  ASSERT_TRUE(stream.reset().has_value());
  EXPECT_EQ(stream.bytesScanned(), 0u);
  EXPECT_FALSE(stream.byteLimitExceeded());

  // Early termination when callback returns false.
  size_t cb_calls = 0;
  auto s2 = stream.scan("SECRETSECRET", [&](const Common::StreamMatch&) {
    ++cb_calls;
    return false; // Stop immediately after first match
  });
  ASSERT_TRUE(s2.has_value());
  EXPECT_EQ(cb_calls, 1u);
  EXPECT_TRUE(stream.isTerminated());
  ASSERT_TRUE(stream.close().has_value());
}

TEST(EnvoyHardeningTest, StreamingMatcherConcurrent8Threads) {
  Common::StreamingMatcherConfig cfg;
  cfg.max_cached_scratches = 8;
  auto matcher_res = Common::StreamingMatcher::compile(
      {
          {1, "sk-[A-Za-z0-9]{10}", false, false, true, false, false},
          {2, "PROMPT_INJECTION", true, true, true, false, false},
      },
      cfg);
  ASSERT_TRUE(matcher_res.has_value()) << matcher_res.error();
  auto matcher = *matcher_res;

  std::atomic<uint64_t> total_matches{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t]() {
      const std::string msg =
          "chunk-" + std::to_string(t) + ": sk-Ab12Cd34Ef and prompt_injection!";
      for (int iter = 0; iter < 50; ++iter) {
        auto s_res = matcher->openStream();
        ASSERT_TRUE(s_res.has_value());
        auto s = std::move(*s_res);
        std::vector<Common::StreamMatch> hits;
        for (size_t off = 0; off < msg.size(); off += 5) {
          ASSERT_TRUE(s.scanCollect(std::string_view(msg).substr(off, 5), hits).has_value());
        }
        ASSERT_TRUE(s.closeCollect(hits).has_value());
        EXPECT_EQ(hits.size(), 2u);
        total_matches.fetch_add(hits.size(), std::memory_order_relaxed);
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  EXPECT_EQ(total_matches.load(), 8u * 50u * 2u);
  EXPECT_LE(matcher->cachedScratchCount(), 8u);
}

} // namespace Integration
} // namespace Wge
