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

#include "common/hyperscan/scanner.h"
#include "common/literal_match/scanner.h"
#include "common/lru_cache.hpp"
#include "common/pcre/scanner.h"
#include "common/re2/scanner.h"
#include "common/regex_prefilter.h"
#include "persistent_storage/storage.h"
#include "variable/full_name.h"

namespace Wge {
namespace Common {

TEST(LruCacheSafetyTest, NullFactoryDoesNotDeadlockAndPeekBounds) {
  LruCache<int, std::string, 31> cache(4);
  bool called = false;
  // Missing key with null factory must release read lock and not deadlock subsequent writes.
  cache.access(42, [&](std::string&) { called = true; }, nullptr);
  EXPECT_FALSE(called);

  // Subsequent write to the same key must succeed cleanly without deadlock.
  std::string out;
  cache.access(42, [&](std::string& v) { out = v; }, []() { return std::string("hello"); });
  EXPECT_EQ(out, "hello");

  // Out-of-bounds positional peek must pass nullptr without dereferencing end().
  bool peek_called = false;
  const std::string* peeked = &out;
  cache.peek(static_cast<size_t>(99), [&](const std::string* v) {
    peek_called = true;
    peeked = v;
  });
  EXPECT_TRUE(peek_called);
  EXPECT_EQ(peeked, nullptr);
}

TEST(LruCacheSafetyTest, ConcurrentAccessAndEviction) {
  LruCache<int, int, 61> cache(16);
  std::atomic<int> sum{0};
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 400; ++i) {
        int key = (t * 17 + i) % 48;
        int val = 0;
        cache.access(
            key, [&](int& v) { val = v; }, [key]() { return key * 2 + 1; });
        EXPECT_EQ(val, key * 2 + 1);
        sum.fetch_add(val, std::memory_order_relaxed);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  EXPECT_GT(sum.load(), 0);
}

TEST(LiteralMatchSafetyTest, AnchorsCaseLessAndNonLiterals) {
  EXPECT_TRUE(LiteralMatch::Scanner::isLiteralPattern("^.*$"));
  EXPECT_TRUE(LiteralMatch::Scanner::isLiteralPattern("^.+$"));
  EXPECT_TRUE(LiteralMatch::Scanner::isLiteralPattern("^$"));
  EXPECT_TRUE(LiteralMatch::Scanner::isLiteralPattern("(?i)^hello$"));
  EXPECT_TRUE(LiteralMatch::Scanner::isLiteralPattern("(?i)^prefix"));
  EXPECT_TRUE(LiteralMatch::Scanner::isLiteralPattern("(?i)suffix$"));

  // Inner anchors and bare anchors must not be classified as literal patterns.
  EXPECT_FALSE(LiteralMatch::Scanner::isLiteralPattern("a^b"));
  EXPECT_FALSE(LiteralMatch::Scanner::isLiteralPattern("a$b"));
  EXPECT_FALSE(LiteralMatch::Scanner::isLiteralPattern(""));
  EXPECT_FALSE(LiteralMatch::Scanner::isLiteralPattern("^"));
  EXPECT_FALSE(LiteralMatch::Scanner::isLiteralPattern("$"));

  LiteralMatch::Scanner any_scanner(std::string_view("^.*$"), false);
  EXPECT_TRUE(any_scanner.match(""));
  EXPECT_TRUE(any_scanner.match("anything"));

  LiteralMatch::Scanner empty_scanner(std::string_view("^$"), false);
  EXPECT_TRUE(empty_scanner.match(""));
  EXPECT_FALSE(empty_scanner.match("x"));

  LiteralMatch::Scanner ci_exact(std::string_view("(?i)^HeLLo$"), false);
  EXPECT_TRUE(ci_exact.match("hello"));
  EXPECT_TRUE(ci_exact.match("HELLO"));
  EXPECT_FALSE(ci_exact.match("hello!"));

  LiteralMatch::Scanner ci_sub(std::string_view("(?i)ScrIpt"), false);
  EXPECT_TRUE(ci_sub.match("xxSCRIPTyy"));
  EXPECT_FALSE(ci_sub.match("xxscrypt"));
}

TEST(PcreSafetyTest, MatchGlobalWithCaptureGroupsTerminates) {
  Pcre::Scanner scanner(std::string_view("(a)(b)"), false, true);
  std::vector<std::pair<size_t, size_t>> results;
  scanner.matchGlobal("xxabyyabzz", results);
  ASSERT_EQ(results.size(), 2u);
  EXPECT_EQ(results[0], (std::pair<size_t, size_t>{2, 4}));
  EXPECT_EQ(results[1], (std::pair<size_t, size_t>{6, 8}));
}

TEST(PcreSafetyTest, ConcurrentSetMatchLimitAndMatch) {
  Pcre::Scanner scanner(std::string_view("(?i)(?:select|union)\\s+from"), false, true);
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 200; ++i) {
        scanner.setMatchLimit(10000);
        EXPECT_TRUE(scanner.match("SELECT   FROM users"));
        EXPECT_FALSE(scanner.match("normal benign input"));
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

TEST(RegexPrefilterTest, SoundnessAndUnicodePosixEdgeCases) {
  auto might = [](std::string_view pat, std::string_view subj, bool ci = false) {
    auto pf = RegexPrefilter::compile(pat, ci);
    auto mask = ByteMask256::compute(subj);
    return pf.mightMatch(subj, &mask);
  };

  // Unicode Kelvin (U+212A) and long-s (U+017F) under (?i) must not be rejected.
  EXPECT_TRUE(might("(?i)script", "\xc5\xbf" "cript"));
  EXPECT_TRUE(might("(?i)ok", "o\xe2\x84\xaa"));

  // POSIX classes, \h, \v, octal class, hex-brace, lookarounds, literal '{'
  EXPECT_FALSE(might("(?i)\\bselect[[:space:]]+from\\b", "select_from"));
  EXPECT_TRUE(might("(?i)\\bselect[[:space:]]+from\\b", "SELECT\tFROM"));
  EXPECT_FALSE(might("[[:cntrl:]]", "normal ascii text 123"));
  EXPECT_TRUE(might("[[:cntrl:]]", "has\x01ctrl"));
  EXPECT_FALSE(might("[^\\x00-\\x7f]", "pure ascii 123"));
  EXPECT_TRUE(might("[^\\x00-\\x7f]", "utf8 \xc3\xa9"));
  EXPECT_TRUE(might("[^\\s]", "\x0b"));
  EXPECT_FALSE(might("(?i)(?:eval|exec)(?=\\s*\\()", "hello world"));
  EXPECT_TRUE(might("(?i)(?:eval|exec)(?=\\s*\\()", "eval(1)"));
  EXPECT_FALSE(might("foo{bar}", "hello"));
  EXPECT_TRUE(might("foo{bar}", "foo{bar}"));
  EXPECT_FALSE(might("[\\000-\\037]", "normal"));
  EXPECT_TRUE(might("[\\000-\\037]", "a\nb"));
  EXPECT_FALSE(might("\\x{00}", "normal"));
  EXPECT_TRUE(might("\\x{00}", std::string_view("a\0b", 3)));

  // Unsupported constructs fall back conservatively (never false negative).
  EXPECT_TRUE(might("(?x) a b c", "xyz"));
  EXPECT_TRUE(might("(a)\\1", "xyz"));
  EXPECT_TRUE(might("abc|", ""));

  // Cross-check soundness against real RE2 across diverse patterns & subjects.
  const std::vector<std::string> patterns = {
      "(?i)<script[^>]*>",
      "(?i)\\b(?:union|select)[[:space:]]+from\\b",
      "(?:\\.\\./|\\.\\.\\\\)",
      "(?i)(?:['\"`;]|--|/\\*)",
      "[^\\x00-\\x7f]",
      "(?i)[^a-z0-9_.-]",
      "^[0-9]{2,4}-[a-z]+$",
      "(?i)(?:php|asp|jsp)\\b",
      "\\x00|\\r|\\n",
      "(?:(?i)foo)BAR",
      "(?i)foo|(?-i)BAR",
      "[[:cntrl:]]+",
      "(?i)(?:select|insert|update|delete)[[:space:]]+(?:from|into|set)",
  };
  const std::vector<std::string> subjects = {
      "",
      "1",
      "hello world",
      "en-US,en;q=0.9",
      "<SCRIPT src=x>",
      "UNION\tFROM dual",
      "../../etc/passwd",
      "1' OR '1'='1",
      "utf8 \xc3\xa9",
      "\xc5\xbf" "cript",
      "2026-test",
      "FOOBAR",
      "foobar",
      "BAR",
      "bar",
      std::string("a\0b", 3),
      "a\nb",
      "index.PHP",
  };

  for (const auto& pat : patterns) {
    Re2::Scanner re2(pat, false, false);
    ASSERT_TRUE(re2.ok()) << pat;
    for (const auto& subj : subjects) {
      bool re2_matched = re2.match(subj);
      auto mask = ByteMask256::compute(subj);
      bool pf_might = re2.prefilter().mightMatch(subj, &mask);
      if (re2_matched) {
        EXPECT_TRUE(pf_might) << "False negative for pattern='" << pat << "' subject='" << subj
                              << "'";
      }
    }
  }
}

TEST(HyperscanSafetyTest, ConcurrentMultiDatabaseScratchSync) {
  auto db1 = std::make_shared<Hyperscan::HsDataBase>("alpha", true, true, true, false, false);
  Hyperscan::Scanner scanner1(db1);

  std::vector<std::thread> threads;
  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&]() {
      int hits = 0;
      for (int i = 0; i < 50; ++i) {
        scanner1.blockScan(
            "xxALPHAyy", Hyperscan::Scanner::ScanMode::Normal,
            [](uint64_t, unsigned long long, unsigned long long, unsigned int, void* ud) {
              ++(*static_cast<int*>(ud));
              return 1;
            },
            &hits);
      }
      EXPECT_EQ(hits, 50);
    });
  }
  for (auto& th : threads) {
    th.join();
  }
  threads.clear();

  // Compiling a second, larger DB bumps global scratch version; workers must sync cleanly.
  std::vector<std::string_view> many = {"alpha", "beta", "gamma", "delta", "epsilon", "zeta",
                                        "eta",   "theta", "iota", "kappa", "lambda",  "mu"};
  auto db2 = std::make_shared<Hyperscan::HsDataBase>(many, true, true, true, false, false);
  Hyperscan::Scanner scanner2(db2);

  for (int t = 0; t < 4; ++t) {
    threads.emplace_back([&]() {
      int hits = 0;
      for (int i = 0; i < 50; ++i) {
        scanner1.blockScan(
            "alpha", Hyperscan::Scanner::ScanMode::Normal,
            [](uint64_t, unsigned long long, unsigned long long, unsigned int, void* ud) {
              ++(*static_cast<int*>(ud));
              return 1;
            },
            &hits);
        scanner2.blockScan(
            "lambda", Hyperscan::Scanner::ScanMode::Normal,
            [](uint64_t, unsigned long long, unsigned long long, unsigned int, void* ud) {
              ++(*static_cast<int*>(ud));
              return 1;
            },
            &hits);
      }
      EXPECT_EQ(hits, 100);
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

TEST(PersistentStorageSafetyTest, ConcurrentReadWriteNoUaf) {
  PersistentStorage::Storage storage;
  std::vector<std::thread> threads;
  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&, t]() {
      for (int i = 0; i < 200; ++i) {
        // Ephemeral collection name string exercises owned-key storage safety.
        std::string col_name = "ip_" + std::to_string(i % 16);
        storage.initCollection(PersistentStorage::Storage::Type::IP, col_name);
        auto* col = storage.collection(PersistentStorage::Storage::Type::IP, col_name);
        ASSERT_NE(col, nullptr);
        std::string val_str = "val_" + std::to_string(t) + "_" + std::to_string(i);
        col->set("msg", std::string_view(val_str));
        auto fetched = col->get("msg");
        ASSERT_TRUE(std::holds_alternative<std::string>(fetched));
        EXPECT_TRUE(std::get<std::string>(fetched).starts_with("val_"));
        EXPECT_GE(col->size(), 1u);
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }
}

TEST(FullNameSafetyTest, ValueEqualityAndHashAcrossDistinctBuffers) {
  std::string main1 = "ARGS_GET";
  std::string main2 = "ARGS_GET";
  std::string sub1 = "foo";
  std::string sub2 = "foo";
  ASSERT_NE(main1.data(), main2.data());

  Variable::FullName a{main1, sub1};
  Variable::FullName b{main2, sub2};
  Variable::FullName c{main2, "bar"};

  EXPECT_EQ(a, b);
  EXPECT_NE(a, c);
  EXPECT_EQ(std::hash<Variable::FullName>()(a), std::hash<Variable::FullName>()(b));

  std::unordered_map<Variable::FullName, int> map;
  map.emplace(a, 7);
  auto it = map.find(b);
  ASSERT_NE(it, map.end());
  EXPECT_EQ(it->second, 7);
  EXPECT_EQ(map.find(c), map.end());
}

} // namespace Common
} // namespace Wge
