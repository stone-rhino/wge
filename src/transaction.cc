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
// To avoid the dynamic memory allocation, we allocate the memory for the variable vector in
// advance. We assume that the count of variable that the key of varabile contains macro is less
// than variable_key_with_macro_size.
constexpr size_t variable_key_with_macro_reserve = 16;
constexpr int max_capture_size = 100;

Transaction::Transaction(const Engine& engin, std::shared_ptr<Common::PropertyStore> property_store)
    : engine_(engin), property_store_(std::move(property_store)),
      evaluation_budget_(engin.evaluationBudget(), &engin.evaluationBudgetMetrics()) {
  if (!engine_.hasExtraTxNamespaces())
    [[likely]] {
      const size_t size = engine_.defaultTxVariableSize();
      if (size > 0) {
        default_tx_variables_.literal_size_ = size;
        default_tx_literal_size_ = size;
        default_tx_variables_.variables_.reserve(size + variable_key_with_macro_reserve);
        default_tx_variables_.variables_.resize(size);
      }
      return;
    }

  const auto& ns_sizes = engine_.getTxVariableIndexSize();
  if (ns_sizes.size() > 1)
    [[unlikely]] { tx_variables_.reserve(ns_sizes.size() - 1); }
  for (auto& [ns, size] : ns_sizes) {
    TxVariables& tx_var_info = ns.empty() ? default_tx_variables_ : tx_variables_[ns];
    tx_var_info.literal_size_ = size;
    if (ns.empty()) {
      default_tx_literal_size_ = size;
    }
    tx_var_info.variables_.reserve(size + variable_key_with_macro_reserve);
    tx_var_info.variables_.resize(size);
  }
}

Transaction::~Transaction() = default;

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
  // If request_line_ is empty, reconstruct it using method, URI, and version
  if (request_line_.empty()) {
    std::string request_line_buffer;
    request_line_buffer.reserve(method.size() + uri.size() + version.size() + 7);
    request_line_buffer += method;
    request_line_buffer += ' ';
    request_line_buffer += uri;
    request_line_buffer += " HTTP/";
    request_line_buffer += version;
    request_line_ = internString(std::move(request_line_buffer));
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
  request_line_info_.query_params_.init(request_line_info_.query_, string_pool_);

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

  // Set the request body processor
  if (extractor_.request_header_find_) {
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
    // The xml and json processor must be specified by the ctl action.
    // else if (content_type == "application/xml" || content_type == "text/xml") {
    //   request_body_processor_ = BodyProcessorType::Xml;
    // } else if (content_type == "application/json") {
    //   request_body_processor_ = BodyProcessorType::Json;
    // }
  }

  bool result = process(1);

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
      body_query_param_.init(request_body_, string_pool_);
    } break;
    case BodyProcessorType::MultiPart: {
      std::string_view content_type;
      if (extractor_.request_header_find_) {
        auto results = extractor_.request_header_find_("content-type");
        if (!results.empty()) {
          content_type = results.front();
        }
      }
      body_multi_part_.init(content_type, request_body_, engine_.config().upload_file_limit_);
    } break;
    case BodyProcessorType::Xml: {
      body_xml_.init(request_body_, string_pool_);
      auto option = getParseXmlIntoArgs();
      if (option != ParseXmlIntoArgsOption::Off) {
        body_query_param_.merge(body_xml_.getTags());
      }
      if (option == ParseXmlIntoArgsOption::OnlyArgs) {
        body_xml_.clear();
      }
    } break;
    case BodyProcessorType::Json: {
      body_json_.init(request_body_, string_pool_);
    } break;
    default: {
      UNREACHABLE();
    } break;
    }
  }

  bool result = process(2);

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
    auto& variables = iter_ns->second.variables_;
    assert(index < variables.size());
    if (index < variables.size()) {
      assert(!IS_EMPTY_VARIANT(value));
      variables[index] = value;
    }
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
    auto& variables = iter_ns->second.variables_;
    assert(index < variables.size());
    if (index < variables.size()) {
      assert(!IS_EMPTY_VARIANT(variables[index]));
      variables[index] = EMPTY_VARIANT;
    }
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
    auto& variables = iter_ns->second.variables_;
    assert(index < variables.size());
    if (index < variables.size()) {
      auto& variant = variables[index];
      if (IS_INT_VARIANT(variant))
        [[likely]] { variant = std::get<int64_t>(variant) + value; }
      else if (IS_EMPTY_VARIANT(variant)) {
        variant = value;
      }
    }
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
    auto& variables = iter_ns->second.variables_;
    assert(index < variables.size());
    if (index < variables.size()) {
      return variables[index];
    }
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

  const auto& variables = tx_vars->variables_;
  results.reserve(variables.size());
  for (size_t i = 0; i < variables.size(); ++i) {
    const auto& variable = variables[i];
    if (!IS_EMPTY_VARIANT(variable)) {
      if (i < literal_key_size) {
        results.emplace_back(engine_.getTxVariableIndexReverse(ns, i), &variable);
      } else {
        const size_t local_pos = i - tx_vars->literal_size_;
        if (local_pos < tx_vars->local_index_reverse_.size()) {
          results.emplace_back(tx_vars->local_index_reverse_[local_pos], &variable);
        }
      }
    }
  }
  return results;
}

int64_t Transaction::getVariablesCount(const std::string& ns) const {
  int64_t count = 0;
  const TxVariables* tx_vars = nullptr;
  if (ns.empty())
    [[likely]] { tx_vars = &default_tx_variables_; }
  else {
    auto iter_ns = tx_variables_.find(ns);
    if (iter_ns != tx_variables_.end()) {
      tx_vars = &iter_ns->second;
    }
  }

  if (tx_vars) {
    for (auto& variable : tx_vars->variables_) {
      if (!IS_EMPTY_VARIANT(variable)) {
        ++count;
      }
    }
  }
  return count;
}

bool Transaction::hasVariableSlow(const std::string& ns, size_t index) const {
  auto iter_ns = tx_variables_.find(ns);
  if (iter_ns == tx_variables_.end())
    [[unlikely]] { return false; }

  assert(index < iter_ns->second.variables_.size());
  return index < iter_ns->second.variables_.size() &&
         !IS_EMPTY_VARIANT(iter_ns->second.variables_[index]);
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
        has_data = !body_query_param_.getLinked().empty();
      } else {
        switch (*request_body_processor_) {
        case BodyProcessorType::MultiPart:
          has_data = !body_multi_part_.getNameValueLinked().empty();
          break;
        case BodyProcessorType::Json:
          has_data = !body_json_.getKeyValuesLinked().empty();
          break;
        default:
          has_data = !body_query_param_.getLinked().empty();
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
      has_data = !body_xml_.getTagValuesStr().empty() || !body_xml_.getTags().empty() ||
                 !body_xml_.getAttributes().empty();
      break;
    case Gate::kBucketFiles:
    case Gate::kBucketFilesNames:
      has_data = !body_multi_part_.getNameFileNameLinked().empty();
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
    const std::vector<std::pair<std::string_view, std::string_view>>* params =
        &body_query_param_.getLinked();
    if (request_body_processor_.has_value()) {
      switch (*request_body_processor_) {
      case BodyProcessorType::MultiPart:
        params = &body_multi_part_.getNameValueLinked();
        break;
      case BodyProcessorType::Json:
        params = &body_json_.getKeyValuesLinked();
        break;
      default:
        break;
      }
    }
    for (const auto& [k, v] : *params) {
      accumulate(is_names ? k : v);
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
    accumulate(body_xml_.getTagValuesStr());
    for (const auto& elem : body_xml_.getTags()) {
      accumulate(elem.second);
    }
    for (const auto& elem : body_xml_.getAttributes()) {
      accumulate(elem.second);
    }
  } break;
  case Gate::kBucketFiles:
  case Gate::kBucketFilesNames: {
    const bool is_names = (bucket == Gate::kBucketFilesNames);
    for (const auto& [k, v] : body_multi_part_.getNameFileNameLinked()) {
      accumulate(is_names ? k : v);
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
    [[unlikely]] { return !evaluation_budget_.shouldBlockOnTrip(); }

  using Gate = Engine::PhaseRuleGate;
  static constexpr Common::ByteMask256 kNonSpaceWsMask{
      {(1ULL << '\t') | (1ULL << '\n') | (1ULL << '\v') | (1ULL << '\f') | (1ULL << '\r'), 0ULL,
       (1ULL << (0xA0 - 128)), 0ULL}};
  static constexpr Common::ByteMask256 kCmdLineSpaceMask{
      {(1ULL << '\t') | (1ULL << '\n') | (1ULL << '\v') | (1ULL << '\f') | (1ULL << '\r') |
           (1ULL << ',') | (1ULL << ';'),
       0ULL, (1ULL << (0xA0 - 128)), 0ULL}};

  const Gate& gate = engine_.phaseGate(phase);
  const bool use_gate = gate.enabled_;
  uint32_t empty_checked_buckets = 0;
  uint32_t non_empty_buckets = 0;
  uint32_t mask_computed_buckets = 0;
  uint32_t saved_body_proc_gen = body_processor_gen_;
  size_t bucket_max_len[Gate::kBucketCount];
  Common::ByteMask256 bucket_raw_mask[Gate::kBucketCount];

  // Traverse the rules and evaluate them
  auto& rule_remove_flag = rule_remove_flags_[phase - 1];
  for (size_t rule_idx = 0; rule_idx < rule_count;) {
    // Skip the rules that have been removed
    if (!rule_remove_flag.empty() && rule_remove_flag[rule_idx])
      [[unlikely]] {
        ++rule_idx;
        continue;
      }

    // Zero-startup-cost, sound empty-bucket + lazy ByteMask256 prefilter gating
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
        const uint32_t unchecked = info.target_mask_ & ~empty_checked_buckets;
        if (unchecked != 0)
          [[unlikely]] {
            non_empty_buckets |= checkGateBucketsNonEmpty(unchecked);
            empty_checked_buckets |= unchecked;
          }

        uint32_t active_buckets = info.target_mask_ & non_empty_buckets;
        bool might_match = (active_buckets != 0);

        if (might_match && mode == static_cast<uint8_t>(Gate::RuleGateMode::ByteMask)) {
          might_match = false;
          const uint8_t tf = info.transform_flags_;
          const Common::ByteMask256* bailout =
              (tf & Gate::kTfHasBailout) ? &gate.bailout_masks_[info.bailout_idx_] : nullptr;
          const Common::ByteMask256* req = gate.req_masks_.data() + info.mask_offset_;
          const uint8_t req_count = info.mask_count_;
          const size_t min_len = info.min_len_;

          while (active_buckets != 0) {
            const uint8_t b = static_cast<uint8_t>(std::countr_zero(active_buckets));
            active_buckets &= active_buckets - 1;
            const uint32_t bbit = 1U << b;

            if ((mask_computed_buckets & bbit) == 0)
              [[unlikely]] {
                computeGateBucketMask(b, bucket_max_len[b], bucket_raw_mask[b]);
                mask_computed_buckets |= bbit;
              }

            const Common::ByteMask256& raw_mask = bucket_raw_mask[b];
            // Check bailout BEFORE min_len because t:utf8ToUnicode expands 2-4 byte UTF-8
            // sequences into 6-byte "%uXXXX" strings (increasing length).
            if (bailout && raw_mask.intersects(*bailout)) {
              might_match = true;
              break;
            }

            if (bucket_max_len[b] < min_len) {
              continue;
            }

            bool bucket_ok = true;
            if (tf == 0 || tf == Gate::kTfHasBailout) {
              for (uint8_t k = 0; k < req_count; ++k) {
                if (!req[k].intersects(raw_mask)) {
                  bucket_ok = false;
                  break;
                }
              }
            } else {
              Common::ByteMask256 eff_mask = raw_mask;
              if ((tf & Gate::kTfAddSlashOnBackslash) && raw_mask.test('\\')) {
                eff_mask.set('/');
              }
              if ((tf & Gate::kTfAddSpaceOnPlus) && raw_mask.test('+')) {
                eff_mask.set(' ');
              }
              if ((tf & Gate::kTfAddSpaceOnNull) && raw_mask.test(0)) {
                eff_mask.set(' ');
              }
              if ((tf & Gate::kTfAddSpaceOnWs) && raw_mask.intersects(kNonSpaceWsMask)) {
                eff_mask.set(' ');
              }
              if ((tf & Gate::kTfAddSpaceOnCmdLine) && raw_mask.intersects(kCmdLineSpaceMask)) {
                eff_mask.set(' ');
              }
              if ((tf & Gate::kTfAddSpaceOnComment) && eff_mask.test('/') && eff_mask.test('*')) {
                eff_mask.set(' ');
              }
              if (tf & Gate::kTfFoldLower) {
                eff_mask = eff_mask.foldAsciiUpperToLower();
              }
              for (uint8_t k = 0; k < req_count; ++k) {
                if (!req[k].intersects(eff_mask)) {
                  bucket_ok = false;
                  break;
                }
              }
            }

            if (bucket_ok) {
              might_match = true;
              break;
            }
          }
        }

        if (!might_match)
          [[likely]] {
            if (rule_dirty_flags_ != 0)
              [[unlikely]] { clearRuleDirtyState(); }
            ++rule_idx;
            continue;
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
        if (!evaluation_budget_.consume(1))
          [[unlikely]] { return !evaluation_budget_.shouldBlockOnTrip(); }
      }

    // Evaluate the rule
    auto is_matched = current_rule_->evaluate(*this);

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
        inserted_iter->second.local_index_.emplace(less_case_key, 0);
        inserted_iter->second.local_index_reverse_.emplace_back(std::move(less_case_key));
        inserted_iter->second.variables_.emplace_back();
        return 0;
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

    auto& variables = tx_vars->variables_;
    const size_t new_index = variables.size();
    std::string lower_str(lower_sv);
    tx_vars->local_index_.emplace(lower_str, new_index);
    tx_vars->local_index_reverse_.emplace_back(std::move(lower_str));
    variables.emplace_back();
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
      auto& variables = tx_vars->variables_;
      const size_t new_index = variables.size();
      tx_vars->local_index_.emplace(less_case_key, new_index);
      tx_vars->local_index_reverse_.emplace_back(std::move(less_case_key));
      variables.emplace_back();
      return new_index;
    }

  return iter->second;
}

void Transaction::initCookiesList() const {
  if (cookies_list_.has_value())
    [[likely]] { return; }

  cookies_list_.emplace();

  if (!extractor_.request_header_find_) {
    return;
  }

  // Get the cookies from the request headers
  std::vector<std::string_view> result = extractor_.request_header_find_("cookie");

  // Parse the cookies into a contiguous vector
  for (auto& cookies : result) {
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