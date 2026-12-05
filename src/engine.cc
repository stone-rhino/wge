/**
 * Copyright (c) 2024-2025 Stone Rhino and contributors.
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
#include "engine.h"

#include <algorithm>
#include <cstdlib>
#include <limits>

#include "action/ctl.h"
#include "antlr4/parser.h"
#include "common/assert.h"
#include "common/log.h"
#include "common/string.h"
#include "operator/begins_with.h"
#include "operator/contains.h"
#include "operator/detect_sqli.h"
#include "operator/detect_xss.h"
#include "operator/ends_with.h"
#include "operator/eq.h"
#include "operator/ge.h"
#include "operator/gt.h"
#include "operator/le.h"
#include "operator/lt.h"
#include "operator/pm.h"
#include "operator/pm_from_file.h"
#include "operator/rx.h"
#include "operator/streq.h"
#include "operator/within.h"
#include "variable/collection_base.h"
#include "variable/tx.h"

std::thread::id main_thread_id;

namespace Wge {
Engine::Engine(spdlog::level::level_enum level, const std::string& log_file)
    : parser_(std::make_unique<Antlr4::Parser>()) {
  // We assume that it can only be constructed in the main thread
  main_thread_id = std::this_thread::get_id();

  // Initialize the log
  Common::Log::init(level, log_file);

  // Initialize the random seed
  ::srand(::time(nullptr));
}

Engine::~Engine() = default;

std::expected<bool, std::string> Engine::loadFromFile(const std::string& file_path) {
  // An efficient and rational design should not call this method in the worker thread.
  // This assert check that this method can only be called in the main thread
  ASSERT_IS_MAIN_THREAD();

  return parser_->loadFromFile(file_path);
}

std::expected<bool, std::string> Engine::load(const std::string& directive) {
  // An efficient and rational design should not call this method in the worker thread.
  // This assert check that this method can only be called in the main thread
  ASSERT_IS_MAIN_THREAD();

  return parser_->load(directive);
}

std::expected<bool, std::string> Engine::updatePropertyStore(const std::string& json_string) {
  std::shared_ptr<Common::PropertyStore> new_property_store =
      std::make_shared<Common::PropertyStore>();
  const size_t max_depth = config().max_json_depth_ > 0
                               ? config().max_json_depth_
                               : Common::PropertyStore::kDefaultMaxJsonDepth;
  auto result = new_property_store->loadFromJsonString(json_string, max_depth);
  if (!result.has_value()) {
    return std::unexpected<std::string>(result.error());
  }

  property_store_.store(std::move(new_property_store), std::memory_order_release);
  has_property_store_.store(true, std::memory_order_release);
  return true;
}

void Engine::init() {
  // An efficient and rational design should not call this method in the worker thread.
  // This assert check that this method can only be called in the main thread
  ASSERT_IS_MAIN_THREAD();

  initRules();

  default_tx_var_size_ = 0;
  has_extra_tx_namespaces_ = false;
  for (const auto& [ns, sz] : parser_->getTxVariableIndexSize()) {
    if (ns.empty()) {
      default_tx_var_size_ = sz;
    } else {
      has_extra_tx_namespaces_ = true;
    }
  }

  // Apply configured PersistentStorage limits if specified in EngineConfig
  const auto& eng_cfg = parser_->engineConfig();
  if (eng_cfg.persistent_storage_max_collections_per_type_ > 0 ||
      eng_cfg.persistent_storage_max_entries_per_collection_ > 0 ||
      eng_cfg.persistent_storage_collection_ttl_.count() > 0 ||
      eng_cfg.persistent_storage_default_entry_ttl_.count() > 0) {
    PersistentStorage::Storage::Config storage_cfg;
    storage_cfg.max_collections_per_type = eng_cfg.persistent_storage_max_collections_per_type_;
    storage_cfg.max_entries_per_collection = eng_cfg.persistent_storage_max_entries_per_collection_;
    storage_cfg.collection_ttl = eng_cfg.persistent_storage_collection_ttl_;
    storage_cfg.default_entry_ttl = eng_cfg.persistent_storage_default_entry_ttl_;
    storage_.setConfig(storage_cfg);
  }

  is_init_ = true;
}

const Rule* Engine::defaultActions(RulePhaseType phase) const {
  assert(phase >= 1 && phase <= PHASE_TOTAL);
  auto& default_action_rule = parser_->defaultActions()[phase - 1];
  return default_action_rule.has_value() ? &default_action_rule.value() : nullptr;
}

const std::vector<Rule>& Engine::rules(RulePhaseType phase) const {
  assert(phase >= 1 && phase <= PHASE_TOTAL);
  return parser_->rules()[phase - 1];
}

TransactionPtr Engine::makeTransaction() const {
  assert(is_init_);

  // Lock-free fast path avoids atomic<shared_ptr>::load() spinlock contention when no property
  // store is configured.
  std::shared_ptr<Common::PropertyStore> prop_store;
  if (has_property_store_.load(std::memory_order_acquire))
    [[unlikely]] { prop_store = property_store_.load(std::memory_order_acquire); }
  return std::unique_ptr<Transaction>(new Transaction(*this, std::move(prop_store)));
}

const EngineConfig& Engine::config() const { return parser_->engineConfig(); }

const AuditLogConfig& Engine::auditLogConfig() const { return parser_->auditLogConfig(); }

ParseXmlIntoArgsOption Engine::parseXmlIntoArgsOption() const {
  return parser_->parseXmlIntoArgsOption();
}

const Rule* Engine::findRuleById(uint64_t id) const {
  // An efficient and rational design should not call this method in the worker thread.
  // This assert check that this method can only be called in the main thread
  ASSERT_IS_MAIN_THREAD();

  return parser_->findRuleById(id);
}

void Engine::findRuleByTag(
    const std::string& tag,
    std::array<std::unordered_set<const Rule*>, PHASE_TOTAL>& rule_set) const {
  // An efficient and rational design should not call this method in the worker thread.
  // This assert check that this method can only be called in the main thread
  ASSERT_IS_MAIN_THREAD();

  // Clear the rule set
  for (auto& rules : rule_set) {
    rules.clear();
  }

  auto rules = parser_->findRuleByTag(tag);
  for (auto rule : rules) {
    auto phase = rule->phase();
    assert(phase >= 1 && phase <= PHASE_TOTAL);
    if (phase >= 1 && phase <= PHASE_TOTAL) {
      rule_set[phase - 1].emplace(rule);
    }
  }
}

const std::unordered_map<std::string, size_t>& Engine::getTxVariableIndexSize() const {
  return parser_->getTxVariableIndexSize();
}

std::optional<size_t> Engine::getTxVariableIndex(const std::string& ns,
                                                 const std::string& name) const {
  return parser_->getTxVariableIndex(ns, name, false);
}

std::string_view Engine::getTxVariableIndexReverse(const std::string& ns, size_t index) const {
  return parser_->getTxVariableIndexReverse(ns, index);
}

void Engine::initRules() {
  auto& markers = parser_->markers();
  for (RulePhaseType phase = 1; phase <= PHASE_TOTAL; ++phase) {
    auto& rules = parser_->rules()[phase - 1];

    // Initialize the except variables
    for (auto& rule : rules) {
      rule.initExceptVariables();
    }

    // Initialize the Pmf operator
    for (auto& rule : rules) {
      rule.initPmfOperator(parser_->engineConfig().pmf_serialize_dir_);
    }

    // Initialize the flags, effective transformations, and operator fast paths
    auto default_action_rule = defaultActions(phase);
    const uint32_t pcre_match_limit = parser_->engineConfig().pcre_match_limit_;
    for (auto& rule : rules) {
      if (default_action_rule) {
        rule.initFlags(*default_action_rule);
      }
      rule.initEffectiveTransforms(default_action_rule);
      rule.initFastPaths(pcre_match_limit);
    }

    // Initialize the rules ctl
    for (auto& rule : rules) {
      auto& actions = rule.actions();
      for (auto& action : actions) {
        if (::strncmp("ctl", action->name(), 3) == 0) {
          auto ctl = dynamic_cast<Action::Ctl*>(action.get());
          ctl->initRules(*this);
        }
      }
    }

    // Initialize the skip of rules
    for (auto& rule : rules) {
      std::string_view skip_after = rule.skipAfter();
      if (!skip_after.empty() && rule.skip() == 0) {
        auto marker_iter = markers.find(skip_after);
        if (marker_iter != markers.end()) {
          auto pre_rule_index = marker_iter->second[phase - 1];
          if (pre_rule_index != -1 && pre_rule_index > rule.index()) {
            // Transform the skip_after to skip
            size_t skip = pre_rule_index - rule.index();
            rule.skip(skip);
          }
        }
      }
    }

    initPhaseGate(phase);
  }
}

namespace {
bool classifyGateVariable(const Variable::VariableBase& var, uint32_t& out_mask) {
  using Gate = Engine::PhaseRuleGate;
  if (var.isCounter() || var.isNot()) {
    return false;
  }
  const auto* col = dynamic_cast<const Variable::CollectionBase*>(&var);
  if (col && col->subNameType() == Variable::CollectionBase::SubNameType::Macro) {
    return false;
  }

  const std::string_view name = var.mainName();
  if ((name == "REQUEST_HEADERS_NAMES" || name == "RESPONSE_HEADERS_NAMES") && col &&
      !col->subName().empty() &&
      col->subNameType() == Variable::CollectionBase::SubNameType::Literal) {
    // RequestHeadersBase/ResponseHeadersBase::evaluateSpecify returns sub_name_ directly, whose
    // case may differ from header names returned by traversal.
    return false;
  }
  if (name == "ARGS") {
    out_mask = (1U << Gate::kBucketArgsGet) | (1U << Gate::kBucketArgsPost);
  } else if (name == "ARGS_GET") {
    out_mask = (1U << Gate::kBucketArgsGet);
  } else if (name == "ARGS_POST") {
    out_mask = (1U << Gate::kBucketArgsPost);
  } else if (name == "ARGS_NAMES") {
    out_mask = (1U << Gate::kBucketArgsGetNames) | (1U << Gate::kBucketArgsPostNames);
  } else if (name == "ARGS_GET_NAMES") {
    out_mask = (1U << Gate::kBucketArgsGetNames);
  } else if (name == "ARGS_POST_NAMES") {
    out_mask = (1U << Gate::kBucketArgsPostNames);
  } else if (name == "REQUEST_COOKIES") {
    out_mask = (1U << Gate::kBucketRequestCookies);
  } else if (name == "REQUEST_COOKIES_NAMES") {
    out_mask = (1U << Gate::kBucketRequestCookiesNames);
  } else if (name == "REQUEST_HEADERS") {
    out_mask = (1U << Gate::kBucketRequestHeaders);
  } else if (name == "REQUEST_HEADERS_NAMES") {
    out_mask = (1U << Gate::kBucketRequestHeadersNames);
  } else if (name == "REQUEST_FILENAME" || name == "PATH_INFO") {
    out_mask = (1U << Gate::kBucketRequestFilename);
  } else if (name == "REQUEST_BASENAME") {
    out_mask = (1U << Gate::kBucketRequestBasename);
  } else if (name == "REQUEST_URI") {
    out_mask = (1U << Gate::kBucketRequestUri);
  } else if (name == "REQUEST_URI_RAW") {
    out_mask = (1U << Gate::kBucketRequestUriRaw);
  } else if (name == "QUERY_STRING") {
    out_mask = (1U << Gate::kBucketQueryString);
  } else if (name == "REQUEST_LINE") {
    out_mask = (1U << Gate::kBucketRequestLine);
  } else if (name == "REQUEST_METHOD") {
    out_mask = (1U << Gate::kBucketRequestMethod);
  } else if (name == "REQUEST_PROTOCOL") {
    out_mask = (1U << Gate::kBucketRequestProtocol);
  } else if (name == "REQUEST_BODY") {
    out_mask = (1U << Gate::kBucketRequestBody);
  } else if (name == "XML") {
    out_mask = (1U << Gate::kBucketXml);
  } else if (name == "FILES") {
    out_mask = (1U << Gate::kBucketFiles);
  } else if (name == "FILES_NAMES") {
    out_mask = (1U << Gate::kBucketFilesNames);
  } else if (name == "MULTIPART_PART_HEADERS") {
    out_mask = (1U << Gate::kBucketMultipartPartHeaders);
  } else if (name == "RESPONSE_HEADERS" || name == "RESPONSE_CONTENT_TYPE") {
    out_mask = (1U << Gate::kBucketResponseHeaders);
  } else if (name == "RESPONSE_HEADERS_NAMES") {
    out_mask = (1U << Gate::kBucketResponseHeadersNames);
  } else if (name == "RESPONSE_BODY") {
    out_mask = (1U << Gate::kBucketResponseBody);
  } else if (name == "RESPONSE_STATUS") {
    out_mask = (1U << Gate::kBucketResponseStatus);
  } else if (name == "RESPONSE_PROTOCOL") {
    out_mask = (1U << Gate::kBucketResponseProtocol);
  } else {
    return false;
  }
  return true;
}

bool analyzeTransformChain(const std::vector<const Transformation::TransformBase*>& transforms,
                           uint8_t& out_flags, Common::ByteMask256& out_bailout) {
  using Gate = Engine::PhaseRuleGate;
  out_flags = 0;
  out_bailout = Common::ByteMask256{};
  for (const auto* tr : transforms) {
    const std::string_view name(tr->name());
    if (name == "lowercase") {
      out_flags |= Gate::kTfFoldLower;
    } else if (name == "removeNulls" || name == "removeWhitespace" || name == "trim" ||
               name == "trimLeft" || name == "trimRight" || name == "removeComments" ||
               name == "removeCommentsChar" || name == "normalizePath" || name == "normalisePath") {
      // Delete-only / path-shrinking transforms: output bytes subset of input bytes, len <= input.
    } else if (name == "compressWhiteSpace") {
      out_flags |= Gate::kTfAddSpaceOnWs;
    } else if (name == "replaceComments") {
      out_flags |= Gate::kTfAddSpaceOnComment;
    } else if (name == "replaceNulls") {
      out_flags |= Gate::kTfAddSpaceOnNull;
    } else if (name == "normalizePathWin" || name == "normalisePathWin") {
      out_flags |= Gate::kTfAddSlashOnBackslash;
    } else if (name == "cmdLine") {
      out_flags |= Gate::kTfFoldLower | Gate::kTfAddSpaceOnCmdLine;
    } else if (name == "utf8ToUnicode") {
      out_bailout.setNonAscii();
      out_flags |= Gate::kTfHasBailout;
    } else if (name == "urlDecodeUni" || name == "urlDecode") {
      out_bailout.set('%');
      out_flags |= Gate::kTfHasBailout | Gate::kTfAddSpaceOnPlus;
    } else if (name == "htmlEntityDecode") {
      out_bailout.set('&');
      out_flags |= Gate::kTfHasBailout;
    } else if (name == "jsDecode" || name == "cssDecode" || name == "escapeSeqDecode") {
      out_bailout.set('\\');
      out_flags |= Gate::kTfHasBailout;
    } else {
      return false;
    }
  }
  return true;
}

void addSelectiveLiteralMasks(std::string_view lit, Common::ByteMask256 out_masks[3],
                              uint8_t& out_count) {
  out_count = 0;
  for (unsigned char c : lit) {
    Common::ByteMask256 m;
    m.set(c);
    bool dup = false;
    for (uint8_t i = 0; i < out_count; ++i) {
      if (out_masks[i] == m) {
        dup = true;
        break;
      }
    }
    if (dup) {
      continue;
    }
    if (out_count < 3) {
      out_masks[out_count++] = m;
    } else {
      uint8_t worst = 0;
      int worst_score = out_masks[0].selectivityScore();
      for (uint8_t i = 1; i < 3; ++i) {
        int s = out_masks[i].selectivityScore();
        if (s > worst_score) {
          worst_score = s;
          worst = i;
        }
      }
      if (m.selectivityScore() < worst_score) {
        out_masks[worst] = m;
      }
    }
  }
  for (uint8_t i = 0; i < out_count; ++i) {
    for (uint8_t j = i + 1; j < out_count; ++j) {
      if (out_masks[j].selectivityScore() < out_masks[i].selectivityScore()) {
        std::swap(out_masks[i], out_masks[j]);
      }
    }
  }
}

bool extractOperatorPrefilter(const Operator::OperatorBase* op, uint16_t& out_min_len,
                              Common::ByteMask256 out_masks[3], uint8_t& out_mask_count) {
  out_min_len = 0;
  out_mask_count = 0;

  if (const auto* rx = dynamic_cast<const Operator::Rx*>(op)) {
    if (const Common::RegexPrefilter* pf = rx->prefilter()) {
      out_min_len = static_cast<uint16_t>(
          std::min<size_t>(pf->minLen(), std::numeric_limits<uint16_t>::max()));
      out_mask_count = pf->maskCount();
      for (uint8_t i = 0; i < out_mask_count; ++i) {
        out_masks[i] = pf->reqMask(i);
      }
      return out_min_len > 0 || out_mask_count > 0;
    }
    if (rx->isLiteralScanner()) {
      Common::RegexPrefilter pf = Common::RegexPrefilter::compile(rx->literalValue(), false);
      out_min_len = static_cast<uint16_t>(
          std::min<size_t>(pf.minLen(), std::numeric_limits<uint16_t>::max()));
      out_mask_count = pf.maskCount();
      for (uint8_t i = 0; i < out_mask_count; ++i) {
        out_masks[i] = pf.reqMask(i);
      }
      return out_min_len > 0 || out_mask_count > 0;
    }
    return false;
  }

  if (dynamic_cast<const Operator::Contains*>(op) ||
      dynamic_cast<const Operator::BeginsWith*>(op) ||
      dynamic_cast<const Operator::EndsWith*>(op) || dynamic_cast<const Operator::Streq*>(op)) {
    const std::string& lit = op->literalValue();
    if (lit.empty()) {
      return false;
    }
    out_min_len =
        static_cast<uint16_t>(std::min<size_t>(lit.size(), std::numeric_limits<uint16_t>::max()));
    addSelectiveLiteralMasks(lit, out_masks, out_mask_count);
    return true;
  }

  if (dynamic_cast<const Operator::Pm*>(op) || dynamic_cast<const Operator::Within*>(op)) {
    std::vector<std::string_view> tokens = Common::SplitTokens(op->literalValue());
    size_t min_tok = std::numeric_limits<size_t>::max();
    Common::ByteMask256 union_mask;
    size_t non_empty = 0;
    for (std::string_view tok : tokens) {
      if (tok.empty()) {
        continue;
      }
      ++non_empty;
      min_tok = std::min(min_tok, tok.size());
      Common::ByteMask256 best_byte;
      int best_score = 1000000;
      for (unsigned char c : tok) {
        Common::ByteMask256 m;
        if ((c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z')) {
          uint8_t lo = Common::asciiToLower(c);
          m.set(lo);
          m.set(static_cast<uint8_t>(lo - ('a' - 'A')));
        } else {
          m.set(c);
        }
        int s = m.selectivityScore();
        if (s < best_score) {
          best_score = s;
          best_byte = m;
        }
      }
      union_mask.orWith(best_byte);
    }
    if (non_empty == 0) {
      return false;
    }
    out_min_len =
        static_cast<uint16_t>(std::min<size_t>(min_tok, std::numeric_limits<uint16_t>::max()));
    const int pop = union_mask.popcount();
    if (pop > 0 && pop < 254) {
      out_masks[0] = union_mask;
      out_mask_count = 1;
    }
    return out_min_len > 0 || out_mask_count > 0;
  }

  if (const auto* pmf = dynamic_cast<const Operator::PmFromFile*>(op)) {
    out_min_len = static_cast<uint16_t>(
        std::min<size_t>(pmf->minLen(), std::numeric_limits<uint16_t>::max()));
    if (pmf->hasReqMask()) {
      out_masks[0] = pmf->reqMask();
      out_mask_count = 1;
    }
    return out_min_len > 0 || out_mask_count > 0;
  }

  if (dynamic_cast<const Operator::DetectXSS*>(op)) {
    // Proven necessary condition from libinjection_xss.c + libinjection_html5.c:
    // input must have length >= 2 and contain '<' or '='.
    out_min_len = 2;
    out_masks[0] = Common::ByteMask256{{(1ULL << '<') | (1ULL << '='), 0ULL, 0ULL, 0ULL}};
    out_mask_count = 1;
    return true;
  }

  if (dynamic_cast<const Operator::DetectSqli*>(op)) {
    // Proven necessary condition from libinjection_sqli.c + libinjection_sqli_data.h:
    // input must have length >= 2 and cannot consist solely of [A-Za-z_].
    out_min_len = 2;
    constexpr uint64_t kAlphaUnder1 = 0x07FFFFFE87FFFFFEULL; // 'A'-'Z', '_', 'a'-'z'
    out_masks[0] = Common::ByteMask256{{~0ULL, ~kAlphaUnder1, ~0ULL, ~0ULL}};
    out_mask_count = 1;
    return true;
  }

  return false;
}

bool extractSingleLiteralHeaderTarget(const Variable::VariableBase& var, std::string& out_lower,
                                      bool& out_is_resp) {
  if (var.isCounter() || var.isNot()) {
    return false;
  }
  const std::string_view name = var.mainName();
  if (name == "RESPONSE_CONTENT_TYPE") {
    out_lower = "content-type";
    out_is_resp = true;
    return true;
  }
  if (name != "REQUEST_HEADERS" && name != "RESPONSE_HEADERS") {
    return false;
  }
  const auto* col = dynamic_cast<const Variable::CollectionBase*>(&var);
  if (!col || col->subName().empty() ||
      col->subNameType() != Variable::CollectionBase::SubNameType::Literal) {
    return false;
  }
  out_is_resp = (name == "RESPONSE_HEADERS");
  out_lower.clear();
  out_lower.reserve(col->subName().size());
  for (unsigned char c : col->subName()) {
    out_lower.push_back(static_cast<char>(Common::asciiToLower(c)));
  }
  return true;
}
bool isCaptureIndexSubName(std::string_view s) {
  if (s.empty() || s.size() > 2) {
    return false;
  }
  for (unsigned char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}
} // namespace

void Engine::initPhaseGate(RulePhaseType phase) {
  assert(phase >= 1 && phase <= PHASE_TOTAL);
  auto& gate = phase_gates_[phase - 1];
  gate.clear();

  const auto& rules = parser_->rules()[phase - 1];
  if (rules.empty()) {
    return;
  }

  gate.rule_infos_.resize(rules.size());

  auto internBailoutMask = [&](const Common::ByteMask256& m) -> int {
    for (size_t i = 0; i < gate.bailout_masks_.size(); ++i) {
      if (gate.bailout_masks_[i] == m) {
        return static_cast<int>(i);
      }
    }
    if (gate.bailout_masks_.size() >= 255) {
      return -1;
    }
    gate.bailout_masks_.emplace_back(m);
    return static_cast<int>(gate.bailout_masks_.size() - 1);
  };

  auto internSingleHeader = [&](const std::string& lower_name, bool is_resp) -> int8_t {
    auto& names = is_resp ? gate.single_resp_headers_ : gate.single_req_headers_;
    auto& table = is_resp ? gate.resp_hdr_hash_ : gate.req_hdr_hash_;
    for (size_t i = 0; i < names.size(); ++i) {
      if (names[i] == lower_name) {
        return static_cast<int8_t>(i);
      }
    }
    if (names.size() >= PhaseRuleGate::kMaxSingleHeaders) {
      return -1;
    }
    const int8_t idx = static_cast<int8_t>(names.size());
    names.emplace_back(lower_name);
    size_t slot =
        PhaseRuleGate::hashHeaderNameLower(lower_name) & (PhaseRuleGate::kSingleHeaderHashSize - 1);
    while (table[slot] >= 0) {
      slot = (slot + 1) & (PhaseRuleGate::kSingleHeaderHashSize - 1);
    }
    table[slot] = idx;
    return idx;
  };

  bool any_gated = false;
  for (size_t i = 0; i < rules.size(); ++i) {
    const Rule& rule = rules[i];
    if (rule.operators().empty() || rule.variables().empty() || rule.hasUnmatchedChain()) {
      continue;
    }

    auto& info = gate.rule_infos_[i];

    // Fast non-virtual path for single literal TX:<index> numeric/streq checks (e.g. CRS
    // paranoia-level skipAfter gates and anomaly score threshold checks).
    if (rule.variables().size() == 1 && rule.operators().size() == 1 &&
        rule.effectiveTransforms().empty() && !rule.multiMatch() && !rule.allMatch() &&
        rule.unmatchedBranchActions().empty() && !rule.operators()[0]->macro()) {
      const auto* tx_var = dynamic_cast<const Variable::Tx*>(rule.variables()[0].get());
      if (tx_var && !tx_var->isCounter() && !tx_var->isNot() && tx_var->getNamespace().empty() &&
          tx_var->subNameType() == Variable::CollectionBase::SubNameType::Literal &&
          !tx_var->subName().empty() && !isCaptureIndexSubName(tx_var->subName())) {
        const auto tx_idx = getTxVariableIndex("", tx_var->subName());
        if (tx_idx.has_value() && *tx_idx <= std::numeric_limits<uint32_t>::max()) {
          const Operator::OperatorBase* op = rule.operators()[0].get();
          bool matched_int_op = true;
          PhaseRuleGate::TxCmpOp cmp_op = PhaseRuleGate::TxCmpOp::Eq;
          if (dynamic_cast<const Operator::Lt*>(op)) {
            cmp_op = PhaseRuleGate::TxCmpOp::Lt;
          } else if (dynamic_cast<const Operator::Le*>(op)) {
            cmp_op = PhaseRuleGate::TxCmpOp::Le;
          } else if (dynamic_cast<const Operator::Gt*>(op)) {
            cmp_op = PhaseRuleGate::TxCmpOp::Gt;
          } else if (dynamic_cast<const Operator::Ge*>(op)) {
            cmp_op = PhaseRuleGate::TxCmpOp::Ge;
          } else if (dynamic_cast<const Operator::Eq*>(op)) {
            cmp_op = PhaseRuleGate::TxCmpOp::Eq;
          } else {
            matched_int_op = false;
          }

          if (matched_int_op && gate.tx_int_gates_.size() < std::numeric_limits<uint16_t>::max()) {
            info.mode_ = static_cast<uint8_t>(PhaseRuleGate::RuleGateMode::TxIntFast);
            info.mask_offset_ = static_cast<uint16_t>(gate.tx_int_gates_.size());
            gate.tx_int_gates_.push_back(PhaseRuleGate::TxIntFastInfo{
                static_cast<uint32_t>(*tx_idx), ::atoll(op->literalValue().c_str()), cmp_op,
                op->isNot()});
            any_gated = true;
            continue;
          }

          if (dynamic_cast<const Operator::Streq*>(op) &&
              gate.tx_str_gates_.size() < std::numeric_limits<uint16_t>::max()) {
            info.mode_ = static_cast<uint8_t>(PhaseRuleGate::RuleGateMode::TxStrFast);
            info.mask_offset_ = static_cast<uint16_t>(gate.tx_str_gates_.size());
            gate.tx_str_gates_.push_back(PhaseRuleGate::TxStrFastInfo{
                static_cast<uint32_t>(*tx_idx), op->literalValue(), op->isNot()});
            any_gated = true;
            continue;
          }
        }
      }
    }

    uint32_t target_mask = 0;
    bool all_vars_known = true;
    for (const auto& var : rule.variables()) {
      uint32_t vmask = 0;
      if (!classifyGateVariable(*var, vmask)) {
        all_vars_known = false;
        break;
      }
      target_mask |= vmask;
    }
    if (!all_vars_known || target_mask == 0) {
      continue;
    }

    info.target_mask_ = target_mask;

    // Detect hot single-header literal targets (e.g. REQUEST_HEADERS:User-Agent / Content-Type /
    // Host / Referer / Accept / Authorization / RESPONSE_CONTENT_TYPE) for exact per-header
    // presence and ByteMask gating.
    if (rule.variables().size() == 1) {
      std::string lower_hdr;
      bool is_resp_hdr = false;
      if (extractSingleLiteralHeaderTarget(*rule.variables()[0], lower_hdr, is_resp_hdr)) {
        const int8_t hdr_idx = internSingleHeader(lower_hdr, is_resp_hdr);
        if (hdr_idx >= 0) {
          info.single_header_idx_ = hdr_idx;
          info.is_resp_header_ = is_resp_hdr ? 1 : 0;
        }
      }
    }

    const bool can_empty_gate = (target_mask & ~PhaseRuleGate::kEmptyableBucketMask) == 0;
    const bool eligible_for_bytemask =
        !rule.multiMatch() && rule.unmatchedBranchActions().empty() && !rule.allMatch() &&
        rule.operators().size() == 1 && !rule.operators()[0]->isNot() &&
        !rule.operators()[0]->macro();

    if (eligible_for_bytemask) {
      uint8_t tf_flags = 0;
      Common::ByteMask256 bailout_mask;
      uint16_t min_len = 0;
      Common::ByteMask256 req_masks[3];
      uint8_t mask_count = 0;

      if (analyzeTransformChain(rule.effectiveTransforms(), tf_flags, bailout_mask) &&
          extractOperatorPrefilter(rule.operators()[0].get(), min_len, req_masks, mask_count) &&
          gate.req_masks_.size() + mask_count <= std::numeric_limits<uint16_t>::max()) {
        int bail_idx = 0;
        if (tf_flags & PhaseRuleGate::kTfHasBailout) {
          bail_idx = internBailoutMask(bailout_mask);
        }
        if (bail_idx >= 0) {
          info.mode_ = static_cast<uint8_t>(PhaseRuleGate::RuleGateMode::ByteMask);
          info.min_len_ = min_len;
          info.mask_offset_ = static_cast<uint16_t>(gate.req_masks_.size());
          info.mask_count_ = mask_count;
          info.transform_flags_ = tf_flags;
          info.bailout_idx_ = static_cast<uint8_t>(bail_idx);
          for (uint8_t k = 0; k < mask_count; ++k) {
            gate.req_masks_.emplace_back(req_masks[k]);
          }
          any_gated = true;
          continue;
        }
      }
    }

    if (can_empty_gate) {
      info.mode_ = static_cast<uint8_t>(PhaseRuleGate::RuleGateMode::EmptyOnly);
      any_gated = true;
    }
  }

  gate.enabled_ = any_gated;
}
bool isCaptureIndexSubName(std::string_view s) {
  if (s.empty() || s.size() > 2) {
    return false;
  }
  for (unsigned char c : s) {
    if (c < '0' || c > '9') {
      return false;
    }
  }
  return true;
}
} // namespace Wge