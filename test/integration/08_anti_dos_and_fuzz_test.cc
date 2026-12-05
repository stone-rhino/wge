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
#include <array>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <forward_list>
#include <iostream>
#include <list>
#include <memory>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <unordered_map>
#include <utility>
#include <variant>
#include <vector>

#include <gtest/gtest.h>

#include "common/auto_canonicalize.h"
#include "common/engine_metrics.h"
#include "common/evaluation_budget.h"
#include "common/field_contract.h"
#include "common/property_store.h"
#include "common/ragel/json.h"
#include "common/ragel/multi_part.h"
#include "common/ragel/query_param.h"
#include "common/ragel/uri_parser.h"
#include "common/ragel/xml.h"
#include "common/semantic_scorer.h"
#include "engine.h"
#include "transformation/hex_encode.h"
#include "variable/tx.h"

namespace Wge {
namespace Integration {

namespace {

// Deterministic fast xorshift64* PRNG for reproducible structure-aware fuzzing.
class FastPrng {
public:
  explicit FastPrng(uint64_t seed) noexcept : state_(seed ? seed : 0x9E3779B97F4A7C15ULL) {}

  uint64_t next() noexcept {
    uint64_t x = state_;
    x ^= x >> 12;
    x ^= x << 25;
    x ^= x >> 27;
    state_ = x;
    return x * 0x2545F4914F6CDD1DULL;
  }

  size_t range(size_t bound) noexcept { return bound > 0 ? static_cast<size_t>(next() % bound) : 0; }

private:
  uint64_t state_;
};

std::string buildNestedXml(size_t depth) {
  std::string xml;
  xml.reserve(depth * 7 + 8);
  for (size_t i = 0; i < depth; ++i) {
    xml += "<n>";
  }
  xml += "leaf";
  for (size_t i = 0; i < depth; ++i) {
    xml += "</n>";
  }
  return xml;
}

std::string buildMultiPartBody(size_t parts, std::string_view boundary) {
  std::string body;
  body.reserve(parts * 96 + 64);
  for (size_t i = 0; i < parts; ++i) {
    body += "--";
    body += boundary;
    body += "\r\nContent-Disposition: form-data; name=\"k";
    body += std::to_string(i);
    body += "\"\r\n\r\nv";
    body += std::to_string(i);
    body += "\r\n";
  }
  body += "--";
  body += boundary;
  body += "--";
  return body;
}

std::string buildQueryString(size_t params) {
  std::string qs;
  qs.reserve(params * 14);
  for (size_t i = 0; i < params; ++i) {
    if (i > 0) {
      qs.push_back('&');
    }
    qs += "p";
    qs += std::to_string(i);
    qs += "=v";
    qs += std::to_string(i);
  }
  return qs;
}

void mutatePayload(FastPrng& rng, std::string& out) {
  static constexpr std::array<std::string_view, 28> kFragments = {
      "<n>",       "</n>",         "<a b=\"1\"/>", "<![CDATA[",  "]]>",      "<!--",
      "-->",       "{\"",          "\":",          "}",          "[",        "]",
      "\"",        "'",            "\\",           "\\\\",       "--B\r\n",  "--B--",
      "--Bextra",  "&k=v",         "%252f",        "%u003c",     "&#x3c;",   "../",
      ";cat /etc", "\xC0\xAF",     "\xED\xA0\x80", "\xF4\x90\x80\x80",
  };

  constexpr size_t kMaxPayloadBytes = 512;
  const size_t ops = 1 + rng.range(3);
  for (size_t op = 0; op < ops; ++op) {
    const size_t choice = rng.range(6);
    switch (choice) {
    case 0: {
      // Insert embedded NUL byte.
      const size_t pos = rng.range(out.size() + 1);
      if (out.size() < kMaxPayloadBytes) {
        out.insert(pos, 1, '\0');
      }
    } break;
    case 1: {
      // Truncate at random offset.
      if (!out.empty()) {
        out.resize(rng.range(out.size()));
      }
    } break;
    case 2: {
      // Splice structural / encoding / invalid-UTF8 fragment.
      const std::string_view frag = kFragments[rng.range(kFragments.size())];
      if (out.size() + frag.size() <= kMaxPayloadBytes) {
        const size_t pos = rng.range(out.size() + 1);
        out.insert(pos, frag.data(), frag.size());
      }
    } break;
    case 3: {
      // Flip random byte (including high/control bytes).
      if (!out.empty()) {
        const size_t pos = rng.range(out.size());
        out[pos] = static_cast<char>(rng.next() & 0xFFu);
      }
    } break;
    case 4: {
      // Insert repeated escape run.
      static constexpr std::array<std::string_view, 4> kRuns = {"%25", "\\\\", "&#999999;", "../"};
      const std::string_view unit = kRuns[rng.range(kRuns.size())];
      const size_t reps = 2 + rng.range(8);
      if (out.size() + unit.size() * reps <= kMaxPayloadBytes) {
        const size_t pos = rng.range(out.size() + 1);
        std::string run;
        run.reserve(unit.size() * reps);
        for (size_t r = 0; r < reps; ++r) {
          run.append(unit);
        }
        out.insert(pos, run);
      }
    } break;
    case 5: {
      // Delete a random slice.
      if (out.size() > 1) {
        const size_t pos = rng.range(out.size());
        const size_t len = 1 + rng.range(std::min<size_t>(16, out.size() - pos));
        out.erase(pos, len);
      }
    } break;
    default:
      break;
    }
  }
}

} // namespace

// ============================================================================
// 1. All 5 Anti-DoS Resource Caps End-to-End Verification
// ============================================================================

TEST(AntiDosAndFuzzTest, XmlMaxDepthCapTruncatesCleanly) {
  std::forward_list<std::string> buf;

  // 500-level XML with max_depth = 32 via setMaxDepth() stops cleanly at depth 32.
  const std::string deep_500 = buildNestedXml(500);
  {
    Common::Ragel::Xml xml;
    xml.setMaxDepth(32);
    EXPECT_EQ(xml.maxDepth(), 32u);
    xml.init(deep_500, buf);
    EXPECT_TRUE(xml.isDepthLimitExceeded());
    EXPECT_EQ(xml.getTags().size(), 32u);
  }

  // Direct init(..., max_depth) overload also enforces cap.
  {
    Common::Ragel::Xml xml;
    xml.init(deep_500, buf, /*max_depth=*/16);
    EXPECT_TRUE(xml.isDepthLimitExceeded());
    EXPECT_EQ(xml.getTags().size(), 16u);
  }

  // Exact boundary: 32-level XML with cap 32 succeeds without triggering limit.
  const std::string exact_32 = buildNestedXml(32);
  {
    Common::Ragel::Xml xml;
    xml.init(exact_32, buf, /*max_depth=*/32);
    EXPECT_FALSE(xml.isDepthLimitExceeded());
    EXPECT_EQ(xml.getTags().size(), 32u);
  }

  // Default 0 = unlimited (backwards-compatible).
  {
    Common::Ragel::Xml xml;
    xml.init(deep_500, buf);
    EXPECT_FALSE(xml.isDepthLimitExceeded());
    EXPECT_EQ(xml.getTags().size(), 500u);
  }
}

TEST(AntiDosAndFuzzTest, MultiPartMaxPartsCapTruncatesCleanly) {
  const std::string ct = "multipart/form-data; boundary=----WgeTestBound";
  const std::string flood_200 = buildMultiPartBody(200, "----WgeTestBound");

  // 200-part multipart flood capped at 10 via setMaxParts().
  {
    Common::Ragel::MultiPart mp;
    mp.setMaxParts(10);
    EXPECT_EQ(mp.maxParts(), 10u);
    mp.init(ct, flood_200);
    EXPECT_TRUE(mp.isPartLimitExceeded());
    EXPECT_EQ(mp.getNameValueLinked().size(), 10u);
    EXPECT_EQ(mp.getNameValue().size(), 10u);
  }

  // Direct init(..., max_parts) parameter.
  {
    Common::Ragel::MultiPart mp;
    mp.init(ct, flood_200, /*max_file_count=*/0, /*max_parts=*/7);
    EXPECT_TRUE(mp.isPartLimitExceeded());
    EXPECT_EQ(mp.getNameValueLinked().size(), 7u);
  }

  // Exact boundary: 10-part body with max_parts = 10 succeeds cleanly.
  const std::string exact_10 = buildMultiPartBody(10, "----WgeTestBound");
  {
    Common::Ragel::MultiPart mp;
    mp.init(ct, exact_10, /*max_file_count=*/0, /*max_parts=*/10);
    EXPECT_FALSE(mp.isPartLimitExceeded());
    EXPECT_EQ(mp.getNameValueLinked().size(), 10u);
  }

  // Default 0 = unlimited.
  {
    Common::Ragel::MultiPart mp;
    mp.init(ct, flood_200);
    EXPECT_FALSE(mp.isPartLimitExceeded());
    EXPECT_EQ(mp.getNameValueLinked().size(), 200u);
  }
}

TEST(AntiDosAndFuzzTest, QueryParamMaxParamsCapTruncatesCleanly) {
  std::forward_list<std::string> buf;
  const std::string flood_5000 = buildQueryString(5000);

  // 5,000-param flood capped at 50 via setMaxParams().
  {
    Common::Ragel::QueryParam qp;
    qp.setMaxParams(50);
    EXPECT_EQ(qp.maxParams(), 50u);
    qp.init(flood_5000, buf);
    EXPECT_TRUE(qp.isParamLimitExceeded());
    EXPECT_EQ(qp.getLinked().size(), 50u);
    EXPECT_EQ(qp.get().size(), 50u);
  }

  // Direct init(..., max_params) overload.
  {
    Common::Ragel::QueryParam qp;
    qp.init(flood_5000, buf, /*max_params=*/25);
    EXPECT_TRUE(qp.isParamLimitExceeded());
    EXPECT_EQ(qp.getLinked().size(), 25u);
  }

  // Exact boundary: 50 params with cap 50 succeeds without triggering limit.
  const std::string exact_50 = buildQueryString(50);
  {
    Common::Ragel::QueryParam qp;
    qp.init(exact_50, buf, /*max_params=*/50);
    EXPECT_FALSE(qp.isParamLimitExceeded());
    EXPECT_EQ(qp.getLinked().size(), 50u);
  }

  // Default 0 = unlimited.
  {
    Common::Ragel::QueryParam qp;
    qp.init(flood_5000, buf);
    EXPECT_FALSE(qp.isParamLimitExceeded());
    EXPECT_EQ(qp.getLinked().size(), 5000u);
  }
}

TEST(AntiDosAndFuzzTest, TransformOutputBytesCapAndJsonDepthCap) {
  // 1. Transform output cap via EngineConfig::max_transform_output_bytes_.
  {
    Engine engine(spdlog::level::off);
    ASSERT_TRUE(engine.load("SecRuleEngine On").has_value());
    engine.init();

    // HexEncode doubles length: 1,000 bytes -> 2,000 bytes uncapped, 256 bytes when capped.
    const std::string payload(1000, 'A');
    std::unique_ptr<Transformation::TransformBase> hex =
        std::make_unique<Transformation::HexEncode>();
    Variable::Tx var("", std::string("p"), std::nullopt, false, false, "");

    // Default (0 = unlimited): full 2,000-byte output.
    {
      auto tx = engine.makeTransaction();
      Common::EvaluateElement in{std::string_view(payload), "", nullptr};
      Common::EvaluateElement out;
      ASSERT_TRUE(hex->evaluate(*tx, &var, in, out));
      ASSERT_TRUE(IS_STRING_VIEW_VARIANT(out.variant_));
      EXPECT_EQ(std::get<std::string_view>(out.variant_).size(), 2000u);
    }

    // Configure cap = 256 bytes: truncated cleanly to 256 bytes.
    const_cast<EngineConfig&>(engine.config()).max_transform_output_bytes_ = 256;
    {
      auto tx = engine.makeTransaction();
      Common::EvaluateElement in{std::string_view(payload), "", nullptr};
      Common::EvaluateElement out;
      ASSERT_TRUE(hex->evaluate(*tx, &var, in, out));
      ASSERT_TRUE(IS_STRING_VIEW_VARIANT(out.variant_));
      std::string expected_hex;
      expected_hex.reserve(256);
      for (int i = 0; i < 128; ++i) {
        expected_hex += "41";
      }
      EXPECT_EQ(std::get<std::string_view>(out.variant_), expected_hex);
    }
  }

  // 2. JSON depth cap via PropertyStore::loadFromJsonString(deep, 32).
  {
    std::string deep_json;
    deep_json.reserve(4096);
    for (int i = 0; i < 500; ++i) {
      deep_json += R"({"a":)";
    }
    deep_json += "1";
    for (int i = 0; i < 500; ++i) {
      deep_json += "}";
    }
    Common::PropertyStore store;
    EXPECT_FALSE(store.loadFromJsonString(deep_json, /*max_depth=*/32).has_value());
  }
}

// ============================================================================
// 2. EngineMetrics Concurrent 8-Thread Relaxed Atomic Stress Test
// ============================================================================

TEST(AntiDosAndFuzzTest, EngineMetricsConcurrent8Threads) {
  Common::EngineMetrics metrics;
  std::vector<std::thread> threads;

  for (int t = 0; t < 8; ++t) {
    threads.emplace_back([&]() {
      for (int i = 0; i < 1000; ++i) {
        Common::TransactionStats st;
        st.rules_evaluated = 12;
        st.rules_gated_skipped = 88;
        st.budget_tripped = (i % 10 == 0);
        metrics.recordTransaction(st, /*interrupted=*/(i % 4 == 0), /*anti_dos=*/(i % 20 == 0));
      }
    });
  }
  for (auto& th : threads) {
    th.join();
  }

  const auto snap = metrics.snapshot();
  EXPECT_EQ(snap.transactions_total, 8000u);
  EXPECT_EQ(snap.transactions_interrupted, 2000u);
  EXPECT_EQ(snap.budget_tripped, 800u);
  EXPECT_EQ(snap.anti_dos_triggered, 400u);
  EXPECT_EQ(snap.rules_evaluated, 96000u);
  EXPECT_EQ(snap.rules_gated_skipped, 704000u);

  metrics.reset();
  const auto zeroed = metrics.snapshot();
  EXPECT_EQ(zeroed.transactions_total, 0u);
  EXPECT_EQ(zeroed.rules_evaluated, 0u);
}

// ============================================================================
// 3. Deterministic 100,000-Iteration Structure-Aware Mutation Fuzzer
// ============================================================================

TEST(AntiDosAndFuzzTest, StructureAwareMutationFuzzer100k) {
  static constexpr std::array<std::string_view, 6> kXmlSeeds = {
      "<root a=\"1\" b='2'><child>hello &amp; world</child></root>",
      "<?xml version=\"1.0\"?><!DOCTYPE x [<!ENTITY a \"b\">]><x><![CDATA[a]b]]>tail</x>",
      "<a><b><c><d/>text</c></b></a>",
      "<t attr=\"unclosed><inner><![CDATA[abc",
      "<!-- comment --><self/>text",
      "<x></y></z>",
  };

  static constexpr std::array<std::string_view, 6> kJsonSeeds = {
      R"({"a":1,"b":"hello\n\"world\\","c":[true,false,null,1.5e-3]})",
      R"({"nested":{"k":"val\\","arr":[{"x":1},{"y":"\u003cscript\u003e"}]}})",
      R"([1,2,3,"a","b"])",
      R"({"broken": "unterminated)",
      R"({"esc":"\\\\\\\\\"","num":-123.45e+10})",
      R"({{{[[[]]]}}})",
  };

  static constexpr std::array<std::string_view, 5> kMpSeeds = {
      "--B\r\nContent-Disposition: form-data; name=\"a\"\r\n\r\nhello\r\n--B--",
      "--B\r\nContent-Disposition: form-data; name=\"f\"; filename=\"x.txt\"\r\nContent-Type: "
      "text/plain\r\n\r\nbody--not\r\n--B--",
      "--B\nContent-Disposition: form-data; name=k1\n\nv1\n--B\nContent-Disposition: form-data; "
      "name=k2\n\nv2\n--B--",
      "garbage--B\r\nBadHeader\r\n\r\nval",
      "--B\r\nContent-Disposition: form-data; name=\"p\"\r\n\r\n--Bextra\r\n--B--trailing",
  };

  static constexpr std::array<std::string_view, 5> kQuerySeeds = {
      "a=1&b=hello%20world&c=%u0041+x",
      "empty=&=val&&&k=%ZZ%2&x=1",
      "p1=1&p2=2&p3=3&p4=4&p5=5",
      "q=%252e%252e%252fetc%252fpasswd",
      "===&&&%%%+++",
  };

  static constexpr std::array<std::string_view, 5> kUriSeeds = {
      "/api/v1/users/123?a=1&b=2#frag",
      "http://example.com:8080/a/../b/./c.php?x=%20",
      "//double///slash?k=v&k2=v2",
      "/%2e%2e/%2e%2e/etc/passwd?file=../../boot.ini",
      "?only_query=1",
  };

  static constexpr std::array<std::string_view, 6> kTextSeeds = {
      "' UNION SELECT password FROM users--",
      "<img src=x onerror=alert(1)>",
      "; cat /etc/passwd | nc 10.0.0.1 4444",
      "..%252f..%252fetc%252fpasswd%00.png",
      "Please select an option from the drop-down menu where 1 + 1 = 2.",
      "&#x3c;script&#x3e;\\x61lert(1)\\u0028\\u0029</script>",
  };

  // Pre-configure an EndpointContract covering every strict FieldType for fuzzing.
  Common::EndpointContract contract(/*allow_unknown_fields=*/false, "/fuzz");
  contract.addField(Common::FieldContract{.name = "i64", .type = Common::FieldType::Int64});
  contract.addField(Common::FieldContract{.name = "u64", .type = Common::FieldType::UInt64});
  contract.addField(Common::FieldContract{.name = "uuid", .type = Common::FieldType::Uuid});
  contract.addField(Common::FieldContract{.name = "email", .type = Common::FieldType::Email});
  contract.addField(
      Common::FieldContract{.name = "iso", .type = Common::FieldType::Iso8601DateTime});
  contract.addField(Common::FieldContract{.name = "alnum", .type = Common::FieldType::AsciiAlnum});
  contract.addField(Common::FieldContract{.name = "hex", .type = Common::FieldType::Hex});
  contract.addField(Common::FieldContract{.name = "ip", .type = Common::FieldType::Ipv4});
  contract.addField(Common::FieldContract{.name = "en",
                                          .type = Common::FieldType::Enum,
                                          .enum_values = {"alpha", "beta", "gamma"}});
  contract.addField(Common::FieldContract{
      .name = "prompt", .type = Common::FieldType::CodeOrPrompt, .max_len = 256});
  static constexpr std::array<std::string_view, 11> kContractFields = {
      "i64", "u64", "uuid", "email", "iso", "alnum", "hex", "ip", "en", "prompt", "unknown_field",
  };

  const std::string mp_ct = "multipart/form-data; boundary=B";
  FastPrng rng(0x9E3779B97F4A7C15ULL);
  constexpr size_t kTotalIterations = 100000;

  // Reuse parser instances across iterations to also verify clean re-init without state bleed.
  Common::Ragel::Xml xml;
  Common::Ragel::Json json;
  Common::Ragel::MultiPart mp;
  Common::Ragel::QueryParam qp;
  Common::Ragel::UriParser uri_parser;

  const auto start_tp = std::chrono::steady_clock::now();
  std::string mutated;
  mutated.reserve(512);

  for (size_t iter = 0; iter < kTotalIterations; ++iter) {
    const size_t target = iter & 7u;
    switch (target) {
    case 0: {
      mutated.assign(kXmlSeeds[rng.range(kXmlSeeds.size())]);
      mutatePayload(rng, mutated);
      std::forward_list<std::string> buf;
      const size_t cap = (iter & 8u) ? 16u : 0u;
      xml.setMaxDepth(cap);
      xml.init(mutated, buf);
      (void)xml.getTags().size();
      (void)xml.getAttributes().size();
    } break;

    case 1: {
      mutated.assign(kJsonSeeds[rng.range(kJsonSeeds.size())]);
      mutatePayload(rng, mutated);
      std::forward_list<std::string> buf;
      json.clear();
      json.init(mutated, buf);
      (void)json.getKeyValuesLinked().size();

      // Also exercise streaming JSON parser on every 4th JSON iteration.
      if ((iter & 31u) == 1u) {
        auto state = Common::Ragel::Json::newStream();
        std::unordered_multimap<std::string_view, std::string_view> kv_map;
        std::list<Common::Ragel::KeyValuePair> kv_linked;
        const size_t split = mutated.size() / 2;
        (void)Common::Ragel::Json::parseStream(std::string_view(mutated).substr(0, split), kv_map,
                                               kv_linked, *state, false);
        // Clear chunk-1 views before chunk 2 since parseStream clears its internal escape buffer.
        kv_map.clear();
        kv_linked.clear();
        (void)Common::Ragel::Json::parseStream(std::string_view(mutated).substr(split), kv_map,
                                               kv_linked, *state, true);
      }
    } break;

    case 2: {
      mutated.assign(kMpSeeds[rng.range(kMpSeeds.size())]);
      mutatePayload(rng, mutated);
      const size_t cap = (iter & 8u) ? 8u : 0u;
      mp.setMaxParts(cap);
      mp.init(mp_ct, mutated, /*max_file_count=*/4);
      if (cap > 0) {
        EXPECT_LE(mp.getNameValueLinked().size() + mp.getNameFileNameLinked().size(), cap);
      }
    } break;

    case 3: {
      mutated.assign(kQuerySeeds[rng.range(kQuerySeeds.size())]);
      mutatePayload(rng, mutated);
      std::forward_list<std::string> buf;
      const size_t cap = (iter & 8u) ? 16u : 0u;
      qp.setMaxParams(cap);
      qp.init(mutated, buf);
      if (cap > 0) {
        EXPECT_LE(qp.getLinked().size(), cap);
      }
    } break;

    case 4: {
      mutated.assign(kUriSeeds[rng.range(kUriSeeds.size())]);
      mutatePayload(rng, mutated);
      Transaction::RequestLineInfo req_line;
      std::forward_list<std::string> buf;
      uri_parser.init(mutated, req_line, buf);
      (void)req_line.uri_.size();
    } break;

    case 5: {
      mutated.assign(kTextSeeds[rng.range(kTextSeeds.size())]);
      mutatePayload(rng, mutated);
      Common::CanonicalizeConfig ccfg;
      ccfg.max_depth = 3;
      ccfg.max_output_bytes = 512;
      auto canon = Common::AutoCanonicalize::canonicalize(mutated, ccfg);
      EXPECT_LE(canon.view().size(), 512u);
    } break;

    case 6: {
      mutated.assign(kTextSeeds[rng.range(kTextSeeds.size())]);
      mutatePayload(rng, mutated);
      auto res = Common::SemanticScorer::score(mutated);
      EXPECT_LE(res.max_score, 100u);
    } break;

    case 7: {
      mutated.assign(kTextSeeds[rng.range(kTextSeeds.size())]);
      mutatePayload(rng, mutated);
      const std::string_view fname = kContractFields[rng.range(kContractFields.size())];
      auto vres = contract.validateField(fname, mutated);
      (void)vres.verdict;
    } break;

    default:
      break;
    }
  }

  const auto elapsed_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                              std::chrono::steady_clock::now() - start_tp)
                              .count();
  std::cout << "[FUZZ_METRICS] iterations=" << kTotalIterations << " elapsed_ms=" << elapsed_ms
            << " status=PASS" << std::endl;
}

TEST(AntiDosAndFuzzTest, TransactionAntiDosWiringAndEngineMetricsIntegration) {
  const std::string directive = R"SECLANG(
      SecRuleEngine On
      SecRequestBodyAccess On
      SecRule ARGS:block "@streq 1" "id:8801,phase:1,deny,status:403,nolog,t:none"
      SecRule REQUEST_HEADERS:Content-Type "@beginsWith application/xml" "id:8802,phase:1,pass,nolog,t:none,t:lowercase,ctl:requestBodyProcessor=XML"
      SecRule ARGS "@contains never_seen_marker" "id:8803,phase:2,pass,nolog,t:none"
  )SECLANG";

  Engine engine(spdlog::level::off);
  ASSERT_TRUE(engine.load(directive).has_value());
  engine.init();

  auto& cfg = const_cast<EngineConfig&>(engine.config());
  cfg.max_query_params_ = 12;
  cfg.max_multipart_parts_ = 4;
  cfg.max_xml_depth_ = 8;
  engine.setMetricsEnabled(true);

  // 1) Query flood capped via EngineConfig::max_query_params_ and recorded in EngineMetrics.
  {
    const std::string flood_uri = "/search?" + buildQueryString(100);
    auto tx = engine.makeTransaction();
    tx->processUri(flood_uri, "GET", "1.1");
    EXPECT_TRUE(tx->processRequestHeaders(nullptr, nullptr, 0));
    EXPECT_TRUE(tx->processRequestBody(""));
    EXPECT_TRUE(tx->isAntiDosTriggered());
    EXPECT_EQ(tx->getRequestLineInfo().query_params_.getLinked().size(), 12u);
  }

  // 2) Multipart flood capped via EngineConfig::max_multipart_parts_.
  {
    const std::string ct = "multipart/form-data; boundary=----WgeWire";
    const std::string mp_body = buildMultiPartBody(25, "----WgeWire");
    auto find_fn = [&ct](const std::string& key) -> std::vector<std::string_view> {
      if (key == "content-type") {
        return {ct};
      }
      return {};
    };
    auto tx = engine.makeTransaction();
    tx->processUri("/upload", "POST", "1.1");
    EXPECT_TRUE(tx->processRequestHeaders(find_fn, nullptr, 1));
    EXPECT_TRUE(tx->processRequestBody(mp_body));
    EXPECT_TRUE(tx->isAntiDosTriggered());
    EXPECT_EQ(tx->getBodyMultiPart().getNameValueLinked().size(), 4u);
  }

  // 3) Blocked request + reset() lifecycle records interrupted transaction cleanly and clears flag.
  {
    auto tx = engine.makeTransaction();
    tx->processUri("/deny?block=1", "GET", "1.1");
    EXPECT_FALSE(tx->processRequestHeaders(nullptr, nullptr, 0));
    EXPECT_TRUE(tx->isInterrupted());
    tx->reset();
    EXPECT_FALSE(tx->isInterrupted());
    EXPECT_FALSE(tx->isAntiDosTriggered());
    // Idle transaction destroyed without activity must not double-count.
  }

  const auto snap = engine.metrics().snapshot();
  EXPECT_EQ(snap.transactions_total, 3u);
  EXPECT_EQ(snap.transactions_interrupted, 1u);
  EXPECT_EQ(snap.anti_dos_triggered, 2u);
  EXPECT_GT(snap.rules_evaluated + snap.rules_gated_skipped, 0u);
}

} // namespace Integration
} // namespace Wge
