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
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#include "engine.h"
#include "transaction_pool.h"

namespace Wge {
namespace Common {

namespace {
struct HeaderMap {
  std::unordered_multimap<std::string, std::string> headers;

  HeaderFind makeFind() const {
    return [this](const std::string& key) {
      std::vector<std::string_view> out;
      for (const auto& [k, v] : headers) {
        if (Engine::PhaseRuleGate::equalsHeaderNameLower(k, key)) {
          out.emplace_back(v);
        }
      }
      return out;
    };
  }

  HeaderTraversal makeTraversal() const {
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

TEST(PerfWave3Test, LocalTransactionPoolBoundedAndZeroBleed500) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:Content-Type "^application/json" "id:9100,phase:1,t:none,t:lowercase,pass,nolog,ctl:requestBodyProcessor=JSON"
      SecRule ARGS:deny "@streq 1" "id:9101,phase:1,t:none,deny,status:403,nolog"
      SecRule ARGS "@rx (?i)attack_[0-9]+" "id:9102,phase:2,pass,t:none,nolog,setvar:tx.hit=1,setvar:tx.score=+5"
      SecRule ARGS "@contains __proto__" "id:9103,phase:2,pass,t:none,nolog,setvar:tx.proto=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  LocalTransactionPool pool(engine, 2);
  EXPECT_EQ(pool.size(), 0U);
  EXPECT_EQ(pool.maxPooled(), 2U);

  // Acquire 3 simultaneously -> 3 misses; when all 3 return, pool caps at max_pooled = 2.
  {
    auto t1 = pool.acquire();
    auto t2 = pool.acquire();
    auto t3 = pool.acquire();
    ASSERT_TRUE(static_cast<bool>(t1));
    ASSERT_TRUE(static_cast<bool>(t2));
    ASSERT_TRUE(static_cast<bool>(t3));
    EXPECT_EQ(pool.misses(), 3U);
    EXPECT_EQ(pool.hits(), 0U);

    // Move semantics
    PooledTransaction moved = std::move(t3);
    EXPECT_FALSE(static_cast<bool>(t3));
    ASSERT_TRUE(static_cast<bool>(moved));
    moved.release();
    EXPECT_FALSE(static_cast<bool>(moved));
    EXPECT_EQ(pool.size(), 1U);
  }
  EXPECT_EQ(pool.size(), 2U);

  HeaderMap clean_hdrs;
  clean_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
  HeaderMap json_hdrs;
  json_hdrs.headers.emplace("Content-Type", "application/json");
  json_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");

  // 500 alternating requests reusing the same pooled transactions with zero state bleed.
  for (int i = 0; i < 500; ++i) {
    auto t = pool.acquire();
    const int kind = i % 4;
    if (kind == 0) {
      t->processUri("/ok?p=safe", "GET", "1.1");
      EXPECT_TRUE(t->processRequestHeaders(clean_hdrs.makeFind(), clean_hdrs.makeTraversal(), 1));
      EXPECT_TRUE(t->processRequestBody(""));
      EXPECT_FALSE(t->hasVariable("", "hit"));
      EXPECT_FALSE(t->hasVariable("", "score"));
      EXPECT_FALSE(t->hasVariable("", "proto"));
    } else if (kind == 1) {
      t->processUri("/q?a=ATTACK_42", "GET", "1.1");
      EXPECT_TRUE(t->processRequestHeaders(clean_hdrs.makeFind(), clean_hdrs.makeTraversal(), 1));
      EXPECT_TRUE(t->processRequestBody(""));
      EXPECT_TRUE(t->hasVariable("", "hit"));
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "score")), 5);
      EXPECT_FALSE(t->hasVariable("", "proto"));
    } else if (kind == 2) {
      t->processUri("/api", "POST", "1.1");
      EXPECT_TRUE(t->processRequestHeaders(json_hdrs.makeFind(), json_hdrs.makeTraversal(), 2));
      EXPECT_TRUE(t->processRequestBody(R"({"k":"__proto__"})"));
      EXPECT_FALSE(t->hasVariable("", "hit"));
      EXPECT_TRUE(t->hasVariable("", "proto"));
    } else {
      t->processUri("/block?deny=1&a=ATTACK_99", "GET", "1.1");
      EXPECT_FALSE(t->processRequestHeaders(clean_hdrs.makeFind(), clean_hdrs.makeTraversal(), 1));
    }
  }
  EXPECT_EQ(pool.hits(), 500U);
  EXPECT_EQ(pool.size(), 2U);
  pool.clear();
  EXPECT_EQ(pool.size(), 0U);
}

TEST(PerfWave3Test, SharedTransactionPoolConcurrent8ThreadsStress) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:Content-Type "^application/json" "id:9200,phase:1,t:none,t:lowercase,pass,nolog,ctl:requestBodyProcessor=JSON"
      SecRule ARGS "@rx (?i)union\s+select" "id:9201,phase:2,pass,t:none,t:urlDecodeUni,nolog,setvar:tx.sqli=1"
      SecRule ARGS "@contains __proto__" "id:9202,phase:2,pass,t:none,nolog,setvar:tx.proto=1"
      SecRule RESPONSE_BODY "@rx (?i)ORA-[0-9]{5}" "id:9203,phase:4,pass,t:none,nolog,setvar:tx.leak=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  // Bound max_pooled = 6 < 8 threads to stress both hits and overflow drops under contention.
  TransactionPool pool(engine, 6);
  constexpr int kThreads = 8;
  constexpr int kIters = 180; // divisible by 3
  std::atomic<int> sqli_hits{0};
  std::atomic<int> proto_hits{0};
  std::atomic<int> leak_hits{0};

  std::vector<std::thread> threads;
  for (int tid = 0; tid < kThreads; ++tid) {
    threads.emplace_back([&, tid]() {
      HeaderMap benign_hdrs;
      benign_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
      HeaderMap json_hdrs;
      json_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
      json_hdrs.headers.emplace("Content-Type", "application/json");

      for (int i = 0; i < kIters; ++i) {
        auto t = pool.acquire();
        const int kind = (tid + i) % 3;
        if (kind == 0) {
          t->processUri("/home?id=123", "GET", "1.1");
          t->processRequestHeaders(benign_hdrs.makeFind(), benign_hdrs.makeTraversal(), 1);
          t->processRequestBody("");
          t->processResponseBody("hello world");
          EXPECT_FALSE(t->hasVariable("", "sqli"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_FALSE(t->hasVariable("", "leak"));
        } else if (kind == 1) {
          t->processUri("/q?x=1%20UNION%20SELECT%201", "GET", "1.1");
          t->processRequestHeaders(benign_hdrs.makeFind(), benign_hdrs.makeTraversal(), 1);
          t->processRequestBody("");
          t->processResponseBody("ORA-00933: error");
          EXPECT_TRUE(t->hasVariable("", "sqli"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_TRUE(t->hasVariable("", "leak"));
          sqli_hits.fetch_add(1, std::memory_order_relaxed);
          leak_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
          t->processUri("/api/save", "POST", "1.1");
          t->processRequestHeaders(json_hdrs.makeFind(), json_hdrs.makeTraversal(), 2);
          t->processRequestBody(R"({"a":"__proto__"})");
          t->processResponseBody("ok");
          EXPECT_FALSE(t->hasVariable("", "sqli"));
          EXPECT_TRUE(t->hasVariable("", "proto"));
          EXPECT_FALSE(t->hasVariable("", "leak"));
          proto_hits.fetch_add(1, std::memory_order_relaxed);
        }
      }
    });
  }

  for (auto& th : threads) {
    th.join();
  }

  EXPECT_EQ(sqli_hits.load(), kThreads * (kIters / 3));
  EXPECT_EQ(proto_hits.load(), kThreads * (kIters / 3));
  EXPECT_EQ(leak_hits.load(), kThreads * (kIters / 3));
  EXPECT_LE(pool.size(), 6U);
  EXPECT_GT(pool.hits(), 0U);
}

TEST(PerfWave3Test, TxFastPathAndStatsBudgetParity) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecAction "id:9300,phase:1,pass,nolog,t:none,setvar:tx.pl=2,setvar:tx.mode=strict"
      SecRule TX:pl "@lt 1" "id:9301,phase:2,pass,nolog,t:none,skipAfter:END_PL1,setvar:tx.skip1=1"
      SecRule ARGS:a "@streq hit" "id:9302,phase:2,pass,nolog,t:none,setvar:tx.score=+5"
      SecMarker "END_PL1"
      SecRule TX:pl "@lt 3" "id:9303,phase:2,pass,nolog,t:none,skipAfter:END_PL3,setvar:tx.skip3=1"
      SecRule ARGS:b "@streq hit" "id:9304,phase:2,pass,nolog,t:none,setvar:tx.pl3_ran=1"
      SecMarker "END_PL3"
      SecRule TX:score "@ge 5" "id:9305,phase:2,pass,nolog,t:none,setvar:tx.blocked=1"
      SecRule TX:unset_num "@gt 0" "id:9306,phase:2,pass,nolog,t:none,setvar:tx.unset_gt=1"
      SecRule TX:unset_num "!@eq 0" "id:9307,phase:2,pass,nolog,t:none,setvar:tx.unset_neq=1"
      SecRule TX:mode "@streq strict" "id:9308,phase:2,pass,nolog,t:none,setvar:tx.mode_strict=1"
      SecRule TX:mode "@streq relaxed" "id:9309,phase:2,pass,nolog,t:none,setvar:tx.mode_relaxed=1"
      SecRule TX:mode "@eq 0" "id:9310,phase:2,pass,nolog,t:none,setvar:tx.str_as_int=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  const auto& p2_gate = engine.phaseGate(2);
  ASSERT_TRUE(p2_gate.enabled_);
  EXPECT_EQ(p2_gate.rule_infos_[0].mode_,
            static_cast<uint8_t>(Engine::PhaseRuleGate::RuleGateMode::TxIntFast));
  EXPECT_GT(p2_gate.tx_int_gates_.size(), 0U);
  EXPECT_GT(p2_gate.tx_str_gates_.size(), 0U);

  // 1) Normal evaluation: pl=2 does NOT skip PL1, DOES skip PL3, score=5 triggers blocked,
  // unset_num !@eq 0 triggers (performComparison<int64_t> returns false -> negated true),
  // mode @streq strict triggers, mode @streq relaxed skips via TxStrFast, mode @eq 0 does NOT
  // trigger because mode is a string_view not int64_t.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=hit&b=hit", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "skip1"));
    EXPECT_TRUE(t->hasVariable("", "skip3"));
    EXPECT_FALSE(t->hasVariable("", "pl3_ran"));
    EXPECT_TRUE(t->hasVariable("", "blocked"));
    EXPECT_FALSE(t->hasVariable("", "unset_gt"));
    EXPECT_TRUE(t->hasVariable("", "unset_neq"));
    EXPECT_TRUE(t->hasVariable("", "mode_strict"));
    EXPECT_FALSE(t->hasVariable("", "mode_relaxed"));
    EXPECT_FALSE(t->hasVariable("", "str_as_int"));
    EXPECT_GT(t->stats().rules_evaluated, 0U);
    EXPECT_GT(t->stats().operator_evals, 0U);
  }

  // 2) Benign request: score is unset so TX:score @ge 5 skips via TxIntFast.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=safe&b=hit", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "blocked"));
    EXPECT_TRUE(t->hasVariable("", "skip3"));
    EXPECT_FALSE(t->hasVariable("", "pl3_ran"));
  }

  // 3) Budget enforcement still trips cleanly on TxIntFast rules!
  EvaluationBudgetConfig bcfg;
  bcfg.max_steps = 2;
  bcfg.policy = BudgetExceededPolicy::FailClosed;
  engine.setEvaluationBudget(bcfg);
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=safe", "GET", "1.1");
    EXPECT_TRUE(t->processRequestHeaders(nullptr, nullptr, 0));
    EXPECT_FALSE(t->processRequestBody(""));
    EXPECT_TRUE(t->evaluationBudget().isTripped());
    EXPECT_TRUE(t->stats().budget_tripped);
  }
}

TEST(PerfWave3Test, NonVirtualRxAndPrecomputedTriggerMaskSoundness) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecPcreMatchLimit 3000
      SecRule REQUEST_HEADERS:Content-Type "@rx ^application/x-www-form-urlencoded" "id:9400,phase:1,pass,t:none,t:lowercase,setvar:tx.ct_form=1"
      SecRule ARGS "@rx (?i)(?:eval|exec)(?=\s*\()" "id:9401,phase:2,pass,t:none,setvar:tx.pcre_nocap=1"
      SecRule ARGS "!@rx ^[a-z0-9]+$" "id:9402,phase:2,pass,t:none,setvar:tx.rx_neg=1"
      SecRule ARGS "@rx ^a b$" "id:9403,phase:2,pass,t:none,t:normalizePathWin,t:replaceComments,setvar:tx.win_comm=1"
      SecRule ARGS "@rx ^cat dog$" "id:9404,phase:2,pass,t:none,t:cmdLine,setvar:tx.cmdline_hit=1"
      SecRule ARGS "@rx ^x y$" "id:9405,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.plus_hit=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  HeaderMap hdrs;
  hdrs.headers.emplace("Content-Type", "Application/X-WWW-Form-Urlencoded; charset=utf-8");

  auto t = engine.makeTransaction();
  const std::string uri = "/q?p=EVAL(1)&w=a%5C*comment*%5Cb&c=C'A'T,DOG&u=x%2By";
  t->processUri(uri, "POST", "1.1");
  t->processRequestHeaders(hdrs.makeFind(), hdrs.makeTraversal(), 1);
  t->processRequestBody("body_k=body_v");

  EXPECT_TRUE(t->hasVariable("", "ct_form"));
  EXPECT_TRUE(t->hasVariable("", "pcre_nocap"));
  EXPECT_TRUE(t->hasVariable("", "rx_neg"));
  EXPECT_TRUE(t->hasVariable("", "win_comm"));
  EXPECT_TRUE(t->hasVariable("", "cmdline_hit"));
  EXPECT_TRUE(t->hasVariable("", "plus_hit"));
}

} // namespace Common
} // namespace Wge
