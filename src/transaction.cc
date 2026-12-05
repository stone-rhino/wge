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
#include "transaction.h"

#include <bit>
#include <chrono>
#include <format>
#include <limits>

#include "action/set_var.h"
#include "common/assert.h"
#include "common/log.h"
#include "common/ragel/uri_parser.h"
#include "common/string.h"
#include "common/try.h"
#include "engine.h"
#include "variable/variables_include.h"

namespace Wge {
constexpr int max_capture_size = 100;

Transaction::Transaction(const Engine& engin, std::shared_ptr<Common::PropertyStore> property_store)
    : engine_(engin), property_store_(std::move(property_store)),
      evaluation_budget_(engin.evaluationBudget(), &engin.evaluationBudgetMetrics()) {
  if (!engine_.hasExtraTxNamespaces())
    [[likely]] {
      const size_t size = engine_.defaultTxVariableSize();
      if (size > 0) {
        default_tx_variables_.initLiteralSize(size);
        default_tx_literal_size_ = size;
      }
      return;
    }

  const auto& ns_sizes = engine_.getTxVariableIndexSize();
  if (ns_sizes.size() > 1)
    [[unlikely]] { tx_variables_.reserve(ns_sizes.size() - 1); }
  for (auto& [ns, size] : ns_sizes) {
    TxVariables& tx_var_info = ns.empty() ? default_tx_variables_ : tx_variables_[ns];
    tx_var_info.initLiteralSize(size);
    if (ns.empty()) {
      default_tx_literal_size_ = size;
    }
  }
}

inline void Transaction::flushEngineMetrics() {
  if (!engine_.metricsEnabled() || metrics_recorded_)
    [[likely]] { return; }
  const bool anti_dos = isAntiDosTriggered();
  const bool has_activity = !request_line_.empty() || !request_body_.empty() ||
                            !response_body_.empty() || stats_.rules_evaluated > 0 ||
                            stats_.rules_gated_skipped > 0 || is_interrupted_ || anti_dos;
  if (has_activity) {
    engine_.metrics().recordTransaction(stats_, is_interrupted_, anti_dos);
    metrics_recorded_ = true;
  }
}

Transaction::~Transaction() { flushEngineMetrics(); }

void Transaction::reset() {
  flushEngineMetrics();
  // Flush evaluation budget metrics for the finished request and start a clean budget.
  evaluation_budget_.reset(engine_.evaluationBudget(), &engine_.evaluationBudgetMetrics());
  stats_.reset();
  is_interrupted_ = false;
  metrics_recorded_ = false;

  // Reset HTTP extractor, connection, request/response lines, and bodies.
  extractor_ = HttpExtractor{};
  connection_info_ = ConnectionInfo{};
  request_line_ = {};
  request_line_info_.method_ = {};
  request_line_info_.uri_raw_ = {};
  request_line_info_.uri_ = {};
  request_line_info_.relative_uri_ = {};
  request_line_info_.query_ = {};
  request_line_info_.protocol_ = {};
  request_line_info_.version_ = {};
  request_line_info_.base_name_ = {};
  if (!request_line_info_.query_params_.getLinked().empty() ||
      request_line_info_.query_params_.isParamLimitExceeded()) {
    request_line_info_.query_params_.clear();
  }
  response_line_info_ = ResponseLineInfo{};
  request_body_ = {};
  response_body_ = {};

  body_query_param_.reset();
  body_multi_part_.reset();
  body_xml_.reset();
  body_json_.reset();
  if (!req_body_error_msg_.empty())
    [[unlikely]] { req_body_error_msg_.clear(); }

  cookies_.reset();
  cookies_list_.reset();
  request_headers_list_.reset();
  response_headers_list_.reset();

  if (!rx_match_scratch_.empty()) {
    rx_match_scratch_.clear();
  }
  if (!rule_eval_scratch_.empty()) {
    rule_eval_scratch_.clear();
  }

  // O(1) generation-stamped cache invalidation (zero memset unless 16-bit counter wraps).
  if (++byte_mask_cur_gen_ == 0)
    [[unlikely]] {
      std::memset(byte_mask_gen_, 0, sizeof(byte_mask_gen_));
      byte_mask_cur_gen_ = 1;
    }
  transform_cache_.reset();

  // Reset rule evaluation state.
  current_phase_ = 1;
  current_rule_ = nullptr;
  current_rule_removed_targets_ = nullptr;
  if (rule_dirty_flags_ != 0) {
    clearRuleDirtyState();
  }

  // Reset TX variables in O(1) for the default namespace.
  default_tx_variables_.resetToLiteralSize();
  if (!tx_variables_.empty())
    [[unlikely]] {
      if (!engine_.hasExtraTxNamespaces()) {
        tx_variables_.clear();
      } else {
        const auto& ns_sizes = engine_.getTxVariableIndexSize();
        for (auto it = tx_variables_.begin(); it != tx_variables_.end();) {
          if (ns_sizes.find(it->first) == ns_sizes.end()) {
            it = tx_variables_.erase(it);
          } else {
            it->second.resetToLiteralSize();
            ++it;
          }
        }
      }
    }

  for (auto& flags : rule_remove_flags_) {
    if (!flags.empty())
      [[unlikely]] { flags.clear(); }
  }
  if (!removed_rule_targets_.empty())
    [[unlikely]] { removed_rule_targets_.clear(); }
  allow_phases_.reset();

  for (auto& key : persistent_storage_keys_) {
    if (key.index() != 0)
      [[unlikely]] { key = std::monostate{}; }
  }

  audit_engine_.reset();
  audit_log_part_.reset();
  request_body_access_.reset();
  request_body_processor_.reset();
  body_processor_gen_ = 0;
  parse_xml_into_args_.reset();
  rule_engine_.reset();

  unique_id_.reset();
  log_callback_ = nullptr;
  log_user_data_ = nullptr;
  additional_cond_ = nullptr;
  additional_cond_user_data_ = nullptr;

  if (!string_pool_.empty())
    [[unlikely]] { string_pool_.clear(); }
  string_arena_used_ = 0;
}

void Transaction::processConnection(std::string_view downstream_ip, short downstream_port,
                                    std::string_view upstream_ip, short upstream_port) {
  WGE_LOG_TRACE("====process connection====");
  connection_info_.downstream_ip_ = downstream_ip;
  connection_info_.upstream_ip_ = upstream_ip;
  connection_info_.downstream_port_ = downstream_port;
  connection_info_.upstream_port_ = upstream_port;
}

void Transaction::processUri(std::string_view request_line) {
  request_line_ = request_line;
  // Find the first space to extract the HTTP method
  size_t pos_space1 = request_line.find(' ');
  if (pos_space1 != std::string_view::npos)
    [[likely]] {
      std::string_view method = request_line.substr(0, pos_space1);
      // Find the second space to extract the URI
      size_t pos_space2 = request_line.find(' ', pos_space1 + 1);
      if (pos_space2 != std::string_view::npos)
        [[likely]] {
          std::string_view uri = request_line.substr(pos_space1 + 1, pos_space2 - pos_space1 - 1);
          // Extract the protocol string (e.g., "HTTP/1.1")
          request_line_info_.protocol_ = request_line.substr(pos_space2 + 1);

          // Extract the version part after the '/' in the protocol string
          auto pos = request_line_info_.protocol_.find('/');
          if (pos != std::string_view::npos)
            [[likely]] { processUri(uri, method, request_line_info_.protocol_.substr(pos + 1)); }
        }
    }
}

void Transaction::processUri(std::string_view uri, std::string_view method,
                             std::string_view version) {
  WGE_LOG_TRACE("====process uri====");
  // If request_line_ is empty, reconstruct it directly in string_arena_ without heap allocation.
  if (request_line_.empty()) {
    const size_t total_len = method.size() + 1 + uri.size() + 6 + version.size();
    char* dst = nullptr;
    if (string_arena_used_ + total_len <= sizeof(string_arena_))
      [[likely]] {
        dst = string_arena_ + string_arena_used_;
        string_arena_used_ += total_len;
      }
    else {
      string_pool_.emplace_front(total_len, '\0');
      dst = string_pool_.front().data();
    }
    char* p = dst;
    if (!method.empty()) {
      ::memcpy(p, method.data(), method.size());
      p += method.size();
    }
    *p++ = ' ';
    if (!uri.empty()) {
      ::memcpy(p, uri.data(), uri.size());
      p += uri.size();
    }
    ::memcpy(p, " HTTP/", 6);
    p += 6;
    if (!version.empty()) {
      ::memcpy(p, version.data(), version.size());
    }
    request_line_ = std::string_view(dst, total_len);
    // Extract protocol string from the reconstructed request line
    request_line_info_.protocol_ = request_line_.substr(method.size() + uri.size() + 2);
  }
  // method
  request_line_info_.method_ = method;

  // uri_raw
  request_line_info_.uri_raw_ = uri;

  // version
  request_line_info_.version_ = version;

  Common::Ragel::UriParser uri_parser;
  uri_parser.init(uri, request_line_info_, string_pool_);

  // Init the query params
  request_line_info_.query_params_.init(request_line_info_.query_, string_pool_,
                                        engine_.config().max_query_params_);

  WGE_LOG_TRACE("method: {}, uri: {}, query: {}, protocol: {}, version: {}",
                request_line_info_.method_, request_line_info_.uri_, request_line_info_.query_,
                request_line_info_.protocol_, request_line_info_.version_);
}

bool Transaction::processRequestHeaders(HeaderFind request_header_find,
                                        HeaderTraversal request_header_traversal,
                                        size_t request_header_count, LogCallback log_callback,
                                        void* log_user_data, AdditionalCondCallback additional_cond,
                                        void* additional_cond_user_data) {
  WGE_LOG_TRACE("====process request headers====");
  extractor_.request_header_find_ = std::move(request_header_find);
  extractor_.request_header_traversal_ = std::move(request_header_traversal);
  extractor_.request_header_count_ = request_header_count;
  log_callback_ = log_callback;
  log_user_data_ = log_user_data;
  additional_cond_ = additional_cond;
  additional_cond_user_data_ = additional_cond_user_data;

  // Set the request body processor. When traversal is supplied, materialize request_headers_list_
  // once (also reused by Phase 1 gating and cookie parsing) to avoid an extra request_header_find_
  // hash lookup + vector allocation per request.
  if (extractor_.request_header_traversal_)
    [[likely]] {
      initRequestHeadersList();
      std::string_view content_type;
      for (const auto& [k, v] : *request_headers_list_) {
        if (Engine::PhaseRuleGate::equalsHeaderNameLower(k, "content-type")) {
          content_type = v;
          break;
        }
      }
      if (Common::startsWithCaseInsensitive(content_type, "application/x-www-form-urlencoded")) {
        request_body_processor_ = BodyProcessorType::UrlEncoded;
      } else if (Common::startsWithCaseInsensitive(content_type, "multipart/form-data")) {
        request_body_processor_ = BodyProcessorType::MultiPart;
      } else {
        request_body_processor_ = BodyProcessorType::UnknownFormat;
      }
    }
  else if (extractor_.request_header_find_) {
    std::string_view content_type;
    auto results = extractor_.request_header_find_("content-type");
    if (!results.empty()) {
      content_type = results.front();
    }
    if (Common::startsWithCaseInsensitive(content_type, "application/x-www-form-urlencoded")) {
      request_body_processor_ = BodyProcessorType::UrlEncoded;
    } else if (Common::startsWithCaseInsensitive(content_type, "multipart/form-data")) {
      request_body_processor_ = BodyProcessorType::MultiPart;
    } else {
      request_body_processor_ = BodyProcessorType::UnknownFormat;
    }
  }

  bool result = process(1);
  if (!result)
    [[unlikely]] { is_interrupted_ = true; }

  // Reset the log callback and additional condition
  log_callback_ = nullptr;
  log_user_data_ = nullptr;
  additional_cond_ = nullptr;
  additional_cond_user_data_ = nullptr;

  return result;
}

bool Transaction::processRequestBody(std::string_view body, LogCallback log_callback,
                                     void* log_user_data, AdditionalCondCallback additional_cond,
                                     void* additional_cond_user_data) {
  WGE_LOG_TRACE("====process request body====");
  request_body_ = body;
  log_callback_ = log_callback;
  log_user_data_ = log_user_data;
  additional_cond_ = additional_cond;
  additional_cond_user_data_ = additional_cond_user_data;

  // Parse the query params
  if (!request_body_.empty() && request_body_processor_.has_value()) {
    switch (request_body_processor_.value()) {
    case BodyProcessorType::UnknownFormat: {
      // Do nothing
    } break;
    case BodyProcessorType::UrlEncoded: {
      body_query_param_.emplace().init(request_body_, string_pool_,
                                       engine_.config().max_query_params_);
    } break;
    case BodyProcessorType::MultiPart: {
      std::string_view content_type;
      if (extractor_.request_header_find_) {
        auto results = extractor_.request_header_find_("content-type");
        if (!results.empty()) {
          content_type = results.front();
        }
      }
      body_multi_part_.emplace().init(content_type, request_body_,
                                      engine_.config().upload_file_limit_,
                                      engine_.config().max_multipart_parts_);
    } break;
    case BodyProcessorType::Xml: {
      auto& xml = body_xml_.emplace();
      xml.init(request_body_, string_pool_, engine_.config().max_xml_depth_);
      auto option = getParseXmlIntoArgs();
      if (option != ParseXmlIntoArgsOption::Off) {
        if (!body_query_param_.has_value()) {
          body_query_param_.emplace();
        }
        body_query_param_->merge(xml.getTags());
      }
      if (option == ParseXmlIntoArgsOption::OnlyArgs) {
        body_xml_.reset();
      }
    } break;
    case BodyProcessorType::Json: {
      body_json_.emplace().init(request_body_, string_pool_);
    } break;
    default: {
      UNREACHABLE();
    } break;
    }
  }

  bool result = process(2);
  if (!result)
    [[unlikely]] { is_interrupted_ = true; }

  // Reset the log callback and additional condition
  log_callback_ = nullptr;
  log_user_data_ = nullptr;
  additional_cond_ = nullptr;
  additional_cond_user_data_ = nullptr;

  return result;
}

bool Transaction::processResponseHeaders(std::string_view status_code, std::string_view protocol,
                                         HeaderFind response_header_find,
                                         HeaderTraversal response_header_traversal,
                                         size_t response_header_count, LogCallback log_callback,
                                         void* log_user_data,
                                         AdditionalCondCallback additional_cond,
                                         void* additional_cond_user_data) {
  WGE_LOG_TRACE("====process response headers====");
  extractor_.response_header_find_ = std::move(response_header_find);
  extractor_.response_header_traversal_ = std::move(response_header_traversal);
  extractor_.response_header_count_ = response_header_count;
  response_line_info_.status_code_ = status_code;
  response_line_info_.protocol_ = protocol;

  log_callback_ = log_callback;
  log_user_data_ = log_user_data;
  additional_cond_ = additional_cond;
  additional_cond_user_data_ = additional_cond_user_data;

  bool result = process(3);
  if (!result)
    [[unlikely]] { is_interrupted_ = true; }

  // Reset the log callback and additional condition
  log_callback_ = nullptr;
  log_user_data_ = nullptr;
  additional_cond_ = nullptr;
  additional_cond_user_data_ = nullptr;

  return result;
}

bool Transaction::processResponseBody(std::string_view body, LogCallback log_callback,
                                      void* log_user_data, AdditionalCondCallback additional_cond,
                                      void* additional_cond_user_data) {
  WGE_LOG_TRACE("====process response body====");
  response_body_ = body;
  log_callback_ = log_callback;
  log_user_data_ = log_user_data;
  additional_cond_ = additional_cond;
  additional_cond_user_data_ = additional_cond_user_data;

  bool result = process(4);
  if (!result)
    [[unlikely]] { is_interrupted_ = true; }

  // Reset the log callback and additional condition
  log_callback_ = nullptr;
  log_user_data_ = nullptr;
  additional_cond_ = nullptr;
  additional_cond_user_data_ = nullptr;

  return result;
}

void Transaction::setVariableSlow(const std::string& ns, size_t index,
                                  const Common::Variant& value) {
  auto iter_ns = tx_variables_.find(ns);
  if (iter_ns != tx_variables_.end()) {
    iter_ns->second.set(index, value);
  }
}

void Transaction::setVariable(const std::string& ns, std::string&& name,
                              const Common::Variant& value) {
  auto index = engine_.getTxVariableIndex(ns, name);
  if (index.has_value())
    [[likely]] { setVariable(ns, index.value(), value); }
  else {
    auto local_index = getOrCreateLocalVariableIndex(ns, name);
    setVariable(ns, local_index, value);
  }
}

void Transaction::removeVariableSlow(const std::string& ns, size_t index) {
  auto iter_ns = tx_variables_.find(ns);
  if (iter_ns != tx_variables_.end()) {
    iter_ns->second.remove(index);
  }
}

void Transaction::removeVariable(const std::string& ns, const std::string& name) {
  auto index = engine_.getTxVariableIndex(ns, name);
  if (index.has_value()) {
    removeVariable(ns, index.value());
  } else {
    auto local_index = getLocalVariableIndex(ns, name);
    assert(local_index.has_value());
    if (local_index.has_value())
      [[likely]] { removeVariable(ns, local_index.value()); }
  }
}

void Transaction::increaseVariableSlow(const std::string& ns, size_t index, int64_t value) {
  auto iter_ns = tx_variables_.find(ns);
  if (iter_ns != tx_variables_.end()) {
    iter_ns->second.increase(index, value);
  }
}

void Transaction::increaseVariable(const std::string& ns, const std::string& name, int64_t value) {
  auto index = engine_.getTxVariableIndex(ns, name);
  if (index.has_value()) {
    increaseVariable(ns, index.value(), value);
  } else {
    auto local_index = getOrCreateLocalVariableIndex(ns, name);
    increaseVariable(ns, local_index, value);
  }
}

const Common::Variant& Transaction::getVariableSlow(const std::string& ns, size_t index) const {
  auto iter_ns = tx_variables_.find(ns);
  if (iter_ns != tx_variables_.end()) {
    return iter_ns->second.get(index);
  }

  return EMPTY_VARIANT;
}

const Common::Variant& Transaction::getVariable(const std::string& ns,
                                                const std::string& name) const {
  auto index = engine_.getTxVariableIndex(ns, name);
  if (index.has_value()) {
    return getVariable(ns, index.value());
  } else {
    auto local_index = getLocalVariableIndex(ns, name);
    assert(local_index.has_value());
    if (local_index.has_value())
      [[likely]] { return getVariable(ns, local_index.value()); }
  }

  return EMPTY_VARIANT;
}

std::vector<std::pair<std::string_view, const Common::Variant*>>
Transaction::getVariables(const std::string& ns) const {
  std::vector<std::pair<std::string_view, const Common::Variant*>> results;
  const TxVariables* tx_vars = nullptr;
  size_t literal_key_size = 0;

  if (ns.empty())
    [[likely]] {
      tx_vars = &default_tx_variables_;
      literal_key_size = default_tx_literal_size_;
    }
  else {
    auto iter_ns = tx_variables_.find(ns);
    if (iter_ns == tx_variables_.end())
      [[unlikely]] { return results; }
    tx_vars = &iter_ns->second;
    auto iter_size = engine_.getTxVariableIndexSize().find(ns);
    if (iter_size != engine_.getTxVariableIndexSize().end()) {
      literal_key_size = iter_size->second;
    }
  }

  auto pushSlot = [&](size_t i, const Common::Variant* val) {
    if (i < literal_key_size) {
      results.emplace_back(engine_.getTxVariableIndexReverse(ns, i), val);
    } else {
      const size_t local_pos = i - tx_vars->literal_size_;
      if (local_pos < tx_vars->local_index_reverse_.size()) {
        results.emplace_back(tx_vars->local_index_reverse_[local_pos], val);
      }
    }
  };

  const size_t inline_count = static_cast<size_t>(std::popcount(tx_vars->present_bits_[0]) +
                                                  std::popcount(tx_vars->present_bits_[1]) +
                                                  std::popcount(tx_vars->present_bits_[2]));
  results.reserve(inline_count + tx_vars->overflow_.size());

  for (size_t w = 0; w < TxVariables::kInlineWords; ++w) {
    uint64_t bits = tx_vars->present_bits_[w];
    while (bits != 0) {
      const size_t idx = (w << 6) + static_cast<size_t>(std::countr_zero(bits));
      bits &= bits - 1;
      pushSlot(idx, &tx_vars->inline_vals_[idx].val);
    }
  }
  for (size_t k = 0; k < tx_vars->overflow_.size(); ++k) {
    const auto& variable = tx_vars->overflow_[k];
    if (!IS_EMPTY_VARIANT(variable)) {
      pushSlot(TxVariables::kInlineCapacity + k, &variable);
    }
  }
  return results;
}

int64_t Transaction::getVariablesCount(const std::string& ns) const {
  const TxVariables* tx_vars = nullptr;
  if (ns.empty())
    [[likely]] { tx_vars = &default_tx_variables_; }
  else {
    auto iter_ns = tx_variables_.find(ns);
    if (iter_ns != tx_variables_.end()) {
      tx_vars = &iter_ns->second;
    }
  }

  if (!tx_vars) {
    return 0;
  }

  int64_t count = static_cast<int64_t>(std::popcount(tx_vars->present_bits_[0]) +
                                       std::popcount(tx_vars->present_bits_[1]) +
                                       std::popcount(tx_vars->present_bits_[2]));
  for (const auto& variable : tx_vars->overflow_) {
    if (!IS_EMPTY_VARIANT(variable)) {
      ++count;
    }
  }
  return count;
}

bool Transaction::hasVariableSlow(const std::string& ns, size_t index) const {
  auto iter_ns = tx_variables_.find(ns);
  if (iter_ns == tx_variables_.end())
    [[unlikely]] { return false; }

  return iter_ns->second.has(index);
}

bool Transaction::hasVariable(const std::string& ns, const std::string& name) const {
  auto index = engine_.getTxVariableIndex(ns, name);
  if (index.has_value())
    [[likely]] { return index.has_value() && hasVariable(ns, index.value()); }
  else {
    auto local_index = getLocalVariableIndex(ns, name);
    assert(local_index.has_value());
    return local_index.has_value() && hasVariable(ns, local_index.value());
  }
}

void Transaction::setCapture(size_t index, std::string_view value) {
  if (index < max_capture_size)
    [[likely]] {
      if (captured_.size() <= index) {
        captured_.resize(index + 1);
      }
      captured_[index] = value;
      rule_dirty_flags_ |= kDirtyCaptured;
    }
}

std::string_view Transaction::getCapture(size_t index) const {
  // assert(index < matched_size_);
  if (index < captured_.size())
    [[likely]] { return captured_[index]; }
  else {
    WGE_LOG_WARN("The index of captured string is out of range. index: {}, captured size: {}",
                 index, captured_.size());
    return "";
  }
}

void Transaction::pushMatchedVariable(const Variable::VariableBase* variable,
                                      RuleChainIndexType rule_chain_index,
                                      const Common::EvaluateElement& original_value,
                                      const Common::EvaluateElement& transformed_value,
                                      std::string_view captured_value,
                                      TransformList&& transform_list) {
  assert(rule_chain_index >= -1);
  const size_t idx = static_cast<size_t>(rule_chain_index + 1);
  if (idx >= matched_variables_.size()) {
    matched_variables_.resize(idx + 1);
  }
  auto& variables = matched_variables_[idx];
  variables.emplace_back(variable, original_value, transformed_value, captured_value,
                         std::move(transform_list));
  rule_dirty_flags_ |= kDirtyMatchedVars;

  if (IS_EMPTY_VARIANT(variables.back().transformed_value_.variant_))
    [[unlikely]] {
      auto& transform_value = variables.back().transformed_value_;
      auto& orig_value = variables.back().original_value_;
      transform_value.variant_ = orig_value.variant_;
      transform_value.variable_sub_name_ = orig_value.variable_sub_name_;
    }
}

void Transaction::pushMatchedVariable(const Variable::VariableBase* variable,
                                      RuleChainIndexType rule_chain_index,
                                      const Common::EvaluateElement& original_value,
                                      const Common::EvaluateElement& transformed_value,
                                      std::string_view captured_value,
                                      const TransformList& transform_list) {
  assert(rule_chain_index >= -1);
  const size_t idx = static_cast<size_t>(rule_chain_index + 1);
  if (idx >= matched_variables_.size()) {
    matched_variables_.resize(idx + 1);
  }
  auto& variables = matched_variables_[idx];
  variables.emplace_back(variable, original_value, transformed_value, captured_value,
                         transform_list);
  rule_dirty_flags_ |= kDirtyMatchedVars;

  if (IS_EMPTY_VARIANT(variables.back().transformed_value_.variant_))
    [[unlikely]] {
      auto& transform_value = variables.back().transformed_value_;
      auto& orig_value = variables.back().original_value_;
      transform_value.variant_ = orig_value.variant_;
      transform_value.variable_sub_name_ = orig_value.variable_sub_name_;
    }
}

void Transaction::removeRule(
    const std::array<std::unordered_set<const Rule*>, PHASE_TOTAL>& rules) {
  // Sets the rule remove flags
  for (RulePhaseType phase = current_phase_; phase <= PHASE_TOTAL; ++phase) {
    auto& rule_set = rules[phase - 1];
    if (rule_set.empty())
      [[likely]] { continue; }

    // For performance reasons, we use a flag array that is the same size as the rules array to
    // mark the rules that need to be removed.
    auto& rule_remove_flag = rule_remove_flags_[phase - 1];
    if (rule_remove_flag.empty())
      [[unlikely]] { rule_remove_flag.resize(engine_.rules(phase).size()); }

    // Mark the rules as removed
    for (auto& rule : rule_set) {
      assert(rule->index() != -1);
      rule_remove_flag[rule->index()] = true;
    }
  }
}

void Transaction::removeRuleTarget(
    const std::array<std::unordered_set<const Rule*>, PHASE_TOTAL>& rules,
    const std::vector<std::shared_ptr<Variable::VariableBase>>& variables) {
  // Sets the rule remove targets
  for (RulePhaseType phase = current_phase_; phase <= PHASE_TOTAL; ++phase) {
    auto& rule_set = rules[phase - 1];
    if (rule_set.empty())
      [[likely]] { continue; }

    for (auto& rule : rule_set) {
      assert(rule->index() != -1);
      auto& list = removed_rule_targets_[rule];
      for (auto& variable : variables) {
        list.emplace_back(variable->fullName());
      }
    }
  }

  if (current_rule_ != nullptr && !removed_rule_targets_.empty()) {
    auto it = removed_rule_targets_.find(current_rule_);
    current_rule_removed_targets_ = (it != removed_rule_targets_.end()) ? &it->second : nullptr;
  }
}

bool Transaction::isRuleTargetRemoved(const Rule* rule, Variable::FullName full_name) const {
  const RemovedTargetList* list = nullptr;
  if (rule == current_rule_)
    [[likely]] { list = current_rule_removed_targets_; }
  else if (!removed_rule_targets_.empty()) {
    auto it = removed_rule_targets_.find(rule);
    if (it != removed_rule_targets_.end()) {
      list = &it->second;
    }
  }

  if (!list)
    [[likely]] { return false; }

  for (const auto& removed : *list) {
    if (removed.main_name_ == full_name.main_name_ &&
        (removed.sub_name_.empty() || removed.sub_name_ == full_name.sub_name_))
      [[unlikely]] { return true; }
  }

  return false;
}

std::string_view Transaction::getMsgMacroExpanded() {
  if (current_rule_ && current_rule_->msgMacro()) {
    Wge::Common::EvaluateResults result;
    current_rule_->msgMacro()->evaluate(*this, result);
    if (!result.empty()) {
      WGE_LOG_TRACE("evaluate msg macro: {}", VISTIT_VARIANT_AS_STRING(result.front().variant_));
      if (IS_STRING_VIEW_VARIANT(result.front().variant_)) {
        return std::get<std::string_view>(result.front().variant_);
      }
    }
  }

  return "";
}

std::string_view Transaction::getLogDataMacroExpanded() {
  if (current_rule_ && current_rule_->logDataMacro()) {
    Wge::Common::EvaluateResults result;
    current_rule_->logDataMacro()->evaluate(*this, result);
    if (!result.empty()) {
      WGE_LOG_TRACE("evaluate logdata macro: {}",
                    VISTIT_VARIANT_AS_STRING(result.front().variant_));
      if (IS_STRING_VIEW_VARIANT(result.front().variant_)) {
        return std::get<std::string_view>(result.front().variant_);
      }
    }
  }

  return "";
}

std::string_view Transaction::getReplyMacroExpanded() {
  if (current_rule_ && current_rule_->replyMacro()) {
    Wge::Common::EvaluateResults result;
    current_rule_->replyMacro()->evaluate(*this, result);
    if (!result.empty()) {
      WGE_LOG_TRACE("evaluate reply macro: {}", VISTIT_VARIANT_AS_STRING(result.front().variant_));
      if (IS_STRING_VIEW_VARIANT(result.front().variant_)) {
        return std::get<std::string_view>(result.front().variant_);
      }
    }
  }

  return "";
}

std::string_view Transaction::getPersistentStorageKey(PersistentStorage::Storage::Type type) const {
  switch (persistent_storage_keys_[static_cast<size_t>(type)].index()) {
  case 1:
    return std::get<std::string>(persistent_storage_keys_[static_cast<size_t>(type)]);
  case 2: {
    const Macro::MacroBase* macro =
        std::get<const Macro::MacroBase*>(persistent_storage_keys_[static_cast<size_t>(type)]);
    Common::EvaluateResults result;
    macro->evaluate(*const_cast<Transaction*>(this), result);
    if (!result.empty() && IS_STRING_VIEW_VARIANT(result.front().variant_)) {
      return std::get<std::string_view>(result.front().variant_);
    }
  }
  default:
    return "";
  }
}

ParseXmlIntoArgsOption Transaction::getParseXmlIntoArgs() const {
  return parse_xml_into_args_.value_or(engine_.parseXmlIntoArgsOption());
}

std::string_view Transaction::getUniqueId() const {
  // We doesn't generate the unique id in the constructor, because the rules may be not use the
  // unique id any more, so we generate the unique id when the unique id is needed.
  // This is a lazy initialization, ant it's will be increased the performance.
  if (!unique_id_) {
    initUniqueId();
  }
  return *unique_id_;
}

void Transaction::initUniqueId() const {
  // Generate a unique id for the transaction.
  // Implementation is to use a millisecond timestamp, followed by a dot character ('.'), followed
  // by a random six-digit number.
  using namespace std::chrono;
  uint64_t timestamp =
      time_point_cast<std::chrono::milliseconds>(system_clock::now()).time_since_epoch().count();
  // Trivially destructible thread-local PRNG avoids glibc rand() global lock contention and does
  // not block shared-library unloading.
  thread_local uint64_t rng_state =
      static_cast<uint64_t>(
          steady_clock::now().time_since_epoch().count()) ^
      static_cast<uint64_t>(reinterpret_cast<uintptr_t>(&timestamp));
  // SplitMix64 step
  uint64_t z = (rng_state += 0x9e3779b97f4a7c15ULL);
  z = (z ^ (z >> 30)) * 0xbf58476d1ce4e5b9ULL;
  z = (z ^ (z >> 27)) * 0x94d049bb133111ebULL;
  z = z ^ (z >> 31);
  uint64_t random = (z % 900000ULL) + 100000ULL;
  unique_id_ = std::format("{}.{}", timestamp, random);
}

void Transaction::clearRuleDirtyState() {
  if (rule_dirty_flags_ & kDirtyCaptured) {
    captured_.clear();
  }
  if (rule_dirty_flags_ & kDirtyMatchedVars) {
    for (auto& vars : matched_variables_) {
      vars.clear();
    }
  }
  if (rule_dirty_flags_ & kDirtyMatchedOP) {
    for (auto& trees : matched_optrees_) {
      trees.clear();
    }
  }
  if (rule_dirty_flags_ & kDirtyMatchedVP) {
    for (auto& trees : matched_vptrees_) {
      trees.clear();
    }
  }
  if (rule_dirty_flags_ & kDirtyRefs) {
    tx_references_.clear();
  }
  rule_dirty_flags_ = 0;
}

uint32_t Transaction::checkGateBucketsNonEmpty(uint32_t bucket_mask) const {
  using Gate = Engine::PhaseRuleGate;
  uint32_t non_empty = 0;
  while (bucket_mask != 0) {
    const uint8_t b = static_cast<uint8_t>(std::countr_zero(bucket_mask));
    bucket_mask &= bucket_mask - 1;
    const uint32_t bbit = 1U << b;

    bool has_data = true;
    switch (b) {
    case Gate::kBucketArgsGet:
    case Gate::kBucketArgsGetNames:
      has_data = !request_line_info_.query_params_.getLinked().empty();
      break;
    case Gate::kBucketArgsPost:
    case Gate::kBucketArgsPostNames:
      if (!request_body_processor_.has_value()) {
        has_data = body_query_param_.has_value() && !body_query_param_->getLinked().empty();
      } else {
        switch (*request_body_processor_) {
        case BodyProcessorType::MultiPart:
          has_data = body_multi_part_.has_value() && !body_multi_part_->getNameValueLinked().empty();
          break;
        case BodyProcessorType::Json:
          has_data = body_json_.has_value() && !body_json_->getKeyValuesLinked().empty();
          break;
        default:
          has_data = body_query_param_.has_value() && !body_query_param_->getLinked().empty();
          break;
        }
      }
      break;
    case Gate::kBucketRequestCookies:
    case Gate::kBucketRequestCookiesNames:
      has_data = !getCookiesList().empty();
      break;
    case Gate::kBucketRequestHeaders:
    case Gate::kBucketRequestHeadersNames:
      has_data = (!extractor_.request_header_traversal_ && extractor_.request_header_find_) ||
                 !getRequestHeadersList().empty();
      break;
    case Gate::kBucketRequestBody:
      has_data = !request_body_.empty();
      break;
    case Gate::kBucketXml:
      has_data = body_xml_.has_value() &&
                 (!body_xml_->getTagValuesStr().empty() || !body_xml_->getTags().empty() ||
                  !body_xml_->getAttributes().empty());
      break;
    case Gate::kBucketFiles:
    case Gate::kBucketFilesNames:
      has_data = body_multi_part_.has_value() && !body_multi_part_->getNameFileNameLinked().empty();
      break;
    case Gate::kBucketMultipartPartHeaders:
      has_data = body_multi_part_.has_value() &&
                 (!body_multi_part_->getHeaders().empty() ||
                  !body_multi_part_->getNameValueLinked().empty());
      break;
    case Gate::kBucketResponseHeaders:
    case Gate::kBucketResponseHeadersNames:
      has_data = (!extractor_.response_header_traversal_ && extractor_.response_header_find_) ||
                 !getResponseHeadersList().empty();
      break;
    case Gate::kBucketResponseBody:
      has_data = !response_body_.empty();
      break;
    default:
      has_data = true;
      break;
    }

    if (has_data) {
      non_empty |= bbit;
    }
  }
  return non_empty;
}

void Transaction::computeGateBucketMask(uint8_t bucket, size_t& out_max_len,
                                        Common::ByteMask256& out_mask) const {
  using Gate = Engine::PhaseRuleGate;
  out_max_len = 0;
  out_mask = Common::ByteMask256{};

  auto accumulate = [&](std::string_view sv) {
    if (sv.size() > out_max_len) {
      out_max_len = sv.size();
    }
    if (!sv.empty()) {
      out_mask.orWith(getByteMask(sv));
    }
  };

  switch (bucket) {
  case Gate::kBucketArgsGet:
  case Gate::kBucketArgsGetNames: {
    const bool is_names = (bucket == Gate::kBucketArgsGetNames);
    for (const auto& [k, v] : request_line_info_.query_params_.getLinked()) {
      accumulate(is_names ? k : v);
    }
  } break;
  case Gate::kBucketArgsPost:
  case Gate::kBucketArgsPostNames: {
    const bool is_names = (bucket == Gate::kBucketArgsPostNames);
    const std::vector<std::pair<std::string_view, std::string_view>>* params = nullptr;
    if (request_body_processor_.has_value()) {
      switch (*request_body_processor_) {
      case BodyProcessorType::MultiPart:
        if (body_multi_part_.has_value()) {
          params = &body_multi_part_->getNameValueLinked();
        }
        break;
      case BodyProcessorType::Json:
        if (body_json_.has_value()) {
          params = &body_json_->getKeyValuesLinked();
        }
        break;
      default:
        if (body_query_param_.has_value()) {
          params = &body_query_param_->getLinked();
        }
        break;
      }
    } else if (body_query_param_.has_value()) {
      params = &body_query_param_->getLinked();
    }
    if (params) {
      for (const auto& [k, v] : *params) {
        accumulate(is_names ? k : v);
      }
    }
  } break;
  case Gate::kBucketRequestCookies:
  case Gate::kBucketRequestCookiesNames: {
    const bool is_names = (bucket == Gate::kBucketRequestCookiesNames);
    for (const auto& [k, v] : getCookiesList()) {
      accumulate(is_names ? k : v);
    }
  } break;
  case Gate::kBucketRequestHeaders:
  case Gate::kBucketRequestHeadersNames: {
    if (!extractor_.request_header_traversal_ && extractor_.request_header_find_)
      [[unlikely]] {
        out_max_len = std::numeric_limits<size_t>::max();
        out_mask.setAll();
        return;
      }
    const bool is_names = (bucket == Gate::kBucketRequestHeadersNames);
    for (const auto& [k, v] : getRequestHeadersList()) {
      accumulate(is_names ? k : v);
    }
  } break;
  case Gate::kBucketRequestFilename:
    accumulate(request_line_info_.relative_uri_);
    break;
  case Gate::kBucketRequestBasename:
    accumulate(request_line_info_.base_name_);
    break;
  case Gate::kBucketRequestUri:
    accumulate(request_line_info_.uri_);
    break;
  case Gate::kBucketRequestUriRaw:
    accumulate(request_line_info_.uri_raw_);
    break;
  case Gate::kBucketQueryString:
    accumulate(request_line_info_.query_);
    break;
  case Gate::kBucketRequestLine:
    accumulate(request_line_);
    break;
  case Gate::kBucketRequestMethod:
    accumulate(request_line_info_.method_);
    break;
  case Gate::kBucketRequestProtocol:
    accumulate(request_line_info_.protocol_);
    break;
  case Gate::kBucketRequestBody:
    accumulate(request_body_);
    break;
  case Gate::kBucketXml: {
    if (body_xml_.has_value()) {
      accumulate(body_xml_->getTagValuesStr());
      for (const auto& elem : body_xml_->getTags()) {
        accumulate(elem.second);
      }
      for (const auto& elem : body_xml_->getAttributes()) {
        accumulate(elem.second);
      }
    }
  } break;
  case Gate::kBucketFiles:
  case Gate::kBucketFilesNames: {
    if (body_multi_part_.has_value()) {
      const bool is_names = (bucket == Gate::kBucketFilesNames);
      for (const auto& [k, v] : body_multi_part_->getNameFileNameLinked()) {
        accumulate(is_names ? k : v);
      }
    }
  } break;
  case Gate::kBucketMultipartPartHeaders: {
    if (body_multi_part_.has_value()) {
      out_max_len = std::numeric_limits<size_t>::max();
      out_mask.setAll();
    }
  } break;
  case Gate::kBucketResponseHeaders:
  case Gate::kBucketResponseHeadersNames: {
    if (!extractor_.response_header_traversal_ && extractor_.response_header_find_)
      [[unlikely]] {
        out_max_len = std::numeric_limits<size_t>::max();
        out_mask.setAll();
        return;
      }
    const bool is_names = (bucket == Gate::kBucketResponseHeadersNames);
    for (const auto& [k, v] : getResponseHeadersList()) {
      accumulate(is_names ? k : v);
    }
  } break;
  case Gate::kBucketResponseBody:
    accumulate(response_body_);
    break;
  case Gate::kBucketResponseStatus:
    accumulate(response_line_info_.status_code_);
    break;
  case Gate::kBucketResponseProtocol:
    accumulate(response_line_info_.protocol_);
    break;
  default:
    out_max_len = std::numeric_limits<size_t>::max();
    out_mask.setAll();
    break;
  }
}

namespace {
inline uint8_t computeGateMaskTriggers(const Common::ByteMask256& m) {
  using Gate = Engine::PhaseRuleGate;
  static constexpr Common::ByteMask256 kNonSpaceWsMask{
      {(1ULL << '\t') | (1ULL << '\n') | (1ULL << '\v') | (1ULL << '\f') | (1ULL << '\r'), 0ULL,
       (1ULL << (0xA0 - 128)), 0ULL}};
  static constexpr Common::ByteMask256 kCmdLineSpaceMask{
      {(1ULL << '\t') | (1ULL << '\n') | (1ULL << '\v') | (1ULL << '\f') | (1ULL << '\r') |
           (1ULL << ',') | (1ULL << ';'),
       0ULL, (1ULL << (0xA0 - 128)), 0ULL}};
  uint8_t trig = 0;
  if (m.test('+')) {
    trig |= Gate::kTfAddSpaceOnPlus;
  }
  if (m.intersects(kNonSpaceWsMask)) {
    trig |= Gate::kTfAddSpaceOnWs;
  }
  if (m.intersects(kCmdLineSpaceMask)) {
    trig |= Gate::kTfAddSpaceOnCmdLine;
  }
  if (m.test('\\')) {
    trig |= Gate::kTfAddSlashOnBackslash;
  }
  if (m.test(0)) {
    trig |= Gate::kTfAddSpaceOnNull;
  }
  if ((m.test('/') || m.test('\\')) && m.test('*')) {
    trig |= Gate::kTfAddSpaceOnComment;
  }
  return trig;
}
} // namespace

void Transaction::initSingleHeaderGate(bool is_resp, uint32_t& out_present, size_t* out_max_len,
                                       Common::ByteMask256* out_mask,
                                       Common::ByteMask256* out_lower_mask, uint8_t* out_triggers,
                                       RulePhaseType phase) const {
  const auto& gate = engine_.phaseGate(phase);
  out_present = 0;
  const auto& target_names = is_resp ? gate.single_resp_headers_ : gate.single_req_headers_;
  const bool has_traversal = is_resp ? static_cast<bool>(extractor_.response_header_traversal_)
                                     : static_cast<bool>(extractor_.request_header_traversal_);
  const bool has_find = is_resp ? static_cast<bool>(extractor_.response_header_find_)
                                : static_cast<bool>(extractor_.request_header_find_);
  if (!has_traversal && has_find)
    [[unlikely]] {
      const size_t n = target_names.size();
      out_present = (n >= 32) ? ~0U : ((1U << n) - 1U);
      for (size_t i = 0; i < n; ++i) {
        out_max_len[i] = std::numeric_limits<size_t>::max();
        out_mask[i].setAll();
        out_lower_mask[i].setAll();
        out_triggers[i] = 0xFF;
      }
      return;
    }

  const HeaderList& hdrs = is_resp ? getResponseHeadersList() : getRequestHeadersList();
  for (const auto& [k, v] : hdrs) {
    const int8_t idx = gate.lookupSingleHeader(k, is_resp);
    if (idx < 0) {
      continue;
    }
    const uint32_t bit = 1U << static_cast<uint8_t>(idx);
    if ((out_present & bit) == 0) {
      out_present |= bit;
      out_max_len[idx] = v.size();
      out_mask[idx] = v.empty() ? Common::ByteMask256{} : getByteMask(v);
    } else {
      if (v.size() > out_max_len[idx]) {
        out_max_len[idx] = v.size();
      }
      if (!v.empty()) {
        out_mask[idx].orWith(getByteMask(v));
      }
    }
  }

  uint32_t present_bits = out_present;
  while (present_bits != 0) {
    const uint8_t idx = static_cast<uint8_t>(std::countr_zero(present_bits));
    present_bits &= present_bits - 1;
    out_lower_mask[idx] = out_mask[idx].foldAsciiUpperToLower();
    out_triggers[idx] = computeGateMaskTriggers(out_mask[idx]);
  }
}

inline bool Transaction::process(RulePhaseType phase) {
  if (engine_.config().rule_engine_option_ == EngineConfig::Option::Off)
    [[unlikely]] { return true; }

  current_phase_ = phase;

  // Skip the phase that is allowed
  assert(phase >= 1 && phase <= PHASE_TOTAL);
  if (allow_phases_.test(phase - 1))
    [[unlikely]] { return true; }

  // Get the rules in the given phase
  const auto& rules = engine_.rules(phase);
  const size_t rule_count = rules.size();
  const Wge::Rule* default_action = engine_.defaultActions(phase);
  const bool check_budget = evaluation_budget_.enabled();
  if (check_budget && evaluation_budget_.isTripped())
    [[unlikely]] {
      stats_.budget_tripped = true;
      stats_.budget_trip_phase = evaluation_budget_.tripPhase();
      return !evaluation_budget_.shouldBlockOnTrip();
    }

  uint64_t local_evaluated = 0;
  uint64_t local_gated_skipped = 0;
  uint64_t local_fast_op_evals = 0;
  struct PhaseStatsGuard {
    Common::TransactionStats& stats;
    uint64_t& evaluated;
    uint64_t& gated_skipped;
    uint64_t& fast_op_evals;
    ~PhaseStatsGuard() {
      stats.rules_evaluated += evaluated;
      stats.rules_gated_skipped += gated_skipped;
      stats.operator_evals += fast_op_evals;
    }
  } stats_guard{stats_, local_evaluated, local_gated_skipped, local_fast_op_evals};

  using Gate = Engine::PhaseRuleGate;
  static constexpr uint8_t kDynamicTfMask =
      Gate::kTfAddSpaceOnPlus | Gate::kTfAddSpaceOnWs | Gate::kTfAddSpaceOnCmdLine |
      Gate::kTfAddSpaceOnComment | Gate::kTfAddSlashOnBackslash | Gate::kTfAddSpaceOnNull;

  const Gate& gate = engine_.phaseGate(phase);
  const bool use_gate = gate.enabled_;
  uint32_t empty_checked_buckets = 0;
  uint32_t non_empty_buckets = 0;
  uint32_t mask_computed_buckets = 0;
  uint32_t saved_body_proc_gen = body_processor_gen_;
  size_t bucket_max_len[Gate::kBucketCount];
  Common::ByteMask256 bucket_raw_mask[Gate::kBucketCount];
  Common::ByteMask256 bucket_lower_mask[Gate::kBucketCount];
  uint8_t bucket_triggers[Gate::kBucketCount];

  bool single_req_init = false;
  bool single_resp_init = false;
  uint32_t present_req_headers = 0;
  uint32_t present_resp_headers = 0;
  size_t single_req_max_len[Gate::kMaxSingleHeaders];
  Common::ByteMask256 single_req_mask[Gate::kMaxSingleHeaders];
  Common::ByteMask256 single_req_lower_mask[Gate::kMaxSingleHeaders];
  uint8_t single_req_triggers[Gate::kMaxSingleHeaders];
  size_t single_resp_max_len[Gate::kMaxSingleHeaders];
  Common::ByteMask256 single_resp_mask[Gate::kMaxSingleHeaders];
  Common::ByteMask256 single_resp_lower_mask[Gate::kMaxSingleHeaders];
  uint8_t single_resp_triggers[Gate::kMaxSingleHeaders];

  auto checkMaskAgainstRule = [&](size_t max_len, const Common::ByteMask256& raw_mask,
                                  const Common::ByteMask256& lower_mask, uint8_t triggers,
                                  const Gate::RuleGateInfo& info) -> bool {
    const uint8_t tf = info.transform_flags_;
    // Check bailout BEFORE min_len because t:utf8ToUnicode expands 2-4 byte UTF-8
    // sequences into 6-byte "%uXXXX" strings (increasing length).
    if ((tf & Gate::kTfHasBailout) &&
        raw_mask.intersects(gate.bailout_masks_[info.bailout_idx_])) {
      return true;
    }
    if (max_len < info.min_len_) {
      return false;
    }
    const Common::ByteMask256* req = gate.req_masks_.data() + info.mask_offset_;
    const uint8_t req_count = info.mask_count_;
    if ((tf & triggers & kDynamicTfMask) == 0)
      [[likely]] {
        const Common::ByteMask256& active_mask =
            (tf & Gate::kTfFoldLower) ? lower_mask : raw_mask;
        for (uint8_t k = 0; k < req_count; ++k) {
          if (!req[k].intersects(active_mask)) {
            return false;
          }
        }
        return true;
      }
    const uint8_t active_dyn = tf & triggers & kDynamicTfMask;
    Common::ByteMask256 eff_mask = (tf & Gate::kTfFoldLower) ? lower_mask : raw_mask;
    if (active_dyn & Gate::kTfAddSlashOnBackslash) {
      eff_mask.set('/');
    }
    if (active_dyn & (Gate::kTfAddSpaceOnPlus | Gate::kTfAddSpaceOnNull | Gate::kTfAddSpaceOnWs |
                      Gate::kTfAddSpaceOnCmdLine)) {
      eff_mask.set(' ');
    }
    if ((active_dyn & Gate::kTfAddSpaceOnComment) && eff_mask.test('/') && eff_mask.test('*')) {
      eff_mask.set(' ');
    }
    for (uint8_t k = 0; k < req_count; ++k) {
      if (!req[k].intersects(eff_mask)) {
        return false;
      }
    }
    return true;
  };

  // Traverse the rules and evaluate them
  auto& rule_remove_flag = rule_remove_flags_[phase - 1];
  for (size_t rule_idx = 0; rule_idx < rule_count;) {
    // Skip the rules that have been removed
    if (!rule_remove_flag.empty() && rule_remove_flag[rule_idx])
      [[unlikely]] {
        ++rule_idx;
        continue;
      }

    // Zero-startup-cost, sound empty-bucket + hot single-header + lazy ByteMask256 + TX fast gate
    if (use_gate) {
      if (body_processor_gen_ != saved_body_proc_gen)
        [[unlikely]] {
          empty_checked_buckets &= ~Gate::kBodyProcessorDependentBuckets;
          non_empty_buckets &= ~Gate::kBodyProcessorDependentBuckets;
          mask_computed_buckets &= ~Gate::kBodyProcessorDependentBuckets;
          saved_body_proc_gen = body_processor_gen_;
        }

      const auto& info = gate.rule_infos_[rule_idx];
      const uint8_t mode = info.mode_;
      if (mode != static_cast<uint8_t>(Gate::RuleGateMode::None)) {
        if (mode >= static_cast<uint8_t>(Gate::RuleGateMode::TxIntFast)) {
          // Direct non-virtual evaluation for single literal TX:<index> @eq/@lt/@le/@gt/@ge/@streq
          if (additional_cond_ == nullptr && removed_rule_targets_.empty())
            [[likely]] {
              bool matched = false;
              if (mode == static_cast<uint8_t>(Gate::RuleGateMode::TxIntFast)) {
                const auto& tx_info = gate.tx_int_gates_[info.mask_offset_];
                const Common::Variant& v = default_tx_variables_.get(tx_info.tx_index_);
                bool raw = false;
                if (IS_INT_VARIANT(v)) {
                  const int64_t lhs = std::get<int64_t>(v);
                  switch (tx_info.op_) {
                  case Gate::TxCmpOp::Lt:
                    raw = (lhs < tx_info.rhs_);
                    break;
                  case Gate::TxCmpOp::Le:
                    raw = (lhs <= tx_info.rhs_);
                    break;
                  case Gate::TxCmpOp::Gt:
                    raw = (lhs > tx_info.rhs_);
                    break;
                  case Gate::TxCmpOp::Ge:
                    raw = (lhs >= tx_info.rhs_);
                    break;
                  case Gate::TxCmpOp::Eq:
                    raw = (lhs == tx_info.rhs_);
                    break;
                  }
                }
                matched = raw ^ tx_info.is_not_;
              } else {
                const auto& tx_info = gate.tx_str_gates_[info.mask_offset_];
                const Common::Variant& v = default_tx_variables_.get(tx_info.tx_index_);
                const bool raw =
                    IS_STRING_VIEW_VARIANT(v) && (std::get<std::string_view>(v) == tx_info.rhs_);
                matched = raw ^ tx_info.is_not_;
              }

              if (!matched) {
                if (check_budget)
                  [[unlikely]] {
                    if (!evaluation_budget_.consume(1, static_cast<int8_t>(phase)))
                      [[unlikely]] {
                        stats_.budget_tripped = true;
                        stats_.budget_trip_phase = evaluation_budget_.tripPhase();
                        return !evaluation_budget_.shouldBlockOnTrip();
                      }
                  }
                if (rule_dirty_flags_ != 0)
                  [[unlikely]] { clearRuleDirtyState(); }
                ++local_evaluated;
                ++local_fast_op_evals;
                ++rule_idx;
                continue;
              }
            }
        } else {
          bool might_match = false;
          if (info.single_header_idx_ >= 0) {
            const uint8_t hidx = static_cast<uint8_t>(info.single_header_idx_);
            const uint32_t hbit = 1U << hidx;
            if (!info.is_resp_header_) {
              if (!single_req_init)
                [[unlikely]] {
                  initSingleHeaderGate(false, present_req_headers, single_req_max_len,
                                       single_req_mask, single_req_lower_mask, single_req_triggers,
                                       phase);
                  single_req_init = true;
                }
              if ((present_req_headers & hbit) != 0) {
                might_match =
                    (mode != static_cast<uint8_t>(Gate::RuleGateMode::ByteMask)) ||
                    checkMaskAgainstRule(single_req_max_len[hidx], single_req_mask[hidx],
                                         single_req_lower_mask[hidx], single_req_triggers[hidx],
                                         info);
              }
            } else {
              if (!single_resp_init)
                [[unlikely]] {
                  initSingleHeaderGate(true, present_resp_headers, single_resp_max_len,
                                       single_resp_mask, single_resp_lower_mask,
                                       single_resp_triggers, phase);
                  single_resp_init = true;
                }
              if ((present_resp_headers & hbit) != 0) {
                might_match =
                    (mode != static_cast<uint8_t>(Gate::RuleGateMode::ByteMask)) ||
                    checkMaskAgainstRule(single_resp_max_len[hidx], single_resp_mask[hidx],
                                         single_resp_lower_mask[hidx], single_resp_triggers[hidx],
                                         info);
              }
            }
          } else {
            const uint32_t unchecked = info.target_mask_ & ~empty_checked_buckets;
            if (unchecked != 0)
              [[unlikely]] {
                non_empty_buckets |= checkGateBucketsNonEmpty(unchecked);
                empty_checked_buckets |= unchecked;
              }

            uint32_t active_buckets = info.target_mask_ & non_empty_buckets;
            might_match = (active_buckets != 0);

            if (might_match && mode == static_cast<uint8_t>(Gate::RuleGateMode::ByteMask)) {
              might_match = false;
              while (active_buckets != 0) {
                const uint8_t b = static_cast<uint8_t>(std::countr_zero(active_buckets));
                active_buckets &= active_buckets - 1;
                const uint32_t bbit = 1U << b;

                if ((mask_computed_buckets & bbit) == 0)
                  [[unlikely]] {
                    computeGateBucketMask(b, bucket_max_len[b], bucket_raw_mask[b]);
                    bucket_lower_mask[b] = bucket_raw_mask[b].foldAsciiUpperToLower();
                    bucket_triggers[b] = computeGateMaskTriggers(bucket_raw_mask[b]);
                    mask_computed_buckets |= bbit;
                  }

                if (checkMaskAgainstRule(bucket_max_len[b], bucket_raw_mask[b],
                                         bucket_lower_mask[b], bucket_triggers[b], info)) {
                  might_match = true;
                  break;
                }
              }
            }
          }

          if (!might_match)
            [[likely]] {
              if (rule_dirty_flags_ != 0)
                [[unlikely]] { clearRuleDirtyState(); }
              ++local_gated_skipped;
              ++rule_idx;
              continue;
            }
        }
      }
    }

    setCurrentEvaluateRule(&rules[rule_idx]);
    assert(current_rule_->index() == static_cast<RuleIndexType>(rule_idx));

    // Clean the current captured and matched, there are:
    // TX.[0-99], MATCHED_VAR_NAME, MATCHED_VAR, MATCHED_VARS_NAMES, MATCHED_VARS, MATCHED_OPTREE,
    // MATCHED_VPTREE, and tx_references_.
    if (rule_dirty_flags_ != 0)
      [[unlikely]] { clearRuleDirtyState(); }

    if (check_budget)
      [[unlikely]] {
        if (!evaluation_budget_.consume(1, static_cast<int8_t>(phase)))
          [[unlikely]] {
            stats_.budget_tripped = true;
            stats_.budget_trip_phase = evaluation_budget_.tripPhase();
            return !evaluation_budget_.shouldBlockOnTrip();
          }
      }

    // Evaluate the rule
    ++local_evaluated;
    auto is_matched = current_rule_->evaluate(*this);

    if (check_budget && evaluation_budget_.isTripped())
      [[unlikely]] {
        stats_.budget_tripped = true;
        stats_.budget_trip_phase = evaluation_budget_.tripPhase();
        return !evaluation_budget_.shouldBlockOnTrip();
      }

    if (!is_matched || current_rule_->operators().empty())
      [[likely]] {
        ++rule_idx;
        continue;
      }

    // Log the matched rule
    if (log_callback_)
      [[likely]] {
        if (current_rule_->log()) {
          log_callback_(*current_rule_, log_user_data_);
        }
      }

    // Do the disruptive action
    if (engine_.config().rule_engine_option_ != EngineConfig::Option::DetectionOnly) {
      std::optional<bool> disruptive = doDisruptive(*current_rule_, default_action);
      if (disruptive.has_value()) {
        if (!disruptive.value()) {
          // Modify the response status code
          response_line_info_.status_code_ = current_rule_->status();
        }
        return disruptive.value();
      }
    }

    // Skip the rules if current rule that has a skip action or skipAfter action is matched
    int skip = current_rule_->skip();
    if (skip > 0)
      [[unlikely]] {
        const size_t step = static_cast<size_t>(skip) + 1;
        if (rule_count - rule_idx > step) {
          rule_idx += step;
        } else {
          rule_idx = rule_count;
        }
        continue;
      }

    // If skip and skipAfter are not set, then continue to the next rule
    ++rule_idx;
  }

  return true;
}

inline std::optional<size_t> Transaction::getLocalVariableIndex(const std::string& ns,
                                                                const std::string& key) const {
  const TxVariables* tx_vars = nullptr;
  if (ns.empty())
    [[likely]] { tx_vars = &default_tx_variables_; }
  else {
    auto iter_ns = tx_variables_.find(ns);
    if (iter_ns == tx_variables_.end())
      [[unlikely]] { return std::nullopt; }
    tx_vars = &iter_ns->second;
  }

  if (tx_vars->local_index_.empty())
    [[unlikely]] { return std::nullopt; }

  // The key is case insensitive; avoid heap allocation for short keys.
  constexpr size_t kStackKeySize = 64;
  if (key.size() <= kStackKeySize) {
    char stack_buf[kStackKeySize];
    for (size_t i = 0; i < key.size(); ++i) {
      stack_buf[i] =
          static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(key[i])));
    }
    auto iter = tx_vars->local_index_.find(std::string_view(stack_buf, key.size()));
    if (iter == tx_vars->local_index_.end())
      [[unlikely]] { return std::nullopt; }
    return iter->second;
  }

  std::string less_case_key;
  less_case_key.reserve(key.size());
  for (char c : key) {
    less_case_key.push_back(static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(c))));
  }

  auto iter = tx_vars->local_index_.find(less_case_key);
  if (iter == tx_vars->local_index_.end())
    [[unlikely]] { return std::nullopt; }

  return iter->second;
}

inline size_t Transaction::getOrCreateLocalVariableIndex(const std::string& ns,
                                                         const std::string& key) {
  TxVariables* tx_vars = nullptr;
  if (ns.empty())
    [[likely]] { tx_vars = &default_tx_variables_; }
  else {
    auto iter_ns = tx_variables_.find(ns);
    if (iter_ns == tx_variables_.end())
      [[unlikely]] {
        std::string less_case_key;
        less_case_key.reserve(key.size());
        for (char c : key) {
          less_case_key.push_back(
              static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(c))));
        }
        auto inserted_iter = tx_variables_.emplace(ns, TxVariables{}).first;
        const size_t new_index = inserted_iter->second.appendEmpty();
        inserted_iter->second.local_index_.emplace(less_case_key, new_index);
        inserted_iter->second.local_index_reverse_.emplace_back(std::move(less_case_key));
        return new_index;
      }
    tx_vars = &iter_ns->second;
  }

  constexpr size_t kStackKeySize = 64;
  if (key.size() <= kStackKeySize) {
    char stack_buf[kStackKeySize];
    for (size_t i = 0; i < key.size(); ++i) {
      stack_buf[i] =
          static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(key[i])));
    }
    std::string_view lower_sv(stack_buf, key.size());
    auto iter = tx_vars->local_index_.find(lower_sv);
    if (iter != tx_vars->local_index_.end())
      [[likely]] { return iter->second; }

    const size_t new_index = tx_vars->appendEmpty();
    std::string lower_str(lower_sv);
    tx_vars->local_index_.emplace(lower_str, new_index);
    tx_vars->local_index_reverse_.emplace_back(std::move(lower_str));
    return new_index;
  }

  std::string less_case_key;
  less_case_key.reserve(key.size());
  for (char c : key) {
    less_case_key.push_back(static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(c))));
  }

  auto iter = tx_vars->local_index_.find(less_case_key);
  if (iter == tx_vars->local_index_.end())
    [[unlikely]] {
      const size_t new_index = tx_vars->appendEmpty();
      tx_vars->local_index_.emplace(less_case_key, new_index);
      tx_vars->local_index_reverse_.emplace_back(std::move(less_case_key));
      return new_index;
    }

  return iter->second;
}

void Transaction::initCookiesList() const {
  if (cookies_list_.has_value())
    [[likely]] { return; }

  cookies_list_.emplace();

  auto parseCookieHeader = [&](std::string_view cookies) {
    size_t begin = 0;
    size_t end = 0;
    while (end != std::string_view::npos) {
      end = cookies.find(';', begin);
      auto cookie = cookies.substr(begin, end - begin);
      auto pos = cookie.find('=');
      if (pos != std::string_view::npos) {
        std::string_view key = Common::trim(cookie.substr(0, pos));
        std::string_view value = Common::trim(cookie.substr(pos + 1));
        cookies_list_->emplace_back(key, value);
      }
      begin = end + 1;
    }
  };

  // Fast path: if request_headers_list_ is already populated via traversal, scan it directly
  // without invoking request_header_find_("cookie") + vector allocation.
  if (request_headers_list_.has_value() && extractor_.request_header_traversal_) {
    for (const auto& [k, v] : *request_headers_list_) {
      if (k.size() == 6 &&
          (Common::asciiToLower(static_cast<unsigned char>(k[0])) == 'c') &&
          (Common::asciiToLower(static_cast<unsigned char>(k[1])) == 'o') &&
          (Common::asciiToLower(static_cast<unsigned char>(k[2])) == 'o') &&
          (Common::asciiToLower(static_cast<unsigned char>(k[3])) == 'k') &&
          (Common::asciiToLower(static_cast<unsigned char>(k[4])) == 'i') &&
          (Common::asciiToLower(static_cast<unsigned char>(k[5])) == 'e')) {
        parseCookieHeader(v);
      }
    }
    return;
  }

  if (!extractor_.request_header_find_) {
    return;
  }

  // Get the cookies from the request headers
  std::vector<std::string_view> result = extractor_.request_header_find_("cookie");
  for (auto& cookies : result) {
    parseCookieHeader(cookies);
  }
}

void Transaction::initCookies() const {
  if (cookies_.has_value())
    [[likely]] { return; }

  initCookiesList();
  cookies_.emplace();
  cookies_->reserve(cookies_list_->size());
  for (const auto& [key, value] : *cookies_list_) {
    cookies_->emplace(key, value);
  }
}

void Transaction::initRequestHeadersList() const {
  if (request_headers_list_.has_value())
    [[likely]] { return; }

  request_headers_list_.emplace();
  if (!extractor_.request_header_traversal_) {
    return;
  }

  request_headers_list_->reserve(extractor_.request_header_count_);
  extractor_.request_header_traversal_([this](std::string_view key, std::string_view value) {
    request_headers_list_->emplace_back(key, value);
    return true;
  });
}

void Transaction::initResponseHeadersList() const {
  if (response_headers_list_.has_value())
    [[likely]] { return; }

  response_headers_list_.emplace();
  if (!extractor_.response_header_traversal_) {
    return;
  }

  response_headers_list_->reserve(extractor_.response_header_count_);
  extractor_.response_header_traversal_([this](std::string_view key, std::string_view value) {
    response_headers_list_->emplace_back(key, value);
    return true;
  });
}

inline std::optional<bool> Transaction::doDisruptive(const Rule& rule, const Rule* default_action) {
  switch (rule.disruptive()) {
  case Rule::Disruptive::ALLOW: {
    // If used on its own, allow will affect the entire transaction, stopping processing of the
    // current phase but also skipping over all other phases apart from the logging phase. (The
    // logging phase is special; it is designed to always execute.)
    allow_phases_.set(0);
    allow_phases_.set(1);
    allow_phases_.set(2);
    allow_phases_.set(3);
    return true;
  } break;
  case Rule::Disruptive::ALLOW_PHASE: {
    // If used with parameter "phase", allow will cause the engine to stop processing the current
    // phase. Other phases will continue as normal.
    assert(rule.phase() >= 1 && rule.phase() <= PHASE_TOTAL);
    allow_phases_.set(rule.phase() - 1);
    return true;
  } break;
  case Rule::Disruptive::ALLOW_REQUEST: {
    // If used with parameter "request", allow will cause the engine to stop processing the current
    // phase. The next phase to be processed will be phase RESPONSE_HEADERS.
    allow_phases_.set(0);
    allow_phases_.set(1);
    return true;
  } break;
    [[likely]] case Rule::Disruptive::BLOCK : {
      // Performs the disruptive action defined by the previous SecDefaultAction.
      Rule::Disruptive disruptive =
          default_action ? default_action->disruptive() : Rule::Disruptive::PASS;
      switch (disruptive) {
      case Rule::Disruptive::ALLOW: {
        // If used on its own, allow will affect the entire transaction, stopping processing of the
        // current phase but also skipping over all other phases apart from the logging phase. (The
        // logging phase is special; it is designed to always execute.)
        allow_phases_.set(0);
        allow_phases_.set(1);
        allow_phases_.set(2);
        allow_phases_.set(3);
        return true;
      } break;
      case Rule::Disruptive::ALLOW_PHASE: {
        // If used with parameter "phase", allow will cause the engine to stop processing the
        // current phase. Other phases will continue as normal.
        assert(rule.phase() >= 1 && rule.phase() <= PHASE_TOTAL);
        allow_phases_.set(rule.phase() - 1);
        return true;
      } break;
      case Rule::Disruptive::ALLOW_REQUEST: {
        // If used with parameter "request", allow will cause the engine to stop processing the
        // current phase. The next phase to be processed will be phase RESPONSE_HEADERS.
        allow_phases_.set(0);
        allow_phases_.set(1);
        return true;
      } break;
      case Rule::Disruptive::BLOCK: {
        // Performs the disruptive action defined by the previous SecDefaultAction.
        // We do nothing here, and continue to the next rule.
      } break;
      case Rule::Disruptive::DENY:
      case Rule::Disruptive::DROP: {
        // Stops rule processing and intercepts transaction.
        return false;
      } break;
      case Rule::Disruptive::PASS: {
        // Continues processing with the next rule in spite of a successful match.
        // We do nothing here, and continue to the next rule.
      } break;
      case Rule::Disruptive::REDIRECT: {
        // Intercepts transaction by issuing an external (client-visible) redirection to the given
        // location..
        // FIXME(zhouyu 2025-03-28): implement the redirect action
        UNREACHABLE();
      } break;
      default:
        UNREACHABLE();
        break;
      }
    }
    break;
  case Rule::Disruptive::DENY:
  case Rule::Disruptive::DROP: {
    // Stops rule processing and intercepts transaction.
    return false;
  } break;
  case Rule::Disruptive::PASS: {
    // Continues processing with the next rule in spite of a successful match.
    // We do nothing here, and continue to the next rule.
  } break;
  case Rule::Disruptive::REDIRECT: {
    // Intercepts transaction by issuing an external (client-visible) redirection to the given
    // location..
    // FIXME(zhouyu 2025-03-28): implement the redirect action
    UNREACHABLE();
  } break;
  default:
    UNREACHABLE();
    break;
  }

  return std::nullopt;
}
} // namespace Wge