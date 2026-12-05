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
#include <thread>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#include "engine.h"
#include "transformation/lowercase.h"
#include "variable/tx.h"

namespace Wge {
namespace Integration {

TEST(SafetyAndRegressionTest, CtlRuleRemoveTargetExactMatching) {
  const std::string directive = R"(
      SecRuleEngine On
      SecRule ARGS:bypass "@streq 1" \
        "id:100,phase:1,ctl:ruleRemoveTargetById=200;ARGS:ignored,ctl:ruleRemoveTargetByTag=sqli;ARGS:safe_param,pass,t:none"
      SecRule ARGS "@rx (?i)union\s+select" \
        "id:200,phase:2,pass,t:none,tag:'sqli',setvar:tx.hit_200=1"
      SecRule ARGS "@rx (?i)union\s+select" \
        "id:201,phase:2,pass,t:none,tag:'other',setvar:tx.hit_201=1")";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  // ARGS:ignored is removed only from rule 200, NOT from rule 201.
  {
    auto t = engine.makeTransaction();
    t->processUri("/search?bypass=1&ignored=UNION+SELECT", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "hit_200"));
    EXPECT_TRUE(t->hasVariable("", "hit_201"));
  }

  // ARGS:safe_param is removed by tag:'sqli' (rule 200), still hits rule 201.
  {
    auto t = engine.makeTransaction();
    t->processUri("/search?bypass=1&safe_param=UNION+SELECT", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "hit_200"));
    EXPECT_TRUE(t->hasVariable("", "hit_201"));
  }

  // Without bypass=1, rule 200 fires normally.
  {
    auto t = engine.makeTransaction();
    t->processUri("/search?ignored=UNION+SELECT", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "hit_200"));
    EXPECT_TRUE(t->hasVariable("", "hit_201"));
  }
}

TEST(SafetyAndRegressionTest, WithinSmallAndLargeTokenLists) {
  const std::string directive = R"(
      SecRuleEngine On
      SecAction "id:1,phase:1,pass,t:none,setvar:'tx.small_methods=GET HEAD POST OPTIONS'"
      SecAction "id:2,phase:1,pass,t:none,setvar:'tx.large_list=t1 t2 t3 t4 t5 t6 t7 t8 t9 t10 t11 t12 t13 t14 t15 t16 t17 t18'"
      SecRule REQUEST_METHOD "@within %{tx.small_methods}" "id:10,phase:1,pass,t:none,setvar:tx.small_hit=1"
      SecRule REQUEST_METHOD "!@within %{tx.small_methods}" "id:11,phase:1,pass,t:none,setvar:tx.small_miss=1"
      SecRule ARGS:k "@within %{tx.large_list}" "id:12,phase:1,pass,t:none,setvar:tx.large_hit=1"
      SecRule ARGS:k "@within a1 a2 a3 a4 a5 a6 a7 a8 a9 a10 a11 a12 a13 a14 a15 a16 a17 a18" \
        "id:13,phase:1,pass,t:none,setvar:tx.lit_large_hit=1")";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  {
    auto t = engine.makeTransaction();
    t->processUri("/test?k=xxT18yy", "post", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    EXPECT_TRUE(t->hasVariable("", "small_hit"));
    EXPECT_FALSE(t->hasVariable("", "small_miss"));
    EXPECT_TRUE(t->hasVariable("", "large_hit"));
    EXPECT_FALSE(t->hasVariable("", "lit_large_hit"));
  }

  {
    auto t = engine.makeTransaction();
    t->processUri("/test?k=xxA17yy", "TRACE", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    EXPECT_FALSE(t->hasVariable("", "small_hit"));
    EXPECT_TRUE(t->hasVariable("", "small_miss"));
    EXPECT_FALSE(t->hasVariable("", "large_hit"));
    EXPECT_TRUE(t->hasVariable("", "lit_large_hit"));
  }
}

TEST(SafetyAndRegressionTest, ArgsGetRegexCounterRegression) {
  const std::string directive = R"(
      SecRuleEngine On
      SecRule &ARGS_GET:/^foo/ "@eq 2" "id:1,phase:1,pass,t:none,setvar:tx.regex_cnt_ok=1")";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  auto t = engine.makeTransaction();
  t->processUri("/test?foo1=a&foo2=b&bar=c", "GET", "1.1");
  t->processRequestHeaders(nullptr, nullptr, 0);
  EXPECT_TRUE(t->hasVariable("", "regex_cnt_ok"));
}

TEST(SafetyAndRegressionTest, AllowPhaseAndInlineTransformCacheSpill) {
  const std::string directive = R"(
      SecRuleEngine On
      SecRule ARGS:allow_p1 "@streq 1" "id:1,phase:1,allow:phase,t:none"
      SecRule ARGS:allow_p1 "@streq 1" "id:2,phase:1,pass,t:none,setvar:tx.should_not_run_p1=1"
      SecAction "id:3,phase:2,pass,t:none,setvar:tx.ran_p2=1")";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  auto t = engine.makeTransaction();
  t->processUri("/?allow_p1=1", "GET", "1.1");
  EXPECT_TRUE(t->processRequestHeaders(nullptr, nullptr, 0));
  EXPECT_FALSE(t->hasVariable("", "should_not_run_p1"));
  EXPECT_TRUE(t->processRequestBody(""));
  EXPECT_TRUE(t->hasVariable("", "ran_p2"));

  // Stress InlineTransformCache (128 slots) AND 2KB bump string_arena_ spill to string_pool_.
  std::unique_ptr<Transformation::TransformBase> lower =
      std::make_unique<Transformation::LowerCase>();
  Variable::Tx var("", std::string("k"), std::nullopt, false, false, "");
  std::vector<std::string> inputs;
  std::vector<std::string_view> outputs;
  inputs.reserve(200);
  outputs.reserve(200);
  for (int i = 0; i < 200; ++i) {
    inputs.emplace_back("UPPERCASE_PAYLOAD_NUMBER_" + std::to_string(i) + "_ABCDEFGH");
  }
  for (int i = 0; i < 200; ++i) {
    Common::EvaluateElement in(std::string_view(inputs[i]), "");
    Common::EvaluateElement out;
    ASSERT_TRUE(lower->evaluate(*t, &var, in, out));
    outputs.emplace_back(std::get<std::string_view>(out.variant_));
  }
  // All previously returned string_views must remain valid (arena + pool stability under ASan).
  for (int i = 0; i < 200; ++i) {
    std::string expected = "uppercase_payload_number_" + std::to_string(i) + "_abcdefgh";
    EXPECT_EQ(outputs[i], expected);
  }
}

TEST(SafetyAndRegressionTest, ConcurrentEngineEndToEndStress) {
  const std::string directive = R"(
      SecRuleEngine On
      SecAction "id:1,phase:1,pass,t:none,setvar:'tx.methods=GET POST',setvar:'tx.rx_pat=evil[0-9]+'"
      SecRule REQUEST_METHOD "!@within %{tx.methods}" "id:2,phase:1,pass,t:none,setvar:tx.bad_method=1"
      SecRule ARGS "@rx (?i)<script[^>]*>" "id:3,phase:2,pass,capture,t:none,t:urlDecodeUni,t:htmlEntityDecode,t:removeNulls,t:lowercase,setvar:tx.xss=1"
      SecRule ARGS "@rx %{tx.rx_pat}" "id:4,phase:2,pass,t:none,t:cmdLine,setvar:tx.macro_rx=1"
      SecRule ARGS "@detectSQLi" "id:5,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.sqli=1"
      SecRule ARGS:u "@rx ^.+$" "id:6,phase:2,pass,t:none,setvar:tx.uid=%{UNIQUE_ID}")";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  std::unordered_multimap<std::string, std::string> headers = {
      {"user-agent", "Mozilla/5.0 (X11; Linux x86_64)"},
      {"content-type", "application/x-www-form-urlencoded"},
      {"cookie", "sid=abc123; theme=dark"},
  };

  std::atomic<int> xss_hits{0};
  std::atomic<int> sqli_hits{0};
  std::vector<std::thread> threads;
  for (int t_idx = 0; t_idx < 8; ++t_idx) {
    threads.emplace_back([&, t_idx]() {
      HeaderFind find_fn = [&](const std::string& key) {
        std::vector<std::string_view> out;
        auto range = headers.equal_range(key);
        for (auto it = range.first; it != range.second; ++it) {
          out.emplace_back(it->second);
        }
        return out;
      };
      HeaderTraversal trav_fn = [&](HeaderTraversalCallback cb) {
        for (const auto& [k, v] : headers) {
          if (!cb(k, v)) {
            break;
          }
        }
      };

      for (int i = 0; i < 60; ++i) {
        auto tx = engine.makeTransaction();
        tx->processConnection("127.0.0.1", 12345, "127.0.0.1", 80);
        if ((i + t_idx) % 3 == 0) {
          tx->processUri("/search?q=%3CSCRIPT%3Ealert(1)&u=1", "GET", "1.1");
          tx->processRequestHeaders(find_fn, trav_fn, headers.size());
          tx->processRequestBody("a=1%27%20OR%20%271%27%3D%271&b=E\\V\"I'L99");
          if (tx->hasVariable("", "xss")) {
            xss_hits.fetch_add(1, std::memory_order_relaxed);
          }
          if (tx->hasVariable("", "sqli")) {
            sqli_hits.fetch_add(1, std::memory_order_relaxed);
          }
          EXPECT_TRUE(tx->hasVariable("", "macro_rx"));
        } else {
          tx->processUri("/index?page=1&u=ok", "GET", "1.1");
          tx->processRequestHeaders(find_fn, trav_fn, headers.size());
          tx->processRequestBody("normal=hello&num=42");
          EXPECT_FALSE(tx->hasVariable("", "xss"));
          EXPECT_FALSE(tx->hasVariable("", "sqli"));
        }
        EXPECT_TRUE(tx->hasVariable("", "uid"));
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_GT(xss_hits.load(), 0);
  EXPECT_GT(sqli_hits.load(), 0);
}

} // namespace Integration
} // namespace Wge
