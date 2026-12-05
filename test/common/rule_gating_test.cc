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

#include "common/regex_prefilter.h"
#include "engine.h"

namespace Wge {
namespace Common {

namespace {
struct HeaderMap {
  std::unordered_multimap<std::string, std::string> headers;

  HeaderFind makeFind() const {
    return [this](const std::string& key) {
      std::vector<std::string_view> out;
      auto range = headers.equal_range(key);
      for (auto it = range.first; it != range.second; ++it) {
        out.emplace_back(it->second);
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

TEST(RuleGatingTest, ByteMaskComputeAndFoldUpperToLower) {
  // Verify branchless 8-byte ASCII fast path and non-ASCII fallback across all lengths/positions.
  for (size_t len = 0; len <= 33; ++len) {
    std::string s(len, 'a');
    for (size_t i = 0; i < len; ++i) {
      s[i] = static_cast<char>((i * 7 + 32) % 95 + 32);
    }
    ByteMask256 got = ByteMask256::compute(s);
    ByteMask256 expected;
    for (unsigned char c : s) {
      expected.set(c);
    }
    EXPECT_EQ(got, expected) << "ASCII len=" << len;
    EXPECT_TRUE(got.isPureAscii());

    if (len > 0) {
      s[len / 2] = static_cast<char>(0xC3);
      ByteMask256 got_utf = ByteMask256::compute(s);
      ByteMask256 expected_utf;
      for (unsigned char c : s) {
        expected_utf.set(c);
      }
      EXPECT_EQ(got_utf, expected_utf) << "UTF8 len=" << len;
      EXPECT_FALSE(got_utf.isPureAscii());
    }
  }

  // Verify exact foldAsciiUpperToLower preserves non-alpha/non-ASCII bits and folds A-Z -> a-z.
  ByteMask256 mixed = ByteMask256::compute(std::string("AZ09!@_\xc3\xa9", 9));
  ByteMask256 folded = mixed.foldAsciiUpperToLower();
  EXPECT_FALSE(folded.test('A'));
  EXPECT_FALSE(folded.test('Z'));
  EXPECT_TRUE(folded.test('a'));
  EXPECT_TRUE(folded.test('z'));
  EXPECT_TRUE(folded.test('0'));
  EXPECT_TRUE(folded.test('9'));
  EXPECT_TRUE(folded.test('!'));
  EXPECT_TRUE(folded.test('@'));
  EXPECT_TRUE(folded.test('_'));
  EXPECT_TRUE(folded.test(0xC3));
  EXPECT_TRUE(folded.test(0xA9));
}

TEST(RuleGatingTest, TransformsAndDefaultActionsSoundness) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecDefaultAction "phase:2,pass,t:lowercase"
      SecRule ARGS "@rx ^select\s+from$" "id:1001,phase:2,pass,t:none,setvar:tx.r_none=1"
      SecRule ARGS "@rx ^select\s+from$" "id:1002,phase:2,pass,setvar:tx.r_default_lower=1"
      SecRule ARGS "@rx <script>" "id:1003,phase:2,pass,t:none,t:urlDecodeUni,t:lowercase,setvar:tx.r_url_lower=1"
      SecRule ARGS "@rx <script>" "id:1004,phase:2,pass,t:none,t:urlDecodeUni,t:urlDecodeUni,t:lowercase,setvar:tx.r_double_url=1"
      SecRule ARGS "@rx alert\(" "id:1005,phase:2,pass,t:none,t:utf8toUnicode,t:urlDecodeUni,t:htmlEntityDecode,t:jsDecode,t:cssDecode,t:removeNulls,setvar:tx.r_xss_chain=1"
      SecRule QUERY_STRING "@streq 0" "id:1006,phase:2,pass,t:none,t:length,setvar:tx.r_empty_len=1"
      SecRule ARGS "@contains union+all" "id:1007,phase:2,pass,t:none,setvar:tx.r_contains=1"
      SecRule ARGS "@beginsWith admin_" "id:1008,phase:2,pass,t:none,setvar:tx.r_begins=1"
      SecRule ARGS "@endsWith .passwd" "id:1009,phase:2,pass,t:none,setvar:tx.r_ends=1"
      SecRule ARGS "@pm eval exec system" "id:1010,phase:2,pass,t:none,setvar:tx.r_pm=1"
      SecRule ARGS "@rx ^cat foo$" "id:1011,phase:2,pass,t:none,t:cmdLine,setvar:tx.r_cmdline=1"
      SecRule ARGS "@rx ^%u00e9$" "id:1012,phase:2,pass,t:none,t:utf8toUnicode,setvar:tx.r_utf8_expand=1"
      SecRule ARGS "@rx ^a b$" "id:1013,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.r_plus_space=1"
      SecRule ARGS "@rx ^a b$" "id:1014,phase:2,pass,t:none,t:normalizePathWin,t:replaceComments,setvar:tx.r_win_comment=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  const auto& gate = engine.phaseGate(2);
  EXPECT_TRUE(gate.enabled_);
  EXPECT_EQ(gate.rule_infos_[0].mode_,
            static_cast<uint8_t>(Engine::PhaseRuleGate::RuleGateMode::ByteMask));

  // 1) Benign request with empty query string triggers ONLY t:length == 0 on QUERY_STRING.
  {
    auto t = engine.makeTransaction();
    t->processUri("/index.html", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "r_none"));
    EXPECT_FALSE(t->hasVariable("", "r_default_lower"));
    EXPECT_FALSE(t->hasVariable("", "r_url_lower"));
    EXPECT_FALSE(t->hasVariable("", "r_double_url"));
    EXPECT_FALSE(t->hasVariable("", "r_xss_chain"));
    EXPECT_TRUE(t->hasVariable("", "r_empty_len"));
    EXPECT_FALSE(t->hasVariable("", "r_contains"));
    EXPECT_FALSE(t->hasVariable("", "r_begins"));
    EXPECT_FALSE(t->hasVariable("", "r_ends"));
    EXPECT_FALSE(t->hasVariable("", "r_pm"));
    EXPECT_FALSE(t->hasVariable("", "r_cmdline"));
    EXPECT_FALSE(t->hasVariable("", "r_utf8_expand"));
    EXPECT_FALSE(t->hasVariable("", "r_plus_space"));
    EXPECT_FALSE(t->hasVariable("", "r_win_comment"));
  }

  // 2) Uppercase "SELECT FROM" misses t:none (1001) and matches SecDefaultAction t:lowercase
  // (1002).
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=SELECT%20FROM", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "r_none"));
    EXPECT_TRUE(t->hasVariable("", "r_default_lower"));
    EXPECT_FALSE(t->hasVariable("", "r_empty_len"));
  }

  // 3) Single vs double URL encoding distinguishes 1003 vs 1004.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=%25253CSCRIPT%25253E", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "r_url_lower"));
    EXPECT_TRUE(t->hasVariable("", "r_double_url"));
  }

  // 4) HTML entity + XSS 6-transform chain + literal operators + @pm.
  {
    auto t = engine.makeTransaction();
    t->processUri(
        "/q?x=%26%2397%3Blert(&c=1union%2Ball2&b=admin_root&e=etc.passwd&p=fooEXECbar", "GET",
        "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "r_xss_chain"));
    EXPECT_TRUE(t->hasVariable("", "r_contains"));
    EXPECT_TRUE(t->hasVariable("", "r_begins"));
    EXPECT_TRUE(t->hasVariable("", "r_ends"));
    EXPECT_TRUE(t->hasVariable("", "r_pm"));
  }

  // 5) t:cmdLine (comma -> space, quotes removed, lowercase), t:urlDecodeUni '+' -> space,
  // t:normalizePathWin + t:replaceComments ('\*...*\'), and t:utf8ToUnicode length expansion (2->6
  // bytes).
  {
    const std::string uri =
        std::string("/q?cmd=C'A'T,FOO&plus=a%2Bb&wc=a%5C*x*%5Cb&u=\xc3\xa9");
    auto t = engine.makeTransaction();
    t->processUri(uri, "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "r_cmdline"));
    EXPECT_TRUE(t->hasVariable("", "r_plus_space"));
    EXPECT_TRUE(t->hasVariable("", "r_win_comment"));
    EXPECT_TRUE(t->hasVariable("", "r_utf8_expand"));
  }
}

TEST(RuleGatingTest, UnicodeCaseFoldAndVerticalTabSoundness) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule ARGS "@rx (?i)scr[i]pt" "id:2001,phase:2,pass,t:none,setvar:tx.raw_script=1"
      SecRule ARGS "@rx (?i)scr[i]pt" "id:2002,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.dec_script=1"
      SecRule ARGS "@rx (?i)o[k]" "id:2003,phase:2,pass,t:none,setvar:tx.raw_ok=1"
      SecRule ARGS "@rx ^\S+$" "id:2004,phase:2,pass,t:none,setvar:tx.nonspace=1"
      SecRule ARGS "@rx (?i)(?:eval|exec)(?=\s*\()" "id:2005,phase:2,pass,t:none,setvar:tx.pcre_lookahead=1"
      SecRule ARGS "@rx (['\x22])abc\1" "id:2006,phase:2,pass,capture,t:none,setvar:tx.pcre_backref=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  EXPECT_TRUE(engine.phaseGate(2).enabled_);

  // Raw UTF-8 long-s (U+017F = \xc5\xbf) and Kelvin (U+212A = \xe2\x84\xaa) under RE2 (?i).
  {
    const std::string uri = std::string("/q?a=\xc5\xbf") + "cript&b=o\xe2\x84\xaa";
    auto t = engine.makeTransaction();
    t->processUri(uri, "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "raw_script"));
    EXPECT_TRUE(t->hasVariable("", "raw_ok"));
  }

  // ASCII ARGS value "%C5%BFcript" becomes non-ASCII UTF-8 "\xc5\xbfcript" AFTER t:urlDecodeUni.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=%25C5%25BFcript", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "raw_script"));
    EXPECT_TRUE(t->hasVariable("", "dec_script"));
  }

  // Vertical tab (\x0b): RE2 \S matches \x0b.
  {
    const std::string uri = std::string("/q?a=x\x0b") + "y";
    auto t = engine.makeTransaction();
    t->processUri(uri, "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "nonspace"));
  }

  // PCRE2 lookahead and backreference.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=EVAL(1)&b='abc'", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "pcre_lookahead"));
    EXPECT_TRUE(t->hasVariable("", "pcre_backref"));
  }

  // Negative check: mismatched quotes must NOT trigger backreference rule.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=eval_safe&b='abc\"", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "pcre_lookahead"));
    EXPECT_FALSE(t->hasVariable("", "pcre_backref"));
  }
}

TEST(RuleGatingTest, NegatedOperatorsChainsCapturesSkipAfterAndCtl) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule ARGS:disable_r1 "@streq 1" "id:3000,phase:1,pass,t:none,ctl:ruleRemoveById=3001"
      SecRule ARGS:skip_block "@streq 1" "id:3010,phase:2,pass,t:none,skipAfter:END_BLOCK,setvar:tx.did_skip=1"
      SecRule ARGS "@rx (?i)(attack_[0-9]+)" "id:3001,phase:2,pass,t:none,capture,setvar:tx.cap=%{TX.1},chain"
        SecRule MATCHED_VAR "@contains 42" "t:none,setvar:tx.chain_hit=1"
      SecRule ARGS "!@rx ^[a-z0-9]+$" "id:3002,phase:2,pass,t:none,setvar:tx.neg_hit=1"
      SecMarker "END_BLOCK"
      SecRule ARGS "@rx after_marker" "id:3003,phase:2,pass,t:none,setvar:tx.after_hit=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  // 1) Normal chain + capture + negated operator + post-marker rule.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?a=ATTACK_42!&b=after_marker", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "did_skip"));
    EXPECT_TRUE(t->hasVariable("", "chain_hit"));
    ASSERT_TRUE(t->hasVariable("", "cap"));
    EXPECT_EQ(std::get<std::string_view>(t->getVariable("", "cap")), "ATTACK_42");
    EXPECT_TRUE(t->hasVariable("", "neg_hit"));
    EXPECT_TRUE(t->hasVariable("", "after_hit"));
  }

  // 2) ctl:ruleRemoveById suppresses 3001 while 3002 and 3003 still execute accurately.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?disable_r1=1&a=ATTACK_42!&b=after_marker", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "chain_hit"));
    EXPECT_TRUE(t->hasVariable("", "neg_hit"));
    EXPECT_TRUE(t->hasVariable("", "after_hit"));
  }

  // 3) skipAfter skips 3001 and 3002, resuming at 3003.
  {
    auto t = engine.makeTransaction();
    t->processUri("/q?skip_block=1&a=ATTACK_42!&b=after_marker", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_TRUE(t->hasVariable("", "did_skip"));
    EXPECT_FALSE(t->hasVariable("", "chain_hit"));
    EXPECT_FALSE(t->hasVariable("", "neg_hit"));
    EXPECT_TRUE(t->hasVariable("", "after_hit"));
  }

  // 4) Empty ARGS collection: even negated !@rx (3002) must NOT match when ARGS is empty.
  {
    auto t = engine.makeTransaction();
    t->processUri("/clean", "GET", "1.1");
    t->processRequestHeaders(nullptr, nullptr, 0);
    t->processRequestBody("");
    EXPECT_FALSE(t->hasVariable("", "chain_hit"));
    EXPECT_FALSE(t->hasVariable("", "neg_hit"));
    EXPECT_FALSE(t->hasVariable("", "after_hit"));
  }
}

TEST(RuleGatingTest, HeaderFindWithoutTraversalAndResponseBodyGating) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:User-Agent "@rx (?i)sqlmap" "id:4001,phase:1,pass,t:none,setvar:tx.ua_hit=1"
      SecRule REQUEST_COOKIES|!REQUEST_COOKIES:/__utm/ "@rx (?i)evil_cookie" "id:4002,phase:2,pass,t:none,setvar:tx.cookie_hit=1"
      SecRule RESPONSE_BODY "@rx (?i)SQLSTATE\[[0-9]+\]" "id:4003,phase:4,pass,t:none,setvar:tx.resp_leak=1"
      SecRule RESPONSE_BODY "@rx (?i)ORA-[0-9]{5}" "id:4004,phase:4,pass,t:none,setvar:tx.ora_leak=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  // Caller supplies request_header_find WITHOUT request_header_traversal: gating must fail-open
  // for REQUEST_HEADERS so rule 4001 still matches.
  {
    HeaderMap hmap;
    hmap.headers.emplace("user-agent", "sqlmap/1.7");
    hmap.headers.emplace("cookie", "__utma=evil_cookie; sid=safe_val");

    auto t = engine.makeTransaction();
    t->processUri("/page", "GET", "1.1");
    t->processRequestHeaders(hmap.makeFind(), nullptr, 2);
    t->processRequestBody("");
    t->processResponseBody("Fatal error: SQLSTATE[42000] syntax error");

    EXPECT_TRUE(t->hasVariable("", "ua_hit"));
    EXPECT_FALSE(t->hasVariable("", "cookie_hit"));
    EXPECT_TRUE(t->hasVariable("", "resp_leak"));
    EXPECT_FALSE(t->hasVariable("", "ora_leak"));
  }

  // With traversal + non-excluded evil cookie + benign response body.
  {
    HeaderMap hmap;
    hmap.headers.emplace("user-agent", "Mozilla/5.0");
    hmap.headers.emplace("cookie", "session=EVIL_COOKIE_123");

    auto t = engine.makeTransaction();
    t->processUri("/page", "GET", "1.1");
    t->processRequestHeaders(hmap.makeFind(), hmap.makeTraversal(), 2);
    t->processRequestBody("");
    t->processResponseBody("hello world");

    EXPECT_FALSE(t->hasVariable("", "ua_hit"));
    EXPECT_TRUE(t->hasVariable("", "cookie_hit"));
    EXPECT_FALSE(t->hasVariable("", "resp_leak"));
    EXPECT_FALSE(t->hasVariable("", "ora_leak"));
  }
}

TEST(RuleGatingTest, ConcurrentMultiThreadedSoundness) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRule REQUEST_HEADERS:Content-Type "^application/json" "id:5000,phase:1,t:none,t:lowercase,pass,nolog,ctl:requestBodyProcessor=JSON"
      SecRule ARGS|ARGS_NAMES|REQUEST_COOKIES|REQUEST_HEADERS "@rx (?i)(?:union\s+select|<script|etc/passwd)" "id:5001,phase:2,pass,t:none,t:urlDecodeUni,setvar:tx.attack=1"
      SecRule ARGS|REQUEST_BODY "@contains __proto__" "id:5002,phase:2,pass,t:none,setvar:tx.proto=1"
      SecRule RESPONSE_BODY "@rx (?i)(?:mysql_fetch|ORA-\d{5})" "id:5003,phase:4,pass,t:none,setvar:tx.leak=1"
  )SECLANG";

  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  std::atomic<int> attack_hits{0};
  std::atomic<int> proto_hits{0};
  std::atomic<int> leak_hits{0};
  std::vector<std::thread> threads;

  constexpr int kThreads = 8;
  constexpr int kIters = 150;
  for (int tid = 0; tid < kThreads; ++tid) {
    threads.emplace_back([&, tid]() {
      HeaderMap json_hdrs;
      json_hdrs.headers.emplace("content-type", "application/json");
      json_hdrs.headers.emplace("user-agent", "Mozilla/5.0");

      HeaderMap benign_hdrs;
      benign_hdrs.headers.emplace("user-agent", "Mozilla/5.0");
      benign_hdrs.headers.emplace("accept-language", "en-US,en;q=0.9");

      for (int i = 0; i < kIters; ++i) {
        const int kind = (tid + i) % 3;
        auto t = engine.makeTransaction();
        if (kind == 0) {
          t->processUri("/ok?id=123&name=alice", "GET", "1.1");
          t->processRequestHeaders(benign_hdrs.makeFind(), benign_hdrs.makeTraversal(), 2);
          t->processRequestBody("");
          t->processResponseBody("hello world");
          EXPECT_FALSE(t->hasVariable("", "attack"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_FALSE(t->hasVariable("", "leak"));
        } else if (kind == 1) {
          t->processUri("/search?q=1%20UNION%20SELECT%201", "GET", "1.1");
          t->processRequestHeaders(benign_hdrs.makeFind(), benign_hdrs.makeTraversal(), 2);
          t->processRequestBody("");
          t->processResponseBody("ORA-00933: SQL command not properly ended");
          EXPECT_TRUE(t->hasVariable("", "attack"));
          EXPECT_FALSE(t->hasVariable("", "proto"));
          EXPECT_TRUE(t->hasVariable("", "leak"));
          attack_hits.fetch_add(1, std::memory_order_relaxed);
          leak_hits.fetch_add(1, std::memory_order_relaxed);
        } else {
          t->processUri("/api/update", "POST", "1.1");
          t->processRequestHeaders(json_hdrs.makeFind(), json_hdrs.makeTraversal(), 2);
          t->processRequestBody(R"({"key":"__proto__","v":"normal"})");
          t->processResponseBody("ok");
          EXPECT_FALSE(t->hasVariable("", "attack"));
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

  EXPECT_EQ(attack_hits.load(), kThreads * (kIters / 3));
  EXPECT_EQ(proto_hits.load(), kThreads * (kIters / 3));
  EXPECT_EQ(leak_hits.load(), kThreads * (kIters / 3));
}

} // namespace Common
} // namespace Wge
