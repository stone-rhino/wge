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
#include <algorithm>
#include <cstdint>
#include <forward_list>
#include <list>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <gtest/gtest.h>

#include "antlr4/parser.h"
#include "common/ragel/json.h"
#include "common/ragel/multi_part.h"
#include "common/ragel/xml.h"
#include "engine.h"
#include "operator/detect_sqli.h"
#include "operator/detect_xss.h"
#include "operator/ip_match.h"
#include "operator/validate_byte_range.h"
#include "operator/validate_url_encoding.h"
#include "transformation/transform_include.h"
#include "variable/args.h"
#include "variable/ptree.h"
#include "variable/ref.h"
#include "variable/rule.h"
#include "variable/tx.h"

namespace Wge {
namespace DeepAuditTest {

namespace {

template <class TransformT>
std::string runStreamTransform(std::string_view input, size_t step) {
  const TransformT transform;
  auto state = transform.newStream();
  std::string output;
  if (input.empty()) {
    auto res = transform.evaluateStream(input, output, *state, true);
    EXPECT_NE(res, Transformation::StreamResult::INVALID_INPUT);
    return output;
  }
  for (size_t pos = 0; pos < input.size();) {
    size_t chunk = std::min(step, input.size() - pos);
    bool is_end = (pos + chunk >= input.size());
    auto res = transform.evaluateStream(input.substr(pos, chunk), output, *state, is_end);
    EXPECT_NE(res, Transformation::StreamResult::INVALID_INPUT);
    pos += chunk;
  }
  return output;
}

} // namespace

// ============================================================================
// Group 1: Ragel Parsers (XML, MultiPart, JSON)
// ============================================================================

TEST(DeepAuditRagelTest, XmlMalformedAndBypassEdgeCases) {
  // Unmatched closing tag must not pop an empty tag stack (previously UB/crash).
  {
    std::forward_list<std::string> buf;
    Common::Ragel::Xml xml;
    xml.init("</unmatched>", buf);
    EXPECT_TRUE(xml.getTags().empty());
  }

  // CDATA outside any root tag must not dereference empty tag stack.
  {
    std::forward_list<std::string> buf;
    Common::Ragel::Xml xml;
    xml.init("<![CDATA[orphan]]>", buf);
    EXPECT_TRUE(xml.getTags().empty());
  }

  // Single ']' and ']]' inside CDATA must not abort parsing (WAF bypass regression).
  {
    std::forward_list<std::string> buf;
    Common::Ragel::Xml xml;
    xml.init("<root><![CDATA[a]b]]c]]></root>", buf);
    ASSERT_EQ(xml.getTags().size(), 1u);
    EXPECT_EQ(xml.getTags()[0].first, "root");
    EXPECT_EQ(xml.getTags()[0].second, "a]b]]c");
    EXPECT_EQ(xml.getTagValuesStr(), "a]b]]c");
  }

  // Text after self-closing tag, comment, or PI inside parent tag must be extracted.
  {
    std::forward_list<std::string> buf;
    Common::Ragel::Xml xml;
    xml.init("<root><self/>UNION<!--comment-->SELECT<?pi x?>FROM</root>", buf);
    ASSERT_EQ(xml.getTags().size(), 2u);
    EXPECT_EQ(xml.getTags()[0].first, "root");
    EXPECT_EQ(xml.getTags()[0].second, "UNIONSELECTFROM");
    EXPECT_EQ(xml.getTagValuesStr(), "UNIONSELECTFROM");
  }

  // Mismatched inner quotes inside attribute values must not abort subsequent attributes.
  {
    std::forward_list<std::string> buf;
    Common::Ragel::Xml xml;
    xml.init(R"(<tag a="it's" b='say "hi"' c="payload"/>)", buf);
    ASSERT_EQ(xml.getAttributes().size(), 3u);
    EXPECT_EQ(xml.getAttributes()[0].first, "a");
    EXPECT_EQ(xml.getAttributes()[0].second, "it's");
    EXPECT_EQ(xml.getAttributes()[1].first, "b");
    EXPECT_EQ(xml.getAttributes()[1].second, R"(say "hi")");
    EXPECT_EQ(xml.getAttributes()[2].first, "c");
    EXPECT_EQ(xml.getAttributes()[2].second, "payload");
  }
}

TEST(DeepAuditRagelTest, MultiPartDoubleDashBodyAndNonAsciiHeader) {
  Common::Ragel::MultiPart mp;
  const std::string body =
      "--bound123\r\n"
      "Content-Disposition: form-data; name=\"field1\"\r\n"
      "X-\xC3\xA9-Header: val\r\n"
      "\r\n"
      "prefix\r\n"
      "--not-a-boundary\r\n"
      "UNION SELECT password FROM users\r\n"
      "--bound123--";

  mp.init("multipart/form-data; boundary=bound123", body, 10);
  EXPECT_FALSE(mp.getError().get(MultipartStrictError::ErrorType::MultipartStrictError));
  const auto& kv = mp.getNameValue();
  auto it = kv.find("field1");
  ASSERT_NE(it, kv.end());
  EXPECT_NE(it->second.find("--not-a-boundary"), std::string_view::npos);
  EXPECT_NE(it->second.find("UNION SELECT password FROM users"), std::string_view::npos);
}

TEST(DeepAuditRagelTest, JsonEscapedBackslashScientificAndStreamError) {
  // Escaped backslash immediately before closing quote must terminate the string properly.
  {
    const std::string_view input = R"({"a": "\\", "b": "evil_payload"})";
    std::forward_list<std::string> buf;
    Common::Ragel::Json json;
    json.init(input, buf);
    const auto& kv = json.getKeyValues();
    ASSERT_EQ(kv.size(), 2u);
    ASSERT_NE(kv.find("a"), kv.end());
    EXPECT_EQ(kv.find("a")->second, "\\");
    ASSERT_NE(kv.find("b"), kv.end());
    EXPECT_EQ(kv.find("b")->second, "evil_payload");

    // Verify streaming mode across small chunk sizes too.
    for (size_t step : {size_t{1}, size_t{2}, size_t{5}, input.size()}) {
      auto state = Common::Ragel::Json::newStream();
      std::unordered_map<uint32_t, std::pair<std::string, std::string>> by_index;
      for (size_t pos = 0; pos < input.size();) {
        size_t chunk = std::min(step, input.size() - pos);
        std::unordered_multimap<std::string_view, std::string_view> kv_map;
        std::list<Common::Ragel::KeyValuePair> kv_linked;
        auto res = Common::Ragel::Json::parseStream(input.substr(pos, chunk), kv_map, kv_linked,
                                                    *state, pos + chunk >= input.size());
        EXPECT_NE(res, Transformation::StreamResult::INVALID_INPUT);
        for (const auto& pair : kv_linked) {
          auto& entry = by_index[pair.index_];
          entry.first.append(pair.key_);
          entry.second.append(pair.value_);
        }
        pos += chunk;
      }
      std::unordered_map<std::string, std::string> collected;
      for (const auto& [idx, entry] : by_index) {
        collected[entry.first] = entry.second;
      }
      EXPECT_EQ(collected["a"], "\\");
      EXPECT_EQ(collected["b"], "evil_payload");
    }
  }

  // Scientific notation numbers must not abort parsing of subsequent keys.
  {
    const std::string_view input = R"({"n1": 1e5, "n2": -2.5E-3, "after": "attack"})";
    std::forward_list<std::string> buf;
    Common::Ragel::Json json;
    json.init(input, buf);
    const auto& kv = json.getKeyValues();
    ASSERT_NE(kv.find("n1"), kv.end());
    EXPECT_EQ(kv.find("n1")->second, "");
    ASSERT_NE(kv.find("n2"), kv.end());
    EXPECT_EQ(kv.find("n2")->second, "");
    ASSERT_NE(kv.find("after"), kv.end());
    EXPECT_EQ(kv.find("after")->second, "attack");

    auto state = Common::Ragel::Json::newStream();
    std::unordered_map<uint32_t, std::pair<std::string, std::string>> by_index;
    for (size_t pos = 0; pos < input.size(); pos += 3) {
      size_t chunk = std::min<size_t>(3, input.size() - pos);
      std::unordered_multimap<std::string_view, std::string_view> kv_map;
      std::list<Common::Ragel::KeyValuePair> kv_linked;
      auto res = Common::Ragel::Json::parseStream(input.substr(pos, chunk), kv_map, kv_linked,
                                                  *state, pos + chunk >= input.size());
      EXPECT_NE(res, Transformation::StreamResult::INVALID_INPUT);
      for (const auto& pair : kv_linked) {
        auto& entry = by_index[pair.index_];
        entry.first.append(pair.key_);
        entry.second.append(pair.value_);
      }
    }
    std::unordered_map<std::string, std::string> collected;
    for (const auto& [idx, entry] : by_index) {
      collected[entry.first] = entry.second;
    }
    EXPECT_EQ(collected["n1"], "");
    EXPECT_EQ(collected["n2"], "");
    EXPECT_EQ(collected["after"], "attack");
  }

  // Invalid JSON in streaming mode must report INVALID_INPUT.
  {
    const std::string_view bad_input = R"({invalid})";
    auto state = Common::Ragel::Json::newStream();
    std::unordered_multimap<std::string_view, std::string_view> kv_map;
    std::list<Common::Ragel::KeyValuePair> kv_linked;
    auto res = Common::Ragel::Json::parseStream(bad_input, kv_map, kv_linked, *state, true);
    EXPECT_EQ(res, Transformation::StreamResult::INVALID_INPUT);
  }
}

// ============================================================================
// Group 2: Transformations (UB, Leak, and Bypass Fixes)
// ============================================================================

TEST(DeepAuditTransformTest, HexEncodeHighBitBytes) {
  const Transformation::HexEncode hex_encode;
  const std::string input("\x80\xff\xc3\xa9", 4);
  std::string out;
  EXPECT_TRUE(hex_encode.evaluate(input, out));
  EXPECT_EQ(out, "80ffc3a9");
}

TEST(DeepAuditTransformTest, TrimLengthSha1StreamSafety) {
  // Trim::newStream previously had placement-new UB and memory leak under ASan/LSan.
  for (size_t step : {size_t{1}, size_t{2}, size_t{5}, size_t{20}}) {
    EXPECT_EQ(runStreamTransform<Transformation::Trim>("  \t hello world \r\n ", step),
              "hello world");
    EXPECT_EQ(runStreamTransform<Transformation::Length>("abcdef", step), "6");
  }

  // Sha1 stream mode matches block mode without UB/leak.
  const Transformation::Sha1 sha1;
  std::string block_out;
  EXPECT_TRUE(sha1.evaluate("hello world", block_out));
  EXPECT_EQ(runStreamTransform<Transformation::Sha1>("hello world", 3), block_out);
}

TEST(DeepAuditTransformTest, CssDecodeFullWidthSixDigitEscape) {
  const Transformation::CssDecode css_decode;
  // U+FF21 (FULLWIDTH LATIN CAPITAL LETTER A) -> 'A' (0x41)
  std::string out;
  EXPECT_TRUE(css_decode.evaluate(R"(\00ff21)", out));
  EXPECT_EQ(out, "A");

  for (size_t step : {size_t{1}, size_t{2}, size_t{4}, size_t{10}}) {
    EXPECT_EQ(runStreamTransform<Transformation::CssDecode>(R"(\00ff21)", step), "A");
  }
}

TEST(DeepAuditTransformTest, HtmlEntityDecodeOversizedAndSingleDigitStream) {
  const Transformation::HtmlEntityDecode decode;
  // Valid entity followed by oversized numeric entity must preserve the oversized literal text.
  std::string out;
  EXPECT_TRUE(decode.evaluate("&lt;&#12345678;tail", out));
  EXPECT_EQ(out, "<&#12345678;tail");

  // Single-digit decimal and hex entities in streaming mode.
  for (size_t step : {size_t{1}, size_t{2}, size_t{4}, size_t{10}}) {
    EXPECT_EQ(runStreamTransform<Transformation::HtmlEntityDecode>("a&#9;b&#x9;c", step),
              "a\tb\tc");
  }
}

TEST(DeepAuditTransformTest, NormalizePathTraversalAndUnderflow) {
  const Transformation::NormalizePath norm;
  auto eval = [&](std::string_view in) -> std::string {
    std::string out;
    bool changed = norm.evaluate(in, out);
    return changed ? out : std::string(in);
  };

  EXPECT_EQ(eval("../a/../../b"), "../../b");
  EXPECT_EQ(eval("/.."), "/");
  EXPECT_EQ(eval("/../.."), "/");
  EXPECT_EQ(eval("a/../../b"), "../b");
  EXPECT_EQ(eval("a/b/../../c"), "c");
}

TEST(DeepAuditTransformTest, Utf8ToUnicodeInvalidByteDoesNotBypassSubsequentUtf8) {
  const Transformation::Utf8ToUnicode u2u;
  // Invalid leading 0xFF byte followed by valid UTF-8 U+4E2D ('中', \xe4\xb8\xad).
  const std::string input("\xff\xe4\xb8\xad", 4);
  std::string out;
  EXPECT_TRUE(u2u.evaluate(input, out));
  EXPECT_NE(out.find("%u4e2d"), std::string::npos);
}

TEST(DeepAuditTransformTest, HexDecodeAndBase64DecodeStreamEdgeCases) {
  // Single non-hex / short hex input in stream mode must not crash on empty result.back().
  EXPECT_EQ(runStreamTransform<Transformation::HexDecode>("41", 1), "A");
  EXPECT_EQ(runStreamTransform<Transformation::HexDecode>("z", 1), "");

  // Base64Decode with trailing padding followed by extra chunk must not emit extra bytes.
  EXPECT_EQ(runStreamTransform<Transformation::Base64Decode>("YWJj=extra", 2), "abc");
  // High-bit byte in Base64Decode must not cause negative array index UB.
  const std::string b64_high = std::string("YWJj") + std::string("\xff\x80", 2);
  EXPECT_EQ(runStreamTransform<Transformation::Base64Decode>(b64_high, 2), "abc");
}

// ============================================================================
// Group 3: Operators
// ============================================================================

TEST(DeepAuditOperatorTest, IpMatchSafetyAndMaskEdgeCases) {
  Engine engine(spdlog::level::off);
  engine.init();
  auto tx = engine.makeTransaction();

  auto match = [&](const std::string& pattern, std::string_view subject) {
    Operator::IpMatch op(std::string(pattern), false, "");
    Operator::OperatorBase::Results results;
    op.evaluate(*tx, Common::Variant(subject), results);
    return !results.empty() && results.front().matched_;
  };

  // IPv4 /0 (previously shift-by-32 UB) matches any valid IPv4, rejects invalid IPv4.
  EXPECT_TRUE(match("192.168.1.0/0", "10.0.0.1"));
  EXPECT_FALSE(match("192.168.1.0/0", "not-an-ip"));

  // IPv4 /32 exact match.
  EXPECT_TRUE(match("192.168.1.10/32", "192.168.1.10"));
  EXPECT_FALSE(match("192.168.1.10/32", "192.168.1.11"));

  // Invalid configured IP with CIDR must never match anything.
  EXPECT_FALSE(match("invalid-ip/24", "192.168.1.1"));
  EXPECT_FALSE(match("invalid-ip/0", "192.168.1.1"));

  // Negative mask clamped safely to 0 without UB.
  EXPECT_TRUE(match("192.168.1.0/-5", "1.2.3.4"));

  // IPv6 CIDR (previously passed &ipv6_ instead of ipv6_->data() to inet_pton!).
  EXPECT_TRUE(match("2001:db8:85a3:8d3:1319:8a2e:370:0/24",
                    "2001:db8:85a3:8d3:1319:8a2e:370:7348"));
  EXPECT_FALSE(match("2001:db8:85a3:8d3:1319:8a2e:370:0/24", "not-an-ipv6"));
  EXPECT_TRUE(match("2001:db8::/64", "2001:db8::1"));
  EXPECT_TRUE(match("2001:db8::1/0", "2001:db8::1"));
  EXPECT_FALSE(match("2001:db8::1/0", "2001:db8::2"));
  EXPECT_TRUE(match("2001:db8::/128", "fe80::1"));
}

TEST(DeepAuditOperatorTest, ValidateUrlEncodingHighBitBytes) {
  Engine engine(spdlog::level::off);
  engine.init();
  auto tx = engine.makeTransaction();

  Operator::ValidateUrlEncoding op("", false, "");
  const std::string bad_utf8("%\x80\xff", 3);
  Operator::OperatorBase::Results results;
  op.evaluate(*tx, Common::Variant(std::string_view(bad_utf8)), results);
  ASSERT_FALSE(results.empty());
  EXPECT_TRUE(results.front().matched_);
}

TEST(DeepAuditOperatorTest, ValidateByteRangeDoesNotWhitelistNulOnMalformedTokens) {
  Engine engine(spdlog::level::off);
  engine.init();
  auto tx = engine.makeTransaction();

  // Trailing comma, empty token, and malformed token must NOT whitelist byte 0x00.
  Operator::ValidateByteRange op("65-90, ,invalid,", false, "");
  const std::string nul_input("A\0B", 3);
  Operator::OperatorBase::Results results;
  op.evaluate(*tx, Common::Variant(std::string_view(nul_input)), results);
  ASSERT_FALSE(results.empty());
  EXPECT_TRUE(results.front().matched_);

  results.clear();
  op.evaluate(*tx, Common::Variant(std::string_view("ABC")), results);
  ASSERT_FALSE(results.empty());
  EXPECT_FALSE(results.front().matched_);
}

TEST(DeepAuditOperatorTest, DetectSqliAndXssDefaultEmptyStringView) {
  Engine engine(spdlog::level::off);
  engine.init();
  auto tx = engine.makeTransaction();

  // Default-constructed string_view has data() == nullptr.
  std::string_view empty_sv;
  ASSERT_EQ(empty_sv.data(), nullptr);

  Operator::DetectSqli sqli("", false, "");
  Operator::OperatorBase::Results results;
  sqli.evaluate(*tx, Common::Variant(empty_sv), results);
  ASSERT_FALSE(results.empty());
  EXPECT_FALSE(results.front().matched_);

  Operator::DetectXSS xss("", false, "");
  results.clear();
  xss.evaluate(*tx, Common::Variant(empty_sv), results);
  ASSERT_FALSE(results.empty());
  EXPECT_FALSE(results.front().matched_);
}

// ============================================================================
// Group 4: Parser, Visitor, Macros, Actions, and Variables
// ============================================================================

TEST(DeepAuditParserTest, IncludeMissingFileReturnsErrorAndParserRecovers) {
  Engine main_thread_init(spdlog::level::off);
  Antlr4::Parser parser;
  auto res = parser.load("Include /nonexistent/wge_deep_audit_missing_file.conf");
  EXPECT_FALSE(res.has_value());

  // Parser must remain usable after a failed load() call.
  auto res2 = parser.load(R"(SecRule ARGS "@streq ok" "id:1001,phase:1,pass")");
  ASSERT_TRUE(res2.has_value()) << res2.error();
  EXPECT_NE(parser.findRuleById(1001), nullptr);
}

TEST(DeepAuditParserTest, UpdateActionMsgDoesNotCorruptOtherRulesMsgIndex) {
  Engine main_thread_init(spdlog::level::off);
  Antlr4::Parser parser;
  const std::string directives = R"(
    SecRule ARGS "@streq a" "id:101,phase:1,pass,msg:'msg_one'"
    SecRule ARGS "@streq b" "id:102,phase:1,pass,msg:'msg_two'"
    SecRuleUpdateActionById 101 "msg:'msg_one_updated'"
  )";
  auto res = parser.load(directives);
  ASSERT_TRUE(res.has_value()) << res.error();

  EXPECT_TRUE(parser.findRuleByMsg("msg_one").empty());
  auto updated = parser.findRuleByMsg("msg_one_updated");
  ASSERT_EQ(updated.size(), 1u);
  EXPECT_EQ((*updated.begin())->id(), 101u);

  auto second = parser.findRuleByMsg("msg_two");
  ASSERT_EQ(second.size(), 1u);
  EXPECT_EQ((*second.begin())->id(), 102u);
}

TEST(DeepAuditCoreTest, MultiMacroPreventsSecondOrderExpansion) {
  const std::string directive = R"(
    SecRuleEngine On
    SecRule ARGS:a "@rx ." "id:1,phase:1,pass,setvar:tx.secret=TOPSECRET,setvar:'tx.out=%{ARGS.a}_%{tx.secret}'"
  )";
  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  auto tx = engine.makeTransaction();
  // Attacker supplies "%{tx.secret}" in ARGS:a; MultiMacro must NOT re-expand it.
  tx->processUri("/test?a=%25%7Btx.secret%7D", "GET", "1.1");
  tx->processRequestHeaders(nullptr, nullptr, 0);

  const auto& out_var = tx->getVariable("", "out");
  ASSERT_TRUE(IS_STRING_VIEW_VARIANT(out_var));
  EXPECT_EQ(std::get<std::string_view>(out_var), "%{tx.secret}_TOPSECRET");
}

TEST(DeepAuditCoreTest, SetVarEmptyMacroAndRequestHeadersMacroSubName) {
  const std::string directive = R"(
    SecRuleEngine On
    SecRule REQUEST_URI "@rx ." \
      "id:1,phase:1,pass,setvar:tx.%{ARGS.missing_key}=1,setvar:tx.val=%{ARGS.missing_val},setvar:tx.hdr=x-custom"
    SecRule REQUEST_HEADERS_NAMES:%{tx.hdr} "@streq x-custom" \
      "id:2,phase:1,pass,setvar:tx.hdr_matched=1"
  )";
  Engine engine(spdlog::level::off);
  auto res = engine.load(directive);
  ASSERT_TRUE(res.has_value()) << res.error();
  engine.init();

  auto tx = engine.makeTransaction();
  tx->processUri("/test", "GET", "1.1");

  std::unordered_map<std::string, std::string> headers = {{"x-custom", "val123"}};
  HeaderFind find_fn = [&](const std::string& key) -> std::vector<std::string_view> {
    auto it = headers.find(key);
    if (it == headers.end()) {
      return {};
    }
    return {it->second};
  };
  HeaderTraversal trav_fn = [&](HeaderTraversalCallback cb) {
    for (const auto& [k, v] : headers) {
      if (!cb(k, v)) {
        break;
      }
    }
  };
  tx->processRequestHeaders(find_fn, trav_fn, headers.size());
  EXPECT_TRUE(tx->hasVariable("", "hdr_matched"));
}

TEST(DeepAuditVariableTest, PTreeCollectionRefRuleTxSafetyEdgeCases) {
  // PTree::initPaths on malformed short bracket/brace tokens must not read OOB.
  {
    std::vector<Variable::PTree::Path> paths;
    Variable::PTree::initPaths("].&].}.&}.a[].b{&}.c", paths);
    ASSERT_EQ(paths.size(), 7u);
    EXPECT_EQ(paths[0].name_, "]");
    EXPECT_EQ(paths[1].name_, "&]");
    EXPECT_EQ(paths[2].name_, "}");
    EXPECT_EQ(paths[3].name_, "&}");
    EXPECT_EQ(paths[4].name_, "a");
    EXPECT_EQ(paths[4].type_, Variable::PTree::Path::Type::Array);
    EXPECT_EQ(paths[4].flag_, Variable::PTree::Path::Flag::Or);
    EXPECT_EQ(paths[5].name_, "b");
    EXPECT_EQ(paths[5].type_, Variable::PTree::Path::Type::Map);
    EXPECT_EQ(paths[5].flag_, Variable::PTree::Path::Flag::And);
    EXPECT_EQ(paths[6].name_, "c");
    EXPECT_EQ(paths[6].type_, Variable::PTree::Path::Type::Value);
  }

  // CollectionBase::addExceptVariable on "", "/", "@" must not underflow size() - 2.
  {
    Variable::Args args("", false, false, "");
    args.addExceptVariable("");
    args.addExceptVariable("/");
    args.addExceptVariable("@");
    args.addExceptVariable("//");
    args.addExceptVariable("@@");
  }

  Engine engine(spdlog::level::off);
  engine.init();
  auto tx = engine.makeTransaction();

  // Variable::Ref with unset reference and parent traversal must return nullptr without crashing.
  {
    Variable::Ref ref(Variable::Ref::RefType::MatchedVPTree, "unset_key", "../../", false, false,
                      "");
    EXPECT_EQ(ref.getMatchedPTree(*tx), nullptr);
  }

  // Variable::Rule with no current rule or unknown sub_name must not crash or throw.
  {
    Variable::Rule rule_id("id", false, false, "");
    Common::EvaluateResults res;
    rule_id.evaluate(*tx, res);
    EXPECT_TRUE(res.empty());

    Variable::Rule rule_unknown("unknown_field", false, false, "");
    rule_unknown.evaluate(*tx, res);
    EXPECT_TRUE(res.empty());
  }

  // Variable::Tx with huge digit string and high-bit chars must not cause UB.
  {
    Variable::Tx tx_huge("", "999999999999999999999999999999", std::nullopt, false, false, "");
    Common::EvaluateResults res;
    tx_huge.evaluate(*tx, res);
    EXPECT_EQ(res.size(), 1u);

    Variable::Tx tx_non_ascii("", std::string("\x80\xff", 2), std::nullopt, false, false, "");
    res.clear();
    tx_non_ascii.evaluate(*tx, res);
    EXPECT_EQ(res.size(), 1u);
  }
}

} // namespace DeepAuditTest
} // namespace Wge
