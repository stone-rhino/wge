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
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <gtest/gtest.h>

#include "common/evaluation_budget.h"
#include "common/field_contract.h"
#include "common/property_store.h"
#include "config.h"
#include "engine.h"
#include "engine_snapshot.h"
#include "persistent_storage/storage.h"

namespace Wge {
namespace Integration {

using namespace std::chrono_literals;

namespace {
struct SimpleHeaderProvider {
  std::unordered_multimap<std::string, std::string> headers;

  HeaderFind findFn() const {
    return [this](const std::string& key) {
      std::vector<std::string_view> out;
      auto range = headers.equal_range(key);
      for (auto it = range.first; it != range.second; ++it) {
        out.emplace_back(it->second);
      }
      return out;
    };
  }

  HeaderTraversal traversalFn() const {
    return [this](HeaderTraversalCallback cb) {
      for (const auto& [k, v] : headers) {
        if (!cb(k, v)) {
          break;
        }
      }
    };
  }
};
} // namespace

// ============================================================================
// 1. Anti-DoS Config Caps, Inner-Loop EvaluationBudget & TransactionStats
// ============================================================================

TEST(StabilityAndAdversarialTest, AntiDoSConfigDefaultsAndTransactionStats) {
  EngineConfig cfg;
  // All opt-in Anti-DoS caps default to 0 (unlimited) for 100% backwards compatibility.
  EXPECT_EQ(cfg.max_json_depth_, 0u);
  EXPECT_EQ(cfg.max_xml_depth_, 0u);
  EXPECT_EQ(cfg.max_multipart_parts_, 0u);
  EXPECT_EQ(cfg.max_query_params_, 0u);
  EXPECT_EQ(cfg.max_transform_output_bytes_, 0u);
  EXPECT_EQ(cfg.evaluation_budget_.check_interval_steps_, 16u);
  EXPECT_FALSE(cfg.evaluation_budget_.enabled());

  // Inner-loop amortized budget check over 5,000 items.
  Common::EvaluationBudgetMetrics metrics;
  Common::EvaluationBudgetConfig bcfg;
  bcfg.max_steps = 100;
  bcfg.check_interval_steps_ = 16;
  bcfg.policy = Common::BudgetExceededPolicy::FailClosed;

  Common::TransactionStats stats;
  {
    Common::EvaluationBudget budget(bcfg, &metrics);
    uint64_t pending = 0;
    size_t processed = 0;
    for (size_t i = 0; i < 5000; ++i) {
      if (!budget.consumeInner(pending, /*phase=*/2)) {
        break;
      }
      ++processed;
      ++stats.operator_evals;
    }
    (void)budget.flushInner(pending, /*phase=*/2);

    // Budget should trip right after crossing 100 steps (at 112 = 7 * 16).
    EXPECT_LT(processed, 150u);
    EXPECT_TRUE(budget.isTripped());
    EXPECT_EQ(budget.tripReason(), Common::BudgetTripReason::StepLimit);
    EXPECT_EQ(budget.tripPhase(), 2);
    EXPECT_TRUE(budget.shouldBlockOnTrip());

    stats.rules_evaluated = 10;
    stats.rules_gated_skipped = 90;
    stats.budget_tripped = budget.isTripped();
    stats.budget_trip_phase = budget.tripPhase();
    stats.total_eval_ns = 12345;
    EXPECT_TRUE(stats.budget_tripped);
    EXPECT_EQ(stats.budget_trip_phase, 2);

    // Zero-arg reset() preserves config/metrics and resets counters cleanly for TX reuse.
    budget.reset();
    EXPECT_FALSE(budget.isTripped());
    EXPECT_EQ(budget.stepsConsumed(), 0u);
    EXPECT_EQ(budget.tripPhase(), 0);
    EXPECT_TRUE(budget.consume(5, /*phase=*/1));
    EXPECT_EQ(budget.stepsConsumed(), 5u);
  }

  stats.reset();
  EXPECT_EQ(stats.rules_evaluated, 0u);
  EXPECT_EQ(stats.rules_gated_skipped, 0u);
  EXPECT_EQ(stats.operator_evals, 0u);
  EXPECT_FALSE(stats.budget_tripped);
  EXPECT_EQ(stats.budget_trip_phase, 0);
  EXPECT_EQ(stats.total_eval_ns, 0u);

  auto snap = metrics.snapshot();
  EXPECT_EQ(snap.transactions_checked, 2u);
  EXPECT_EQ(snap.step_limit_trips, 1u);
  EXPECT_EQ(snap.fail_closed_decisions, 1u);
}

// ============================================================================
// 2. Deeply Nested JSON & XML, Unclosed Tags, Malformed CDATA
// ============================================================================

TEST(StabilityAndAdversarialTest, DeeplyNestedJsonXmlAndMalformedCdata) {
  const std::string directives = R"SECLANG(
      SecRuleEngine On
      SecRequestBodyAccess On
      SecRequestBodyLimit 1048576
      SecRequestBodyNoFilesLimit 1048576
      SecRequestBodyJsonDepthLimit 128
      SecRule REQUEST_HEADERS:Content-Type "@contains application/json" \
        "id:7001,phase:1,pass,t:none,ctl:requestBodyProcessor=JSON"
      SecRule REQUEST_HEADERS:Content-Type "@contains application/xml" \
        "id:7002,phase:1,pass,t:none,ctl:requestBodyProcessor=XML"
      SecRule ARGS "@rx (?i)<script|union\s+select" \
        "id:7003,phase:2,pass,t:none,setvar:tx.attack=1"
      SecRule XML:/* "@rx (?i)<script|union\s+select" \
        "id:7004,phase:2,pass,t:none,setvar:tx.xml_attack=1")SECLANG";

  Engine engine(spdlog::level::off);
  auto load_res = engine.load(directives);
  ASSERT_TRUE(load_res.has_value()) << load_res.error();
  engine.init();

  // 2a. 500-level deeply nested JSON object & array against Transaction JSON processor + PropertyStore.
  {
    std::string deep_obj;
    deep_obj.reserve(4096);
    for (int i = 0; i < 500; ++i) {
      deep_obj += R"({"a":)";
    }
    deep_obj += R"("union select 1")";
    for (int i = 0; i < 500; ++i) {
      deep_obj += "}";
    }

    std::string deep_arr(500, '[');
    deep_arr += "1";
    deep_arr.append(500, ']');

    // PropertyStore must reject 500-level nesting cleanly without stack overflow.
    Common::PropertyStore pstore;
    EXPECT_FALSE(pstore.loadFromJsonString(deep_obj, /*max_depth=*/128).has_value());
    EXPECT_FALSE(pstore.loadFromJsonString(deep_arr, /*max_depth=*/128).has_value());

    SimpleHeaderProvider hp;
    hp.headers.emplace("content-type", "application/json");
    for (const auto& body : {deep_obj, deep_arr}) {
      auto tx = engine.makeTransaction();
      tx->processUri("/api/json", "POST", "1.1");
      tx->processRequestHeaders(hp.findFn(), hp.traversalFn(), hp.headers.size());
      (void)tx->processRequestBody(body);
    }
  }

  // 2b. 500-level deeply nested XML, unclosed tags, and malformed CDATA sections.
  {
    std::string deep_xml;
    deep_xml.reserve(4096);
    for (int i = 0; i < 500; ++i) {
      deep_xml += "<x>";
    }
    deep_xml += "payload";
    for (int i = 0; i < 500; ++i) {
      deep_xml += "</x>";
    }

    const std::vector<std::string> xml_payloads = {
        deep_xml,
        "<a><b><c><d>unclosed_payload",
        "</closing></only><tag attr=\"unterminated>",
        "<root><![CDATA[unterminated ] ]]> trailing <script>alert(1)</script></root>",
        "<root><![CDATA[no close tag at all",
        "<root><a/>text after self-close <script>alert(1)</script></root>",
    };

    SimpleHeaderProvider hp;
    hp.headers.emplace("content-type", "application/xml");
    for (const auto& body : xml_payloads) {
      auto tx = engine.makeTransaction();
      tx->processUri("/api/xml", "POST", "1.1");
      tx->processRequestHeaders(hp.findFn(), hp.traversalFn(), hp.headers.size());
      (void)tx->processRequestBody(body);
    }
  }
}

// ============================================================================
// 3. Truncated / NUL-Embedded / Pathological Multipart Boundaries
// ============================================================================

TEST(StabilityAndAdversarialTest, PathologicalAndNulEmbeddedMultipartPayloads) {
  const std::string directives = R"SECLANG(
      SecRuleEngine On
      SecRequestBodyAccess On
      SecRequestBodyLimit 2097152
      SecRule ARGS "@rx (?i)union\s+select" "id:7101,phase:2,pass,t:none,setvar:tx.mp_sqli=1")SECLANG";

  Engine engine(spdlog::level::off);
  ASSERT_TRUE(engine.load(directives).has_value());
  engine.init();

  SimpleHeaderProvider hp;
  hp.headers.emplace("content-type", "multipart/form-data; boundary=----WgeBound");

  // 3a. Truncated part headers + missing closing boundary.
  {
    const std::string truncated = "------WgeBound\r\n"
                                  "Content-Disposition: form-data; name=\"field1\"\r\n\r\n"
                                  "value1\r\n"
                                  "------WgeBound\r\n"
                                  "Content-Disposition: form-data; name=\"trunc";
    auto tx = engine.makeTransaction();
    tx->processUri("/upload", "POST", "1.1");
    tx->processRequestHeaders(hp.findFn(), hp.traversalFn(), hp.headers.size());
    (void)tx->processRequestBody(truncated);
  }

  // 3b. Embedded NUL bytes + near-boundary "--" lines inside body (anti-truncation bypass).
  {
    std::string nul_mp = "------WgeBound\r\n"
                         "Content-Disposition: form-data; name=\"p1\"\r\n\r\n"
                         "prefix";
    nul_mp.push_back('\0');
    nul_mp += "\r\n------WgeBoun\r\n--not-a-boundary\r\n------WgeBoundExtra\r\n"
              "UNION SELECT 1,2,3\r\n"
              "------WgeBound--\r\n";

    auto tx = engine.makeTransaction();
    tx->processUri("/upload", "POST", "1.1");
    tx->processRequestHeaders(hp.findFn(), hp.traversalFn(), hp.headers.size());
    (void)tx->processRequestBody(nul_mp);
    EXPECT_TRUE(tx->hasVariable("", "mp_sqli"));
  }

  // 3c. High part-count multipart flood (300 parts).
  {
    std::string many_parts;
    many_parts.reserve(32768);
    for (int i = 0; i < 300; ++i) {
      many_parts += "------WgeBound\r\nContent-Disposition: form-data; name=\"k" +
                    std::to_string(i) + "\"\r\n\r\nv" + std::to_string(i) + "\r\n";
    }
    many_parts += "------WgeBound--\r\n";

    auto tx = engine.makeTransaction();
    tx->processUri("/upload", "POST", "1.1");
    tx->processRequestHeaders(hp.findFn(), hp.traversalFn(), hp.headers.size());
    (void)tx->processRequestBody(many_parts);
  }
}

// ============================================================================
// 4. Massive Query-String Flood (5,000 params) + Large URL-Encoded Body
// ============================================================================

TEST(StabilityAndAdversarialTest, MassiveQueryFloodAndHugeUrlEncodedBody) {
  const std::string directives = R"SECLANG(
      SecRuleEngine On
      SecRequestBodyAccess On
      SecRequestBodyLimit 1048576
      SecRequestBodyNoFilesLimit 1048576
      SecRule ARGS "@rx (?i)union\s+select" "id:7201,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.sqli=1"
      SecRule &ARGS_GET "@gt 1000" "id:7202,phase:1,pass,t:none,setvar:tx.param_flood=1")SECLANG";

  Engine engine(spdlog::level::off);
  ASSERT_TRUE(engine.load(directives).has_value());
  engine.init();

  // Build 5,000 query-string parameters.
  std::string uri = "/search?";
  uri.reserve(70000);
  for (int i = 0; i < 5000; ++i) {
    if (i > 0) {
      uri.push_back('&');
    }
    uri += "p";
    uri += std::to_string(i);
    uri += "=val_";
    uri += std::to_string(i);
  }

  // Build ~128KB URL-encoded body ending with an obfuscated SQLi token.
  std::string body = "blob=";
  body.reserve(140000);
  for (int i = 0; i < 8000; ++i) {
    body += "hello%20world%21";
  }
  body += "&tail=1%20UNION%20SELECT%20password";

  SimpleHeaderProvider hp;
  hp.headers.emplace("content-type", "application/x-www-form-urlencoded");

  auto tx = engine.makeTransaction();
  tx->processUri(uri, "POST", "1.1");
  tx->processRequestHeaders(hp.findFn(), hp.traversalFn(), hp.headers.size());
  tx->processRequestBody(body);

  EXPECT_TRUE(tx->hasVariable("", "param_flood"));
  EXPECT_TRUE(tx->hasVariable("", "sqli"));
}

// ============================================================================
// 5. ReDoS Backtracking Protection + EvaluationBudget FailOpen / FailClosed
// ============================================================================

TEST(StabilityAndAdversarialTest, RedosPcreMatchLimitAndEvaluationBudgetGuardrails) {
  // Backreference / lookahead forces PCRE2 engine (instead of RE2) to exercise SecPcreMatchLimit.
  const std::string redos_rules = R"SECLANG(
      SecRuleEngine On
      SecPcreMatchLimit 1000
      SecRule ARGS:q "@rx ^(a+)+(?=b)$" "id:7301,phase:1,pass,t:none,setvar:tx.redos_hit=1"
      SecRule ARGS:q "@rx (a+)+\1b" "id:7302,phase:1,pass,capture,t:none,setvar:tx.redos_hit2=1")SECLANG";

  Engine redos_engine(spdlog::level::off);
  ASSERT_TRUE(redos_engine.load(redos_rules).has_value());
  redos_engine.init();

  const auto start = std::chrono::steady_clock::now();
  {
    auto tx = redos_engine.makeTransaction();
    // 32 'a's followed by '!' triggers exponential backtracking without pcre_match_limit.
    tx->processUri("/redos?q=aaaaaaaaaaaaaaaaaaaaaaaaaaaaaaaa!", "GET", "1.1");
    EXPECT_TRUE(tx->processRequestHeaders(nullptr, nullptr, 0));
    EXPECT_FALSE(tx->hasVariable("", "redos_hit"));
    EXPECT_FALSE(tx->hasVariable("", "redos_hit2"));
  }
  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start)
                              .count();
  // Must complete well under 2 seconds even under ASan/TSan instrumentation.
  EXPECT_LT(elapsed_ms, 2000);

  // Build 40 rules to verify deterministic EvaluationBudget FailOpen & FailClosed tripping.
  std::string many_rules = "SecRuleEngine On\n";
  for (int i = 0; i < 40; ++i) {
    many_rules += "SecRule ARGS:q \"@streq trigger\" \"id:" + std::to_string(7400 + i) +
                  ",phase:1,pass,t:none,setvar:tx.step_" + std::to_string(i) + "=1\"\n";
  }

  // Step limit with FailOpen.
  {
    Engine eng(spdlog::level::off);
    ASSERT_TRUE(eng.load(many_rules).has_value());
    eng.init();
    Common::EvaluationBudgetConfig cfg;
    cfg.max_steps = 5;
    cfg.policy = Common::BudgetExceededPolicy::FailOpen;
    eng.setEvaluationBudget(cfg);

    auto tx = eng.makeTransaction();
    tx->processUri("/test?q=trigger", "GET", "1.1");
    EXPECT_TRUE(tx->processRequestHeaders(nullptr, nullptr, 0));
    EXPECT_TRUE(tx->evaluationBudget().isTripped());
    EXPECT_EQ(tx->evaluationBudget().tripReason(), Common::BudgetTripReason::StepLimit);
    EXPECT_TRUE(tx->hasVariable("", "step_4"));
    EXPECT_FALSE(tx->hasVariable("", "step_39"));
  }

  // Time limit (1ns) with FailClosed.
  {
    Engine eng(spdlog::level::off);
    ASSERT_TRUE(eng.load(many_rules).has_value());
    eng.init();
    Common::EvaluationBudgetConfig cfg;
    cfg.max_duration_ns = 1; // 1ns guarantees immediate TimeLimit trip on first stride check
    cfg.clock_check_stride = 1;
    cfg.policy = Common::BudgetExceededPolicy::FailClosed;
    eng.setEvaluationBudget(cfg);

    auto tx = eng.makeTransaction();
    tx->processUri("/test?q=trigger", "GET", "1.1");
    EXPECT_FALSE(tx->processRequestHeaders(nullptr, nullptr, 0));
    EXPECT_TRUE(tx->evaluationBudget().isTripped());
    EXPECT_EQ(tx->evaluationBudget().tripReason(), Common::BudgetTripReason::TimeLimit);
    EXPECT_TRUE(tx->evaluationBudget().shouldBlockOnTrip());
  }
}

// ============================================================================
// 6. 8-Thread Concurrent Hot-Reload + Adversarial Traffic + Bounded Storage Flood
// ============================================================================

TEST(StabilityAndAdversarialTest, ConcurrentHotReloadAdversarialTrafficAndStorageFlood8Threads) {
  auto build_rules = [](int ver) {
    return "SecRuleEngine On\n"
           "SecRequestBodyAccess On\n"
           "SecRequestBodyJsonDepthLimit 64\n"
           "SecRule REQUEST_HEADERS:Content-Type \"@contains application/json\" "
           "\"id:7500,phase:1,pass,t:none,ctl:requestBodyProcessor=JSON\"\n"
           "SecRule ARGS \"@rx (?i)<script|union\\s+select\" "
           "\"id:7501,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.ver=" +
           std::to_string(ver) + "\"\n";
  };

  EngineSnapshotManager snapshot_mgr;
  ASSERT_TRUE(snapshot_mgr.reloadFromDirectives(build_rules(1)).has_value());

  PersistentStorage::Storage::Config scfg;
  scfg.max_collections_per_type = 64;
  scfg.max_entries_per_collection = 16;
  scfg.collection_ttl = 50ms;
  scfg.default_entry_ttl = 50ms;
  PersistentStorage::Storage storage(scfg);

  // Pre-build adversarial bodies once so workers stress engine evaluation + storage flood.
  std::string deep_json;
  for (int i = 0; i < 120; ++i) {
    deep_json += R"({"a":)";
  }
  deep_json += R"("ok")";
  for (int i = 0; i < 120; ++i) {
    deep_json += "}";
  }

  std::string nul_body = "x=1";
  nul_body.push_back('\0');
  nul_body += "&y=%3Cscript%3Ealert(1)";

  std::atomic<bool> stop{false};
  std::atomic<uint64_t> processed{0};
  std::vector<std::thread> workers;

  for (int w = 0; w < 8; ++w) {
    workers.emplace_back([&, w]() {
      SimpleHeaderProvider json_hp;
      json_hp.headers.emplace("content-type", "application/json");
      SimpleHeaderProvider form_hp;
      form_hp.headers.emplace("content-type", "application/x-www-form-urlencoded");

      int iter = 0;
      while (!stop.load(std::memory_order_acquire) || iter < 30) {
        auto lease = snapshot_mgr.acquireTransaction();
        ASSERT_TRUE(static_cast<bool>(lease));

        const int mode = (iter + w) % 3;
        if (mode == 0) {
          const std::string json_uri = "/adv/json?id=" + std::to_string(iter);
          lease->processUri(json_uri, "POST", "1.1");
          lease->processRequestHeaders(json_hp.findFn(), json_hp.traversalFn(),
                                       json_hp.headers.size());
          (void)lease->processRequestBody(deep_json);
        } else if (mode == 1) {
          lease->processUri("/adv/form?a=1&b=2&c=UNION%20SELECT%201", "POST", "1.1");
          lease->processRequestHeaders(form_hp.findFn(), form_hp.traversalFn(),
                                       form_hp.headers.size());
          (void)lease->processRequestBody(nul_body);
          EXPECT_TRUE(lease->hasVariable("", "ver"));
        } else {
          const std::string clean_uri = "/adv/clean?page=" + std::to_string(iter % 10);
          lease->processUri(clean_uri, "GET", "1.1");
          lease->processRequestHeaders(nullptr, nullptr, 0);
          (void)lease->processRequestBody("");
        }

        // Concurrently flood unique IP keys into bounded PersistentStorage.
        std::string ip = "198.51." + std::to_string(w) + "." + std::to_string(iter);
        auto col = storage.getOrCreateCollection(PersistentStorage::Storage::Type::IP, ip);
        ASSERT_NE(col, nullptr);
        col->increment("req", 1, 50ms);
        (void)col->incrementSlidingWindow("rps", 100ms, 50, 1);

        processed.fetch_add(1, std::memory_order_relaxed);
        ++iter;
      }
    });
  }

  // Control plane hot-reloads on the main thread while workers fire adversarial traffic.
  for (int ver = 2; ver <= 8; ++ver) {
    auto r = snapshot_mgr.reloadFromDirectives(build_rules(ver));
    ASSERT_TRUE(r.has_value()) << r.error();
    std::this_thread::yield();
  }

  stop.store(true, std::memory_order_release);
  for (auto& th : workers) {
    th.join();
  }

  EXPECT_EQ(snapshot_mgr.version(), 8u);
  EXPECT_GE(processed.load(), 240u);
  EXPECT_LE(storage.collectionCount(PersistentStorage::Storage::Type::IP), 64u);
}

// ============================================================================
// 7. FieldContract & EndpointContract Positive Security Validator Tests
// ============================================================================

TEST(StabilityAndAdversarialTest, FieldContractStrictTypesAndEdgeCases) {
  using namespace Common;

  // Int64: bounds, min/max, overflow, and injection rejection.
  {
    FieldContract fc{.name = "age", .type = FieldType::Int64, .min_int = -100, .max_int = 150};
    EXPECT_EQ(fc.validate("0").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("-100").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("150").verdict, ContractVerdict::FastAllow);

    auto r_high = fc.validate("151");
    EXPECT_EQ(r_high.verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(r_high.reason, ViolationReason::RangeViolation);

    auto r_ovf = fc.validate("9223372036854775808");
    EXPECT_EQ(r_ovf.verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(r_ovf.reason, ViolationReason::RangeViolation);

    EXPECT_EQ(fc.validate("1 OR 1=1").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("+10").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("-").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("").verdict, ContractVerdict::BlockViolation);
  }

  // UInt64: exact boundary + negative/overflow rejection.
  {
    FieldContract fc{.name = "limit", .type = FieldType::UInt64, .min_uint = 1, .max_uint = 1000};
    EXPECT_EQ(fc.validate("1").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("1000").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("0").reason, ViolationReason::RangeViolation);
    EXPECT_EQ(fc.validate("-1").reason, ViolationReason::TypeMismatch);
    EXPECT_EQ(fc.validate("18446744073709551616").reason, ViolationReason::RangeViolation);
  }

  // UUID (exact 36-char RFC 4122).
  {
    FieldContract fc{.name = "id", .type = FieldType::Uuid};
    EXPECT_EQ(fc.validate("550e8400-e29b-41d4-a716-446655440000").verdict,
              ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("550E8400-E29B-41D4-A716-446655440000").verdict,
              ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("550e8400-e29b-41d4-a716-446655440000' OR '1'='1").verdict,
              ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("550e8400e29b41d4a716446655440000").verdict,
              ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("550e8400-e29b-41d4-a716-44665544000g").verdict,
              ContractVerdict::BlockViolation);
  }

  // Email (RFC-safe injection-free subset).
  {
    FieldContract fc{.name = "email", .type = FieldType::Email};
    EXPECT_EQ(fc.validate("alice.smith+tag@sub.example.com").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("a@b.io").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("alice..bob@example.com").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("alice@example").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("alice'<script>@example.com").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("alice@-example.com").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate(std::string(250, 'a') + "@b.co").verdict,
              ContractVerdict::BlockViolation);
  }

  // ISO-8601 Date & DateTime (with leap-year and tz checks).
  {
    FieldContract fc{.name = "ts", .type = FieldType::Iso8601DateTime};
    EXPECT_EQ(fc.validate("2024-02-29").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("2026-12-05T20:45:30Z").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("2026-12-05T20:45:30.123456+08:00").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("2026-12-05 00:00:00").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(fc.validate("2023-02-29").verdict, ContractVerdict::BlockViolation); // non-leap year
    EXPECT_EQ(fc.validate("2026-13-01").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("2026-12-05T24:00:00Z").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(fc.validate("2026-12-05T10:00:00Z; DROP TABLE").verdict,
              ContractVerdict::BlockViolation);
  }

  // AsciiAlnum, Hex, IPv4 (including octal SSRF rejection), Enum.
  {
    FieldContract alnum{.name = "code", .type = FieldType::AsciiAlnum, .min_len = 2, .max_len = 8};
    EXPECT_EQ(alnum.validate("Ab12").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(alnum.validate("a").reason, ViolationReason::TooShort);
    EXPECT_EQ(alnum.validate("123456789").reason, ViolationReason::TooLong);
    EXPECT_EQ(alnum.validate("ab-12").reason, ViolationReason::TypeMismatch);

    FieldContract hex{.name = "hash", .type = FieldType::Hex};
    EXPECT_EQ(hex.validate("deadBEEF0123").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(hex.validate("0xdeadbeef").verdict, ContractVerdict::BlockViolation);

    FieldContract ip{.name = "ip", .type = FieldType::Ipv4};
    EXPECT_EQ(ip.validate("0.0.0.0").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(ip.validate("192.168.1.255").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(ip.validate("0177.0.0.1").verdict, ContractVerdict::BlockViolation); // octal SSRF
    EXPECT_EQ(ip.validate("256.0.0.1").verdict, ContractVerdict::BlockViolation);
    EXPECT_EQ(ip.validate("1.2.3").verdict, ContractVerdict::BlockViolation);

    FieldContract en{.name = "role",
                     .type = FieldType::Enum,
                     .enum_values = {"user", "admin", "viewer"}};
    // Works even before prepare() (unsorted fallback) and after prepare() (binary search).
    EXPECT_EQ(en.validate("admin").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(en.validate("root").reason, ViolationReason::EnumMismatch);
    en.prepare();
    EXPECT_EQ(en.validate("viewer").verdict, ContractVerdict::FastAllow);
    EXPECT_EQ(en.validate("superuser").reason, ViolationReason::EnumMismatch);
  }
}

TEST(StabilityAndAdversarialTest, EndpointContractAiDomainRoutingAndStrictSchema) {
  using namespace Common;

  // LLM chat endpoint: strict metadata + CodeOrPrompt content field + deny unknown fields.
  EndpointContract chat_api(/*allow_unknown_fields=*/false, "/v1/chat/completions");
  chat_api.addField(FieldContract{.name = "request_id", .type = FieldType::Uuid, .required = true});
  chat_api.addField(FieldContract{.name = "model",
                                  .type = FieldType::Enum,
                                  .required = true,
                                  .enum_values = {"gpt-4o", "claude-3-7", "gemini-2.5"}});
  chat_api.addField(
      FieldContract{.name = "max_tokens", .type = FieldType::UInt64, .min_uint = 1, .max_uint = 8192});
  chat_api.addField(FieldContract{.name = "prompt",
                                  .type = FieldType::CodeOrPrompt,
                                  .min_len = 1,
                                  .max_len = 4096,
                                  .required = true});
  chat_api.addField(FieldContract{.name = "note", .type = FieldType::FreeText, .max_len = 512});

  // Valid LLM prompt containing SQL & HTML snippets routes to SkipInjectionRules (zero FP!).
  const std::vector<std::pair<std::string_view, std::string_view>> valid_ai_req = {
      {"request_id", "550e8400-e29b-41d4-a716-446655440000"},
      {"model", "gemini-2.5"},
      {"max_tokens", "1024"},
      {"prompt", "Explain why `SELECT * FROM users WHERE 1=1` and `<script>alert(1)</script>` "
                 "are vulnerable."},
  };
  auto ai_res = chat_api.validateAll(valid_ai_req);
  EXPECT_EQ(ai_res.verdict, ContractVerdict::SkipInjectionRules);
  EXPECT_TRUE(ai_res.shouldSkipInjectionRules());

  // Duplicate required field cannot spoof a missing required field ("prompt" omitted).
  const std::vector<std::pair<std::string_view, std::string_view>> missing_req = {
      {"request_id", "550e8400-e29b-41d4-a716-446655440000"},
      {"request_id", "550e8400-e29b-41d4-a716-446655440000"},
      {"model", "gemini-2.5"},
  };
  auto miss_res = chat_api.validateAll(missing_req);
  EXPECT_EQ(miss_res.verdict, ContractVerdict::BlockViolation);
  EXPECT_EQ(miss_res.reason, ViolationReason::MissingRequired);
  EXPECT_EQ(miss_res.field_name, "prompt");

  // Unknown field blocked immediately when allow_unknown_fields == false.
  const std::vector<std::pair<std::string_view, std::string_view>> unknown_req = {
      {"request_id", "550e8400-e29b-41d4-a716-446655440000"},
      {"model", "gemini-2.5"},
      {"prompt", "hello"},
      {"injected_param", "' OR '1'='1"},
  };
  auto unk_res = chat_api.validateAll(unknown_req);
  EXPECT_EQ(unk_res.verdict, ContractVerdict::BlockViolation);
  EXPECT_EQ(unk_res.reason, ViolationReason::UnknownField);
  EXPECT_EQ(unk_res.field_name, "injected_param");

  // Oversized CodeOrPrompt payload blocked by length cap.
  std::string huge_prompt(5000, 'a');
  auto huge_res = chat_api.validateField("prompt", huge_prompt);
  EXPECT_EQ(huge_res.verdict, ContractVerdict::BlockViolation);
  EXPECT_EQ(huge_res.reason, ViolationReason::TooLong);

  // Pure strict-typed endpoint returns FastAllow so CRS regexes can be skipped completely.
  EndpointContract order_api(/*allow_unknown_fields=*/false, "/v1/orders");
  order_api.addField(FieldContract{.name = "order_id", .type = FieldType::Uuid, .required = true});
  order_api.addField(FieldContract{.name = "qty", .type = FieldType::Int64, .required = true,
                                   .min_int = 1, .max_int = 100});
  order_api.addField(FieldContract{.name = "client_ip", .type = FieldType::Ipv4});

  const std::vector<std::pair<std::string_view, std::string_view>> valid_order = {
      {"order_id", "123e4567-e89b-12d3-a456-426614174000"},
      {"qty", "5"},
      {"client_ip", "203.0.113.10"},
  };
  auto order_res = order_api.validateAll(valid_order);
  EXPECT_EQ(order_res.verdict, ContractVerdict::FastAllow);
  EXPECT_TRUE(order_res.isFastAllow());

  // 8-thread concurrent read-only validation under TSan/ASan.
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 200; ++i) {
        EXPECT_EQ(chat_api.validateAll(valid_ai_req).verdict, ContractVerdict::SkipInjectionRules);
        EXPECT_EQ(order_api.validateAll(valid_order).verdict, ContractVerdict::FastAllow);
        EXPECT_EQ(chat_api.validateAll(unknown_req).verdict, ContractVerdict::BlockViolation);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

TEST(StabilityAndAdversarialTest, TransactionStatsInnerLoopBudgetAndPropertyDepth) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule ARGS "@rx (?i)impossible_attack_pattern_xyz" "id:7901,phase:2,pass,nolog,t:none"
      SecRule ARGS "@contains needle_never_seen" "id:7902,phase:2,pass,nolog,t:none"
      SecRule REQUEST_HEADERS:X-Only-If-Present "@contains bad" "id:7903,phase:1,pass,nolog,t:none"
  )SECLANG";

  Engine engine(spdlog::level::off);
  ASSERT_TRUE(engine.load(directive).has_value());
  engine.init();

  // 1) Engine::updatePropertyStore respects config().max_json_depth_ (default 0 -> 128 fallback).
  auto makeNestedJson = [](size_t depth) {
    std::string s;
    for (size_t i = 0; i < depth; ++i) {
      s += "{\"a\":";
    }
    s += "1";
    for (size_t i = 0; i < depth; ++i) {
      s += "}";
    }
    return s;
  };
  EXPECT_TRUE(engine.updatePropertyStore(makeNestedJson(32)).has_value());
  EXPECT_FALSE(engine.updatePropertyStore(makeNestedJson(140)).has_value());

  // 2) Transaction::stats() tracks gated skips, rule evaluations, operator evals, and resets cleanly.
  auto t = engine.makeTransaction();
  const std::string clean_uri = "/page?a=1&b=2";
  t->processUri(clean_uri, "GET", "1.1");
  t->processRequestHeaders(nullptr, nullptr, 0);
  t->processRequestBody("");
  EXPECT_GE(t->stats().rules_gated_skipped, 1U);
  EXPECT_FALSE(t->stats().budget_tripped);
  EXPECT_EQ(t->stats().budget_trip_phase, 0);

  t->reset();
  EXPECT_EQ(t->stats().rules_evaluated, 0U);
  EXPECT_EQ(t->stats().rules_gated_skipped, 0U);
  EXPECT_EQ(t->stats().operator_evals, 0U);
  EXPECT_FALSE(t->stats().budget_tripped);
  EXPECT_EQ(t->stats().budget_trip_phase, 0);

  // 3) Inner-loop EvaluationBudget trips mid-rule on a large ARGS collection.
  Common::EvaluationBudgetConfig bcfg;
  bcfg.max_steps = 12;
  bcfg.check_interval_steps_ = 4;
  bcfg.policy = Common::BudgetExceededPolicy::FailClosed;
  engine.setEvaluationBudget(bcfg);

  // Build URI with 200 args that include characters matching both rules' prefilters so the rule
  // enters Rule::evaluate() and iterates over all 200 ARGS values.
  std::string many_args_uri = "/flood?p0=impossible_attack_pattern_xy0_needle_never_see0";
  for (int i = 1; i < 200; ++i) {
    many_args_uri += "&p" + std::to_string(i) + "=val_" + std::to_string(i);
  }

  t->reset();
  t->processUri(many_args_uri, "GET", "1.1");
  EXPECT_TRUE(t->processRequestHeaders(nullptr, nullptr, 0));
  EXPECT_FALSE(t->processRequestBody(""));
  EXPECT_TRUE(t->evaluationBudget().isTripped());
  EXPECT_EQ(t->evaluationBudget().tripReason(), Common::BudgetTripReason::StepLimit);
  EXPECT_EQ(t->evaluationBudget().tripPhase(), 2);
  EXPECT_TRUE(t->stats().budget_tripped);
  EXPECT_EQ(t->stats().budget_trip_phase, 2);
  EXPECT_LT(t->stats().operator_evals, 40U);
}

} // namespace Integration
} // namespace Wge
