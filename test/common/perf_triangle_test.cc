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
#include <filesystem>
#include <fstream>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <gtest/gtest.h>

#include "engine.h"

namespace Wge {
namespace Common {

namespace {
struct HeaderMap {
  std::unordered_multimap<std::string, std::string> headers;

  HeaderFind makeFind() const {
    return [this](const std::string& key) {
      std::vector<std::string_view> out;
      for (const auto& [k, v] : headers) {
        if (k.size() == key.size()) {
          bool eq = true;
          for (size_t i = 0; i < k.size(); ++i) {
            unsigned char a = static_cast<unsigned char>(k[i]);
            unsigned char b = static_cast<unsigned char>(key[i]);
            if (a >= 'A' && a <= 'Z') {
              a = static_cast<unsigned char>(a + ('a' - 'A'));
            }
            if (b >= 'A' && b <= 'Z') {
              b = static_cast<unsigned char>(b + ('a' - 'A'));
            }
            if (a != b) {
              eq = false;
              break;
            }
          }
          if (eq) {
            out.emplace_back(v);
          }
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

struct RequestOutcome {
  bool phase1_ok{true};
  bool phase2_ok{true};
  bool phase3_ok{true};
  bool phase4_ok{true};
  std::vector<uint64_t> matched_ids;
  int64_t score{0};
  int64_t tx_count{0};
  std::string cap;
  bool has_dyn{false};
  bool has_proto{false};
  bool has_leak{false};

  bool operator==(const RequestOutcome& o) const = default;
};

struct SampleReq {
  std::string method;
  std::string uri;
  HeaderMap req_hdrs;
  std::string req_body;
  HeaderMap resp_hdrs;
  std::string resp_body;
};

RequestOutcome runRequest(Transaction& t, const SampleReq& req) {
  RequestOutcome out;
  auto log_cb = [](const Rule& rule, void* ud) {
    static_cast<std::vector<uint64_t>*>(ud)->push_back(rule.id());
  };
  t.processConnection("10.0.0.1", 12345, "10.0.0.2", 80);
  t.processUri(req.uri, req.method, "1.1");
  out.phase1_ok = t.processRequestHeaders(req.req_hdrs.makeFind(), req.req_hdrs.makeTraversal(),
                                          req.req_hdrs.headers.size(), log_cb, &out.matched_ids);
  if (out.phase1_ok) {
    out.phase2_ok = t.processRequestBody(req.req_body, log_cb, &out.matched_ids);
  }
  if (out.phase1_ok && out.phase2_ok) {
    out.phase3_ok =
        t.processResponseHeaders("200", "HTTP/1.1", req.resp_hdrs.makeFind(),
                                 req.resp_hdrs.makeTraversal(), req.resp_hdrs.headers.size(),
                                 log_cb, &out.matched_ids);
  }
  if (out.phase1_ok && out.phase2_ok && out.phase3_ok) {
    out.phase4_ok = t.processResponseBody(req.resp_body, log_cb, &out.matched_ids);
  }
  if (t.hasVariable("", "score")) {
    const auto& v = t.getVariable("", "score");
    if (IS_INT_VARIANT(v)) {
      out.score = std::get<int64_t>(v);
    }
  }
  out.tx_count = t.getVariablesCount("");
  if (t.hasVariable("", "cap")) {
    const auto& v = t.getVariable("", "cap");
    if (IS_STRING_VIEW_VARIANT(v)) {
      out.cap = std::string(std::get<std::string_view>(v));
    }
  }
  out.has_dyn = t.hasVariable("", "dyn_flag");
  out.has_proto = t.hasVariable("", "proto_hit");
  out.has_leak = t.hasVariable("", "leak_hit");
  return out;
}
} // namespace

TEST(PerfTriangleTest, TransactionResetBitIdenticalAcrossMixedSequences) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:Content-Type "^application/json" "id:6001,phase:1,t:none,t:lowercase,pass,nolog,ctl:requestBodyProcessor=JSON"
      SecRule ARGS:allow_all "@streq 1" "id:6002,phase:1,t:none,allow,log"
      SecRule ARGS:disable_r3 "@streq 1" "id:6003,phase:1,t:none,pass,nolog,ctl:ruleRemoveById=6010"
      SecRule ARGS:deny_now "@streq 1" "id:6004,phase:1,t:none,deny,status:403,log"
      SecRule ARGS "@rx (?i)(attack_[0-9]+)" "id:6010,phase:2,pass,t:none,capture,log,setvar:tx.score=+5,setvar:tx.cap=%{TX.1},setvar:tx.dyn_flag=1"
      SecRule ARGS "@contains __proto__" "id:6011,phase:2,pass,t:none,log,setvar:tx.score=+3,setvar:tx.proto_hit=1"
      SecRule ARGS:clear_dyn "@streq 1" "id:6012,phase:2,pass,t:none,nolog,setvar:!tx.dyn_flag"
      SecRule RESPONSE_CONTENT_TYPE "@contains text/html" "id:6020,phase:3,pass,t:none,log,setvar:tx.score=+1"
      SecRule RESPONSE_BODY "@rx (?i)SQLSTATE\[[0-9]+\]" "id:6030,phase:4,pass,t:none,log,setvar:tx.score=+7,setvar:tx.leak_hit=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  SampleReq attack_req;
  attack_req.method = "GET";
  attack_req.uri = "/search?q=ATTACK_99&x=safe";
  attack_req.req_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
  attack_req.resp_hdrs.headers.emplace("Content-Type", "text/html; charset=utf-8");
  attack_req.resp_body = "Error SQLSTATE[42000]";

  SampleReq clean_req;
  clean_req.method = "GET";
  clean_req.uri = "/index.html";
  clean_req.req_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
  clean_req.resp_hdrs.headers.emplace("Content-Type", "application/octet-stream");
  clean_req.resp_body = "hello world";

  SampleReq json_req;
  json_req.method = "POST";
  json_req.uri = "/api/v1";
  json_req.req_hdrs.headers.emplace("Content-Type", "application/json");
  json_req.req_body = R"({"key":"__proto__","val":"ok"})";
  json_req.resp_hdrs.headers.emplace("Content-Type", "application/json");
  json_req.resp_body = R"({"status":"ok"})";

  SampleReq ctl_req = attack_req;
  ctl_req.uri = "/search?disable_r3=1&q=ATTACK_99";

  SampleReq allow_req = attack_req;
  allow_req.uri = "/search?allow_all=1&q=ATTACK_99";

  SampleReq deny_req = attack_req;
  deny_req.uri = "/search?deny_now=1&q=ATTACK_99";

  SampleReq clear_dyn_req = attack_req;
  clear_dyn_req.uri = "/search?q=ATTACK_77&clear_dyn=1";

  const std::vector<SampleReq> sequence = {
      attack_req, clean_req, json_req,      clean_req, ctl_req,
      clean_req,  allow_req, clean_req,     deny_req,  clean_req,
      clear_dyn_req, attack_req, clean_req,
  };

  auto pooled = engine.makeTransaction();
  std::unordered_set<std::string> seen_uids;
  for (size_t i = 0; i < sequence.size(); ++i) {
    if (i > 0) {
      pooled->reset();
    }
    const std::string cur_uid(pooled->getUniqueId());
    EXPECT_FALSE(cur_uid.empty());
    seen_uids.insert(cur_uid);

    auto fresh = engine.makeTransaction();
    const RequestOutcome got = runRequest(*pooled, sequence[i]);
    const RequestOutcome expected = runRequest(*fresh, sequence[i]);
    EXPECT_EQ(got, expected) << "Mismatch between reset() and fresh Transaction at step " << i;
  }
  EXPECT_GT(seen_uids.size(), 1U);
}

TEST(PerfTriangleTest, TxVariablesBitsetAndOverflowSoundness) {
  // Create > 200 distinct literal TX variables to exercise both inline bitset (< 192) and overflow
  // storage (>= 192), plus reset().
  std::string directive = "SecRuleEngine On\n";
  for (int i = 0; i < 210; ++i) {
    directive += "SecAction \"id:" + std::to_string(7000 + i) +
                 ",phase:1,pass,nolog,t:none,setvar:tx.v_" + std::to_string(i) + "=" +
                 std::to_string(i + 1) + "\"\n";
  }
  directive +=
      R"SECLANG(SecRule ARGS:inc "@streq 1" "id:7500,phase:2,pass,nolog,t:none,setvar:tx.v_5=+10,setvar:tx.v_205=+20,setvar:!tx.v_10,setvar:!tx.v_200")SECLANG";
  directive += "\n";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  auto t = engine.makeTransaction();
  for (int round = 0; round < 3; ++round) {
    if (round > 0) {
      t->reset();
      EXPECT_EQ(t->getVariablesCount(""), 0);
      EXPECT_FALSE(t->hasVariable("", "v_0"));
      EXPECT_FALSE(t->hasVariable("", "v_205"));
    }
    t->processUri(round == 1 ? "/q?inc=1" : "/clean", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");

    if (round == 1) {
      EXPECT_EQ(t->getVariablesCount(""), 208);
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "v_5")), 16);
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "v_205")), 226);
      EXPECT_FALSE(t->hasVariable("", "v_10"));
      EXPECT_FALSE(t->hasVariable("", "v_200"));
    } else {
      EXPECT_EQ(t->getVariablesCount(""), 210);
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "v_0")), 1);
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "v_191")), 192);
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "v_192")), 193);
      EXPECT_EQ(std::get<int64_t>(t->getVariable("", "v_209")), 210);
    }
    EXPECT_EQ(static_cast<int64_t>(t->getVariables("").size()), t->getVariablesCount(""));
  }
}

TEST(PerfTriangleTest, SingleHeaderExactGatingSoundness) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:User-Agent "@rx (?i)sqlmap" "id:8001,phase:1,pass,t:none,setvar:tx.ua_hit=1"
      SecRule REQUEST_HEADERS:X-Absent-Header "!@rx ^safe$" "id:8002,phase:1,pass,t:none,setvar:tx.absent_neg=1"
      SecRule REQUEST_HEADERS:Referer "!@rx ^https://" "id:8003,phase:1,pass,t:none,setvar:tx.ref_neg=1"
      SecRule REQUEST_HEADERS:Accept "@contains evil/mime" "id:8004,phase:1,pass,t:none,setvar:tx.accept_hit=1"
      SecRule RESPONSE_CONTENT_TYPE "@rx (?i)text/html" "id:8005,phase:3,pass,t:none,setvar:tx.resp_ct_hit=1"
      SecRule RESPONSE_HEADERS:X-Powered-By "@contains PHP" "id:8006,phase:3,pass,t:none,setvar:tx.resp_php=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  const auto& p1_gate = engine.phaseGate(1);
  ASSERT_TRUE(p1_gate.enabled_);
  EXPECT_GE(p1_gate.single_req_headers_.size(), 4U);
  EXPECT_GE(p1_gate.rule_infos_[0].single_header_idx_, 0);

  const auto& p3_gate = engine.phaseGate(3);
  ASSERT_TRUE(p3_gate.enabled_);
  EXPECT_GE(p3_gate.single_resp_headers_.size(), 2U);

  // 1) Mixed-case headers, duplicate Accept, empty Referer, absent X-Absent-Header & X-Powered-By.
  {
    HeaderMap req_h;
    req_h.headers.emplace("User-Agent", "Mozilla/5.0");
    req_h.headers.emplace("Referer", ""); // Present with empty value -> !@rx ^https:// MUST fire!
    req_h.headers.emplace("Accept", "text/html");
    req_h.headers.emplace("accept", "evil/mime");

    HeaderMap resp_h;
    resp_h.headers.emplace("Content-Type", "Text/HTML; charset=utf-8");

    auto t = engine.makeTransaction();
    t->processUri("/test", "GET", "1.1");
    t->processRequestHeaders(req_h.makeFind(), req_h.makeTraversal(), req_h.headers.size());
    t->processResponseHeaders("200", "HTTP/1.1", resp_h.makeFind(), resp_h.makeTraversal(),
                              resp_h.headers.size());

    EXPECT_FALSE(t->hasVariable("", "ua_hit"));
    EXPECT_FALSE(t->hasVariable("", "absent_neg"));
    EXPECT_TRUE(t->hasVariable("", "ref_neg"));
    EXPECT_TRUE(t->hasVariable("", "accept_hit"));
    EXPECT_TRUE(t->hasVariable("", "resp_ct_hit"));
    EXPECT_FALSE(t->hasVariable("", "resp_php"));
  }

  // 2) HeaderFind supplied WITHOUT HeaderTraversal: single-header gating must fail-open.
  {
    HeaderMap req_h;
    req_h.headers.emplace("user-agent", "sqlmap/1.8");
    HeaderMap resp_h;
    resp_h.headers.emplace("x-powered-by", "PHP/8.3");

    auto t = engine.makeTransaction();
    t->processUri("/test", "GET", "1.1");
    t->processRequestHeaders(req_h.makeFind(), nullptr, 1);
    t->processResponseHeaders("200", "HTTP/1.1", resp_h.makeFind(), nullptr, 1);

    EXPECT_TRUE(t->hasVariable("", "ua_hit"));
    EXPECT_TRUE(t->hasVariable("", "resp_php"));
  }
}

TEST(PerfTriangleTest, DetectXssAndDetectSqliPreGateSoundness) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule ARGS|ARGS_NAMES "@detectXSS" "id:8101,phase:2,pass,t:none,setvar:tx.xss_raw=1"
      SecRule ARGS|ARGS_NAMES "@detectXSS" "id:8102,phase:2,pass,t:none,t:utf8toUnicode,t:urlDecodeUni,t:htmlEntityDecode,t:jsDecode,t:cssDecode,t:removeNulls,setvar:tx.xss_crs=1"
      SecRule ARGS|ARGS_NAMES "@detectSQLi" "id:8103,phase:2,pass,t:none,setvar:tx.sqli_raw=1"
      SecRule ARGS|ARGS_NAMES "@detectSQLi" "id:8104,phase:2,pass,t:none,t:utf8toUnicode,t:urlDecodeUni,setvar:tx.sqli_crs=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  const auto& gate = engine.phaseGate(2);
  ASSERT_TRUE(gate.enabled_);
  for (size_t i = 0; i < 4; ++i) {
    EXPECT_EQ(gate.rule_infos_[i].mode_,
              static_cast<uint8_t>(Engine::PhaseRuleGate::RuleGateMode::ByteMask))
        << "Rule index " << i << " should use ByteMask gating";
  }

  auto evalUri = [&](const std::string& uri) {
    auto t = engine.makeTransaction();
    t->processUri(uri, "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    return t;
  };

  // Benign pure words/identifiers/digits must NOT trigger either operator.
  {
    auto t = evalUri("/p?id=1732783700&mode=inline&user_id=alice_42");
    EXPECT_FALSE(t->hasVariable("", "xss_raw"));
    EXPECT_FALSE(t->hasVariable("", "xss_crs"));
    EXPECT_FALSE(t->hasVariable("", "sqli_raw"));
    EXPECT_FALSE(t->hasVariable("", "sqli_crs"));
  }

  // XSS with '<'
  {
    auto t = evalUri("/p?q=%3Cscript%3Ealert(1)%3C/script%3E");
    EXPECT_TRUE(t->hasVariable("", "xss_raw"));
    EXPECT_TRUE(t->hasVariable("", "xss_crs"));
  }

  // XSS WITHOUT '<' — attribute injection using '=' only (VALUE_NO_QUOTE / VALUE_DOUBLE_QUOTE)
  {
    auto t = evalUri("/p?q=x%22%20onerror%3Dalert(1)");
    EXPECT_TRUE(t->hasVariable("", "xss_raw"));
    EXPECT_TRUE(t->hasVariable("", "xss_crs"));
  }

  // HTML-entity encoded XSS without raw '<' or '=' (caught via htmlEntityDecode bailout on '&')
  {
    auto t = evalUri("/p?q=%26%2360%3Bscript%26%2362%3Balert(1)");
    EXPECT_FALSE(t->hasVariable("", "xss_raw"));
    EXPECT_TRUE(t->hasVariable("", "xss_crs"));
  }

  // Subtle SQLi: digit-prefixed keyword "1union select 1" (tests digit+alpha non-skip boundary,
  // fingerprint "1UE1").
  {
    auto t = evalUri("/p?q=1union%20select%201");
    EXPECT_TRUE(t->hasVariable("", "sqli_raw"));
    EXPECT_TRUE(t->hasVariable("", "sqli_crs"));
  }

  // Subtle SQLi: minimal 2-token "1'--" (fingerprint "sc") and quote-free "1 or 1=1" ("1&1").
  {
    auto t1 = evalUri("/p?q=1%27--");
    EXPECT_TRUE(t1->hasVariable("", "sqli_raw"));
    EXPECT_TRUE(t1->hasVariable("", "sqli_crs"));

    auto t2 = evalUri("/p?q=1%20or%201%3D1");
    EXPECT_TRUE(t2->hasVariable("", "sqli_raw"));
    EXPECT_TRUE(t2->hasVariable("", "sqli_crs"));
  }

  // Classic SQLi and nested comment TYPE_EVIL ('X')
  {
    auto t1 = evalUri("/p?q=1%27%20OR%20%271%27%3D%271");
    EXPECT_TRUE(t1->hasVariable("", "sqli_raw"));
    EXPECT_TRUE(t1->hasVariable("", "sqli_crs"));

    auto t2 = evalUri("/p?q=/*nested/*comment*/");
    EXPECT_TRUE(t2->hasVariable("", "sqli_raw"));
    EXPECT_TRUE(t2->hasVariable("", "sqli_crs"));
  }
}

TEST(PerfTriangleTest, PmFromFilePrefilterSoundness) {
  const auto tmp_dir = std::filesystem::temp_directory_path();
  const auto data_path = tmp_dir / "wge_perf_triangle_pmf.data";
  {
    std::ofstream ofs(data_path);
    ofs << "# comment line\n";
    ofs << "sqlstate[42000]\n";
    ofs << "ora-00933\n";
    ofs << "mysql_fetch_array\n";
  }

  struct Cleanup {
    std::filesystem::path p;
    ~Cleanup() { std::error_code ec; std::filesystem::remove(p, ec); }
  } cleanup{data_path};

  const std::string directive =
      "SecRuleEngine On\n"
      "SecRule RESPONSE_BODY \"@pmFromFile " +
      data_path.string() +
      "\" \"id:8201,phase:4,pass,t:none,setvar:tx.pmf_hit=1\"\n";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  const auto& gate = engine.phaseGate(4);
  ASSERT_TRUE(gate.enabled_);
  EXPECT_EQ(gate.rule_infos_[0].mode_,
            static_cast<uint8_t>(Engine::PhaseRuleGate::RuleGateMode::ByteMask));
  EXPECT_EQ(gate.rule_infos_[0].min_len_, 9U); // "ora-00933"

  // Short benign body ("hello world" lacks '-', '[', '_') -> skipped cleanly
  {
    auto t = engine.makeTransaction();
    t->processResponseBody("hello world");
    EXPECT_FALSE(t->hasVariable("", "pmf_hit"));
  }

  // Case-insensitive match on ORA-00933
  {
    auto t = engine.makeTransaction();
    t->processResponseBody("DB error: ORA-00933 unexpected");
    EXPECT_TRUE(t->hasVariable("", "pmf_hit"));
  }
}

TEST(PerfTriangleTest, ConcurrentPooledTransactionResetStress) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:Content-Type "^application/json" "id:9000,phase:1,t:none,t:lowercase,pass,nolog,ctl:requestBodyProcessor=JSON"
      SecRule REQUEST_HEADERS:User-Agent "@rx (?i)badbot" "id:9001,phase:1,pass,t:none,setvar:tx.bot=1"
      SecRule ARGS "@detectXSS" "id:9002,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.xss=1"
      SecRule ARGS "@detectSQLi" "id:9003,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.sqli=1"
      SecRule ARGS "@contains __proto__" "id:9004,phase:2,pass,t:none,setvar:tx.proto=1"
      SecRule RESPONSE_BODY "@rx (?i)ORA-[0-9]{5}" "id:9005,phase:4,pass,t:none,setvar:tx.leak=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  EvaluationBudgetConfig bcfg;
  bcfg.max_steps = 10000;
  engine.setEvaluationBudget(bcfg);

  constexpr int kThreads = 8;
  constexpr int kIters = 200; // divisible by 4
  std::atomic<int> bot_hits{0};
  std::atomic<int> xss_hits{0};
  std::atomic<int> sqli_hits{0};
  std::atomic<int> proto_hits{0};
  std::atomic<int> leak_hits{0};

  std::vector<std::thread> threads;
  for (int tid = 0; tid < kThreads; ++tid) {
    threads.emplace_back([&, tid]() {
      HeaderMap benign_hdrs;
      benign_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
      HeaderMap bot_hdrs;
      bot_hdrs.headers.emplace("User-Agent", "BadBot/2.0");
      HeaderMap json_hdrs;
      json_hdrs.headers.emplace("User-Agent", "Mozilla/5.0");
      json_hdrs.headers.emplace("Content-Type", "application/json");

      // Single pooled Transaction per worker thread reused across all iterations via reset().
      auto t = engine.makeTransaction();
      for (int i = 0; i < kIters; ++i) {
        if (i > 0) {
          t->reset();
        }
        const int kind = (tid + i) % 4;
        if (kind == 0) {
          t->processUri("/home?id=42&tab=overview", "GET", "1.1");
          t->processRequestHeaders(benign_hdrs.makeFind(), benign_hdrs.makeTraversal(), 1);
          t->processRequestBody("");
          t->processResponseBody("hello world");
          EXPECT_FALSE(t->hasVariable("", "bot"));
          EXPECT_FALSE(t->hasVariable("", "xss"));
          EXPECT_FALSE(t->hasVariable("", "sqli"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_FALSE(t->hasVariable("", "leak"));
        } else if (kind == 1) {
          t->processUri("/s?q=%3Csvg%20onload%3D1%3E", "GET", "1.1");
          t->processRequestHeaders(bot_hdrs.makeFind(), bot_hdrs.makeTraversal(), 1);
          t->processRequestBody("");
          t->processResponseBody("ok");
          EXPECT_TRUE(t->hasVariable("", "bot"));
          EXPECT_TRUE(t->hasVariable("", "xss"));
          EXPECT_FALSE(t->hasVariable("", "sqli"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_FALSE(t->hasVariable("", "leak"));
          bot_hits.fetch_add(1, std::memory_order_relaxed);
          xss_hits.fetch_add(1, std::memory_order_relaxed);
        } else if (kind == 2) {
          t->processUri("/s?q=1%27%20OR%20%271%27%3D%271", "GET", "1.1");
          t->processRequestHeaders(benign_hdrs.makeFind(), benign_hdrs.makeTraversal(), 1);
          t->processRequestBody("");
          t->processResponseBody("ORA-00933: error");
          EXPECT_FALSE(t->hasVariable("", "bot"));
          EXPECT_TRUE(t->hasVariable("", "sqli"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_TRUE(t->hasVariable("", "leak"));
          sqli_hits.fetch_add(1, std::memory_order_relaxed);
          leak_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
          t->processUri("/api/save", "POST", "1.1");
          t->processRequestHeaders(json_hdrs.makeFind(), json_hdrs.makeTraversal(), 2);
          t->processRequestBody(R"({"x":"__proto__","n":"123"})");
          t->processResponseBody("ok");
          EXPECT_FALSE(t->hasVariable("", "bot"));
          EXPECT_FALSE(t->hasVariable("", "xss"));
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

  const int expected_per_kind = kThreads * (kIters / 4);
  EXPECT_EQ(bot_hits.load(), expected_per_kind);
  EXPECT_EQ(xss_hits.load(), expected_per_kind);
  EXPECT_EQ(sqli_hits.load(), expected_per_kind);
  EXPECT_EQ(proto_hits.load(), expected_per_kind);
  EXPECT_EQ(leak_hits.load(), expected_per_kind);
  EXPECT_EQ(engine.evaluationBudgetMetrics().snapshot().transactions_checked,
            static_cast<uint64_t>(kThreads * kIters));
}

} // namespace Common
} // namespace Wge
