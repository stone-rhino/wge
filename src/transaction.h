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
#pragma once

#include <algorithm>
#include <array>
#include <bit>
#include <cstring>
#include <forward_list>
#include <functional>
#include <memory>
#include <optional>
#include <string_view>
#include <type_traits>
#include <unordered_map>
#include <unordered_set>
#include <variant>
#include <vector>

#include <absl/container/inlined_vector.h>
#include <boost/unordered/unordered_flat_map.hpp>
#include <boost/unordered/unordered_flat_set.hpp>

#include "common/empty_string.h"
#include "common/evaluate_result.h"
#include "common/property_store.h"
#include "common/property_tree.h"
#include "common/ragel/json.h"
#include "common/ragel/multi_part.h"
#include "common/ragel/query_param.h"
#include "common/ragel/xml.h"
#include "common/regex_prefilter.h"
#include "common/variant.h"
#include "config.h"
#include "http_extractor.h"
#include "macro/macro_base.h"
#include "persistent_storage/storage.h"
#include "variable/full_name.h"

namespace Wge {
class Engine;

class Rule;

namespace Variable {
class VariableBase;
} // namespace Variable

namespace Transformation {
class TransformBase;
} // namespace Transformation

class Transaction final {
  friend class Engine;

protected:
  Transaction(const Engine& engin, std::shared_ptr<Common::PropertyStore> property_store);

public:
  ~Transaction();

  /**
   * Reset all per-request transaction state so this Transaction instance can be reused across
   * requests (e.g. in Envoy worker-thread pools) with zero heap reallocations and identical
   * semantics to a fresh Engine::makeTransaction().
   */
  void reset();

public:
  // The connection info
  // At the ProcessConnection method, we store the downstream ip, downstream port, upstream ip, and
  // upstream port.
  struct ConnectionInfo {
    std::string_view downstream_ip_;
    std::string_view upstream_ip_;
    short downstream_port_{0};
    short upstream_port_{0};
  };

  // The request line info
  // At the ProcessUri method, we will parse the request line and store the method, path, query,
  // protocol, and version.
  struct RequestLineInfo {
    std::string_view method_;
    std::string_view uri_raw_;
    std::string_view uri_;
    std::string_view relative_uri_;
    std::string_view query_;
    std::string_view protocol_;
    std::string_view version_;
    std::string_view base_name_;
    Common::Ragel::QueryParam query_params_;
  };

  struct ResponseLineInfo {
    std::string_view status_code_;
    std::string_view protocol_;
  };

  using TransformList = absl::InlinedVector<const Transformation::TransformBase*, 4>;

  // For the MATCHED_VAR_NAME, MATCHED_VAR, MATCHED_VARS_NAMES, MATCHED_VARS
  struct MatchedVariable {
    // The matched variable
    const Variable::VariableBase* variable_;

    // The original value of the matched variable
    Common::EvaluateElement original_value_;

    // The transformed value of the matched variable
    Common::EvaluateElement transformed_value_;

    // The captured value of the matched variable
    std::string_view captured_value_;

    // The list of transformations that applied to the matched variable
    TransformList transform_list_;

    MatchedVariable(const Variable::VariableBase* variable,
                    const Common::EvaluateElement& original_value,
                    const Common::EvaluateElement& transformed_value,
                    std::string_view captured_value, TransformList&& transform_list)
        : variable_(variable), original_value_(original_value),
          transformed_value_(transformed_value), captured_value_(captured_value),
          transform_list_(std::move(transform_list)) {}

    MatchedVariable(const Variable::VariableBase* variable,
                    const Common::EvaluateElement& original_value,
                    const Common::EvaluateElement& transformed_value,
                    std::string_view captured_value, const TransformList& transform_list)
        : variable_(variable), original_value_(original_value),
          transformed_value_(transformed_value), captured_value_(captured_value),
          transform_list_(transform_list) {}
  };

  // Zero-allocation 64-set x 2-way (128-slot) generation-stamped inline memoization cache for
  // transformations. Default-constructed string_view (data() == nullptr) caches a no-op/failed
  // transformation; non-null string_view caches the interned transformed value.
  class InlineTransformCache {
  public:
    static constexpr size_t kSetBits = 6;
    static constexpr size_t kSets = 1ULL << kSetBits;
    static constexpr size_t kSlots = kSets * 2;

    inline bool find(const char* data, uint64_t size_and_id, std::string_view& out_value) const {
      const size_t base = setIndex(data, size_and_id) << 1;
      const uint16_t gen = cur_gen_;
      if (slot_gen_[base] == gen && keys_data_[base] == data &&
          keys_size_id_[base] == size_and_id)
        [[likely]] {
          out_value = values_[base].sv;
          return true;
        }
      if (slot_gen_[base + 1] == gen && keys_data_[base + 1] == data &&
          keys_size_id_[base + 1] == size_and_id) {
        out_value = values_[base + 1].sv;
        return true;
      }
      return false;
    }

    inline void insert(const char* data, uint64_t size_and_id, std::string_view value) {
      const size_t set = setIndex(data, size_and_id);
      const size_t base = set << 1;
      const uint16_t gen = cur_gen_;
      size_t slot;
      if (slot_gen_[base] != gen) {
        slot = base;
      } else if (slot_gen_[base + 1] != gen) {
        slot = base + 1;
      } else {
        const uint64_t bit = 1ULL << set;
        const size_t victim = (victim_bits_ & bit) ? 1U : 0U;
        victim_bits_ ^= bit;
        slot = base + victim;
      }
      slot_gen_[slot] = gen;
      keys_data_[slot] = data;
      keys_size_id_[slot] = size_and_id;
      std::construct_at(&values_[slot].sv, value);
    }

    inline void reset() {
      if (++cur_gen_ == 0)
        [[unlikely]] {
          std::memset(slot_gen_, 0, sizeof(slot_gen_));
          cur_gen_ = 1;
        }
      victim_bits_ = 0;
    }

  private:
    static inline size_t setIndex(const char* data, uint64_t size_and_id) {
      uint64_t h =
          (static_cast<uint64_t>(reinterpret_cast<uintptr_t>(data)) * 0x9e3779b97f4a7c15ULL) ^
          (size_and_id * 0xbf58476d1ce4e5b9ULL);
      return static_cast<size_t>(h >> (64 - kSetBits));
    }

    union StringViewSlot {
      uint8_t uninit;
      std::string_view sv;
      StringViewSlot() {}
    };

    // Only slot_gen_ (256B), cur_gen_ (2B), and victim_bits_ (8B) are initialized in ctor.
    uint16_t slot_gen_[kSlots]{};
    uint16_t cur_gen_{1};
    uint64_t victim_bits_{0};
    const char* keys_data_[kSlots];
    uint64_t keys_size_id_[kSlots];
    StringViewSlot values_[kSlots];
  };

  using TransformCache = InlineTransformCache;
  using HeaderList = absl::InlinedVector<std::pair<std::string_view, std::string_view>, 16>;
  using CookieList = absl::InlinedVector<std::pair<std::string_view, std::string_view>, 8>;

  /**
   * The log callback
   * @param rule the reference to the matched rule.
   * @param user_data the user data pointer.
   */
  using LogCallback = void (*)(const Rule& rule, void* user_data);

  /**
   * The additional condition callback
   * @param rule the reference to the matched rule.
   * @param variable the reference to the variable.
   * @param value the value of the variable.
   * @param user_data the user data pointer.
   * @return true if the additional condition is matched, false otherwise.
   */
  using AdditionalCondCallback = bool (*)(const Rule& rule, const Variable::VariableBase& variable,
                                          std::string_view value, void* user_data);
  // Process the transaction
public:
  /**
   * Process the connection info.
   * @param downstream_ip the downstream ip.
   * @param downstream_port the downstream port.
   * @param upstream_ip the upstream ip.
   * @param upstream_port the upstream port.
   */
  void processConnection(std::string_view downstream_ip, short downstream_port,
                         std::string_view upstream_ip, short upstream_port);

  /**
   * Process the uri info.
   * @param request_line the request line. include method, path, query, protocol, version.
   * E.g. GET / HTTP/1.1
   */
  void processUri(std::string_view request_line);

  /**
   * Process the uri info.
   * @param uri the uri. E.g. /hello/world
   * @param method the method. E.g. GET
   * @param version the version. E.g. 1.1
   */
  void processUri(std::string_view uri, std::string_view method, std::string_view version);

  /**
   * Process the request headers.
   * @param request_header_find the header find function.
   * @param request_header_traversal the header traversal function.
   * @param request_header_count the count of the headers.
   * @param log_callback the log callback. if the rule is matched, the log_callback will be called.
   * @param log_user_data the user data pointer for the log callback.
   * @param additional_cond an "AND" logic based on the original logic of the rule, only if both
   * match successfully is the final result true.
   * @param additional_cond_user_data the user data pointer for the additional condition callback.
   * @return true if the request is safe, false otherwise that means need to deny the request.
   */
  bool processRequestHeaders(HeaderFind request_header_find,
                             HeaderTraversal request_header_traversal, size_t request_header_count,
                             LogCallback log_callback = nullptr, void* log_user_data = nullptr,
                             AdditionalCondCallback additional_cond = nullptr,
                             void* additional_cond_user_data = nullptr);

  /**
   * Process the request body.
   * @param body the request body.
   * @param log_callback the log callback. if the rule is matched, the log_callback will be called.
   * @param log_user_data the user data pointer for the log callback.
   * @param additional_cond an "AND" logic based on the original logic of the rule, only if both
   * match successfully is the final result true.
   * @param additional_cond_user_data the user data pointer for the additional condition callback.
   * @return true if the request is safe, false otherwise that means need to deny the request.
   */
  bool processRequestBody(std::string_view body, LogCallback log_callback = nullptr,
                          void* log_user_data = nullptr,
                          AdditionalCondCallback additional_cond = nullptr,
                          void* additional_cond_user_data = nullptr);

  /**
   * Process the response headers.
   * @param status_code the status code of the response. E.g. 200
   * @param protocol the protocol of the response. E.g. HTTP/1.1
   * @param response_header_find the header find function.
   * @param response_header_traversal the header traversal function.
   * @param response_header_count the count of the headers.
   * @param log_callback the log callback. if the rule is matched, the log_callback will be called.
   * @param log_user_data the user data pointer for the log callback.
   * @param additional_cond an "AND" logic based on the original logic of the rule, only if both
   * match successfully is the final result true.
   * @param additional_cond_user_data the user data pointer for the additional condition callback.
   * @return true if the request is safe, false otherwise that means need to deny the request.
   */
  bool processResponseHeaders(std::string_view status_code, std::string_view protocol,
                              HeaderFind response_header_find,
                              HeaderTraversal response_header_traversal,
                              size_t response_header_count, LogCallback log_callback = nullptr,
                              void* log_user_data = nullptr,
                              AdditionalCondCallback additional_cond = nullptr,
                              void* additional_cond_user_data = nullptr);

  /**
   * Process the response body.
   * @param body the response body.
   * @param log_callback the log callback. if the rule is matched, the log_callback will be called.
   * @param log_user_data the user data pointer for the log callback.
   * @param additional_cond an "AND" logic based on the original logic of the rule, only if both
   * match successfully is the final result true.
   * @param additional_cond_user_data the user data pointer for the additional condition callback.
   * @return true if the request is safe, false otherwise that means need to deny the request.
   */
  bool processResponseBody(std::string_view body, LogCallback log_callback = nullptr,
                           void* log_user_data = nullptr,
                           AdditionalCondCallback additional_cond = nullptr,
                           void* additional_cond_user_data = nullptr);

  // Http transaction data
public:
  const HttpExtractor& httpExtractor() const { return extractor_; }
  const ConnectionInfo& getConnectionInfo() const { return connection_info_; }
  std::string_view getRequestLine() const { return request_line_; }
  const RequestLineInfo& getRequestLineInfo() const { return request_line_info_; }
  std::string_view getRequestBody() const { return request_body_; }
  std::string_view getResponseBody() const { return response_body_; }
  const ResponseLineInfo& getResponseLineInfo() const { return response_line_info_; }
  const Common::Ragel::QueryParam& getBodyQueryParam() const {
    if (body_query_param_.has_value())
      [[unlikely]] { return *body_query_param_; }
    static const Common::Ragel::QueryParam kEmpty;
    return kEmpty;
  }
  const Common::Ragel::MultiPart& getBodyMultiPart() const {
    if (body_multi_part_.has_value())
      [[unlikely]] { return *body_multi_part_; }
    static const Common::Ragel::MultiPart kEmpty;
    return kEmpty;
  }
  const Common::Ragel::Xml& getBodyXml() const {
    if (body_xml_.has_value())
      [[unlikely]] { return *body_xml_; }
    static const Common::Ragel::Xml kEmpty;
    return kEmpty;
  }
  const Common::Ragel::Json& getBodyJson() const {
    if (body_json_.has_value())
      [[unlikely]] { return *body_json_; }
    static const Common::Ragel::Json kEmpty;
    return kEmpty;
  }
  const std::string& getReqBodyErrorMsg() const { return req_body_error_msg_; }
  const std::unordered_multimap<std::string_view, std::string_view>& getCookies() const {
    initCookies();
    return *cookies_;
  }
  const CookieList& getCookiesList() const {
    initCookiesList();
    return *cookies_list_;
  }
  const HeaderList& getRequestHeadersList() const {
    initRequestHeadersList();
    return *request_headers_list_;
  }
  const HeaderList& getResponseHeadersList() const {
    initResponseHeadersList();
    return *response_headers_list_;
  }
  std::vector<std::pair<size_t, size_t>>& getRxMatchScratch() { return rx_match_scratch_; }
  Common::EvaluateResults& getRuleEvalScratch() { return rule_eval_scratch_; }
  const Common::ByteMask256& getByteMask(std::string_view subject) const {
    if (subject.empty())
      [[unlikely]] {
        static constexpr Common::ByteMask256 kEmptyMask{};
        return kEmptyMask;
      }
    const size_t slot = ((reinterpret_cast<uintptr_t>(subject.data()) * 0x9e3779b97f4a7c15ULL) ^
                         (subject.size() * 0xbf58476d1ce4e5b9ULL)) >>
                        (64 - kByteMaskCacheBits);
    const uint16_t gen = byte_mask_cur_gen_;
    if (byte_mask_gen_[slot] != gen || byte_mask_keys_[slot] != subject.data() ||
        byte_mask_sizes_[slot] != subject.size())
      [[unlikely]] {
        byte_mask_gen_[slot] = gen;
        byte_mask_keys_[slot] = subject.data();
        byte_mask_sizes_[slot] = subject.size();
        std::construct_at(&byte_mask_vals_[slot].val, Common::ByteMask256::compute(subject));
      }
    return byte_mask_vals_[slot].val;
  }

  // Current evaluation state
public:
  const Engine& getEngine() const { return engine_; }
  RulePhaseType getCurrentPhase() const { return current_phase_; }
  const Rule* getCurrentEvaluateRule() const { return current_rule_; }
  void setCurrentEvaluateRule(const Rule* rule) {
    current_rule_ = rule;
    if (removed_rule_targets_.empty() || rule == nullptr)
      [[likely]] { current_rule_removed_targets_ = nullptr; }
    else {
      auto it = removed_rule_targets_.find(rule);
      current_rule_removed_targets_ =
          (it != removed_rule_targets_.end()) ? &it->second : nullptr;
    }
  }
  bool currentRuleHasRemovedTargets() const { return current_rule_removed_targets_ != nullptr; }

  /**
   * Create or update a variable in the transient transaction collection.
   *
   * Used for create a variable that the key of the variable can be evaluated at parse time. E.g.
   * tx.foo=1. In the Example, the key is literal string "foo", and we can calculate the index of
   * the variable by the order of the key in the collection. This solution is more efficient than
   * the other solution that the key is a macro that only can be evaluated at runtime. Because we
   * must calculate the hash value of the key every time when we want to get the variable.
   * @param ns the variable namespace.
   * @param index the index of the variable.
   * @param value the value of the variable.
   */
  void setVariable(const std::string& ns, size_t index, const Common::Variant& value) {
    if (ns.empty())
      [[likely]] {
        default_tx_variables_.set(index, value);
        return;
      }
    setVariableSlow(ns, index, value);
  }

  /**
   * Create or update a variable in the transient transaction collection.
   *
   * Used for create a variable that the key of the variable can't be evaluated at parse time.
   * Such as tx.%{tx.foo}=1. In the Example, the key is a macro that only can be evaluated at
   * runtime. Because we must calculate the hash value of the key every time when we want to get the
   * variable, this solution is less efficient than the other solution that the key is a literal
   * string.
   * @param ns the variable namespace.
   * @param name the name of the variable.
   * @param value the value of the variable.
   */
  void setVariable(const std::string& ns, std::string&& name, const Common::Variant& value);

  /**
   * Remove a variable from the transient transaction collection
   *
   * Used for remove a variable that the key of the variable can be evaluated at parse time.
   * Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param index the index of the variable.
   */
  void removeVariable(const std::string& ns, size_t index) {
    if (ns.empty())
      [[likely]] {
        default_tx_variables_.remove(index);
        return;
      }
    removeVariableSlow(ns, index);
  }

  /**
   * Remove a variable from the transient transaction collection
   *
   * Used for remove a variable that the key of the variable can't be evaluated at parse time.
   * Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param name the name of the variable.
   * @note This method only used in the test. An efficient and rational design should not call this
   * method in the worker thread.
   */
  void removeVariable(const std::string& ns, const std::string& name);

  /**
   * Increase the value of a variable in the transient transaction collection
   *
   * Used for increase the value of a variable that the key of the variable can be evaluated at
   * parse time. Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param index the index of the variable.
   * @param value the int64_t value to increase.
   */
  void increaseVariable(const std::string& ns, size_t index, int64_t value = 1) {
    if (ns.empty())
      [[likely]] {
        default_tx_variables_.increase(index, value);
        return;
      }
    increaseVariableSlow(ns, index, value);
  }

  /**
   * Increase the value of a variable in the transient transaction collection
   *
   * Used for increase the value of a variable that the key of the variable can't be evaluated at
   * parse time. Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param name the name of the variable.
   * @param value the int64_t value to increase.
   */
  void increaseVariable(const std::string& ns, const std::string& name, int64_t value = 1);

  /**
   * Get the value of a variable in the transient transaction collection
   *
   * Used for get the value of a variable that the key of the variable can be evaluated at parse
   * time. Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param index the index of the variable.
   * @return the value of the variable. if the variable does not exist, return an empty variant.
   */
  const Common::Variant& getVariable(const std::string& ns, size_t index) const {
    if (ns.empty())
      [[likely]] { return default_tx_variables_.get(index); }
    return getVariableSlow(ns, index);
  }

  /**
   * Get the value of a variable in the transient transaction collection
   *
   * Used for get the value of a variable that the key of the variable can't be evaluated at parse
   * time. Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param name the name of the variable.
   * @return the value of the variable. if the variable does not exist, return an empty variant.
   */
  const Common::Variant& getVariable(const std::string& ns, const std::string& name) const;

  /**
   * Get the variables that the value is not empty in the transient transaction collection.
   * @param ns the variable namespace.
   * @return the variables. the first element is the name of the variable, and the second element is
   * the value of the variable.
   */
  std::vector<std::pair<std::string_view, const Common::Variant*>>
  getVariables(const std::string& ns) const;

  /**
   * Get the count of the variables, which the value is not empty in the transient transaction
   * collection.
   * @param ns the variable namespace.
   * @return the count of the variables.
   */
  int64_t getVariablesCount(const std::string& ns) const;

  /**
   * Check if the variable exists in the transient transaction collection
   *
   * Used for check if the variable exists that the key of the variable can be evaluated at parse
   * time. Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param index the index of the variable.
   * @return true if the variable exists, false otherwise.
   */
  bool hasVariable(const std::string& ns, size_t index) const {
    if (ns.empty())
      [[likely]] { return default_tx_variables_.has(index); }
    return hasVariableSlow(ns, index);
  }

  /**
   * Check if the variable exists in the transient transaction collection
   *
   * Used for check if the variable exists that the key of the variable can't be evaluated at
   * parse time. Please refer to the createVariable method for more details.
   * @param ns the variable namespace.
   * @param name the name of the variable.
   * @return true if the variable exists, false otherwise.
   */
  bool hasVariable(const std::string& ns, const std::string& name) const;

  /**
   * Set the captured string that is captured by the operator.
   * @param index the index of the matched string. The range is [0, 99].
   * @param value the matched value
   * @note the maximum number of matched strings is 100. if greater than 100, the value will be
   * ignored.
   */
  void setCapture(size_t index, std::string_view value);

  /**
   * Get the captured string that is captured by the operator.
   * @param index the index of the matched string.the range is [0, 99].
   * @return the matched string.
   */
  std::string_view getCapture(size_t index) const;

  /**
   * Add a matched variable.
   * Use for MATCHED_VAR, MATCHED_VARS, MATCHED_VAR_NAME, MATCHED_VARS_NAMES.
   * @param variable the matched variable.
   * @param rule_chain_index the chain index of the rule that matched this variable.
   * @param original_value the original value of the matched variable.
   * @param transformed_value the transformed value of the matched variable.
   * @param captured_value the captured value of the matched variable.
   * @param transform_list the list of transformations that applied to the matched variable.
   * @param result the result of the matched variable.
   */
  void pushMatchedVariable(const Variable::VariableBase* variable,
                           RuleChainIndexType rule_chain_index,
                           const Common::EvaluateElement& original_value,
                           const Common::EvaluateElement& transformed_value,
                           std::string_view captured_value, TransformList&& transform_list);

  void pushMatchedVariable(const Variable::VariableBase* variable,
                           RuleChainIndexType rule_chain_index,
                           const Common::EvaluateElement& original_value,
                           const Common::EvaluateElement& transformed_value,
                           std::string_view captured_value, const TransformList& transform_list);

  /**
   * Add a matched operator property tree node.
   * Use for MATCHED_OPTREE.
   * @param rule_chain_index the chain index of the rule that matched this node
   * @param optree the matched operator property tree node.
   */
  void pushMatchedOPTree(RuleChainIndexType rule_chain_index, const Common::PropertyTree* optree) {
    assert(rule_chain_index >= -1);
    const size_t idx = static_cast<size_t>(rule_chain_index + 1);
    if (idx >= matched_optrees_.size()) {
      matched_optrees_.resize(idx + 1);
    }
    matched_optrees_[idx].emplace_back(optree);
    rule_dirty_flags_ |= kDirtyMatchedOP;
  }

  /**
   * Add a matched variable property tree node.
   * Use for MATCHED_VPTREE.
   * @param rule_chain_index the chain index of the rule that matched this node
   * @param vptree the matched variable property tree node.
   */
  void pushMatchedVPTree(RuleChainIndexType rule_chain_index, const Common::PropertyTree* vptree) {
    assert(rule_chain_index >= -1);
    const size_t idx = static_cast<size_t>(rule_chain_index + 1);
    if (idx >= matched_vptrees_.size()) {
      matched_vptrees_.resize(idx + 1);
    }
    matched_vptrees_[idx].emplace_back(vptree);
    rule_dirty_flags_ |= kDirtyMatchedVP;
  }

  /**
   * Get the matched variables(MATCHED_VAR, MATCHED_VARS, MATCHED_VAR_NAME, MATCHED_VARS_NAMES).
   * @return the matched variables.
   */
  const std::vector<MatchedVariable>& getMatchedVariables(int rule_chain_index) const {
    if (rule_chain_index >= -1) {
      const size_t idx = static_cast<size_t>(rule_chain_index + 1);
      if (idx < matched_variables_.size()) {
        return matched_variables_[idx];
      }
    }

    static const std::vector<MatchedVariable> empty_vector;
    return empty_vector;
  }

  /**
   * Get the matched operator property tree nodes(MATCHED_OPTREE).
   * @return the matched operator property tree nodes.
   */
  const std::vector<const Common::PropertyTree*>& getMatchedOPTrees(int rule_chain_index) const {
    if (rule_chain_index >= -1) {
      const size_t idx = static_cast<size_t>(rule_chain_index + 1);
      if (idx < matched_optrees_.size()) {
        return matched_optrees_[idx];
      }
    }

    static const std::vector<const Common::PropertyTree*> empty_vector;
    return empty_vector;
  }

  /**
   * Get the matched variable property tree nodes(MATCHED_VPTREE).
   * @return the matched variable property tree nodes.
   */
  const std::vector<const Common::PropertyTree*>& getMatchedVPTrees(int rule_chain_index) const {
    if (rule_chain_index >= -1) {
      const size_t idx = static_cast<size_t>(rule_chain_index + 1);
      if (idx < matched_vptrees_.size()) {
        return matched_vptrees_[idx];
      }
    }

    static const std::vector<const Common::PropertyTree*> empty_vector;
    return empty_vector;
  }

  /**
   * Clear the matched variables(MATCHED_VAR, MATCHED_VARS, MATCHED_VAR_NAME, MATCHED_VARS_NAMES).
   * @param start_rule_chain_index the start chain index of the rule.
   * @param end_rule_chain_index the end chain index of the rule. (exclusive)
   */
  void clearMatchedVariables(int start_rule_chain_index, int end_rule_chain_index) {
    if ((rule_dirty_flags_ & kDirtyMatchedVars) == 0) {
      return;
    }
    for (int i = std::max(start_rule_chain_index, -1); i < end_rule_chain_index; ++i) {
      const size_t idx = static_cast<size_t>(i + 1);
      if (idx < matched_variables_.size()) {
        matched_variables_[idx].clear();
      }
    }
  }

  /**
   * Clear the matched operator property tree nodes(MATCHED_OPTREE).
   * @param start_rule_chain_index the start chain index of the rule.
   * @param end_rule_chain_index the end chain index of the rule. (exclusive)
   */
  void clearMatchedOPTrees(int start_rule_chain_index, int end_rule_chain_index) {
    if ((rule_dirty_flags_ & kDirtyMatchedOP) == 0) {
      return;
    }
    for (int i = std::max(start_rule_chain_index, -1); i < end_rule_chain_index; ++i) {
      const size_t idx = static_cast<size_t>(i + 1);
      if (idx < matched_optrees_.size()) {
        matched_optrees_[idx].clear();
      }
    }
  }

  /**
   * Clear the matched variable property tree nodes(MATCHED_VPTREE).
   * @param start_rule_chain_index the start chain index of the rule.
   * @param end_rule_chain_index the end chain index of the rule. (exclusive)
   */
  void clearMatchedVPTrees(int start_rule_chain_index, int end_rule_chain_index) {
    if ((rule_dirty_flags_ & kDirtyMatchedVP) == 0) {
      return;
    }
    for (int i = std::max(start_rule_chain_index, -1); i < end_rule_chain_index; ++i) {
      const size_t idx = static_cast<size_t>(i + 1);
      if (idx < matched_vptrees_.size()) {
        matched_vptrees_[idx].clear();
      }
    }
  }

  /**
   * Set a reference(matched property tree) variable
   * @param name the name of the reference variable.
   * @param reference the const pointer to the property tree.
   */
  void setReference(const std::string& name, const Common::PropertyTree* reference) {
    tx_references_[name] = reference;
    rule_dirty_flags_ |= kDirtyRefs;
  }

  /**
   * Get a reference variable
   * @param name the name of the reference variable.
   * @return the const pointer to the property tree. nullptr if the reference variable does not
   * exist.
   */
  const Common::PropertyTree* getReference(const std::string& name) const {
    auto iter = tx_references_.find(name);
    if (iter != tx_references_.end()) {
      return iter->second;
    }
    return nullptr;
  }

  /**
   * Clear all reference variables
   */
  void clearReferences() { tx_references_.clear(); }

  /**
   * Remove the rule.
   * The rule will be removed from the transaction instance, and the rule will not be evaluated. The
   * other transaction instances running in parallel will be unaffected.
   * @param rules the rules that will be removed.
   */
  void removeRule(const std::array<std::unordered_set<const Rule*>, PHASE_TOTAL>& rules);

  /**
   * Remove the rule's target.
   * The rule's target will be removed from the transaction instance, and the rule will not be
   * evaluated. The other transaction instances running in parallel will be unaffected.
   * @param rule the rule that will be remove target.
   * @param variables the variables that will be removed.
   */
  void removeRuleTarget(const std::array<std::unordered_set<const Rule*>, PHASE_TOTAL>& rules,
                        const std::vector<std::shared_ptr<Variable::VariableBase>>& variables);

  /**
   * Check if the rule's target is removed.
   * @param rule the rule that will be checked.
   * @param full_name the variable that specify by full name will be checked.
   * @return true if the rule's target is removed, false otherwise.
   */
  bool hasRuleTargetRemoved() const { return !removed_rule_targets_.empty(); }
  bool isRuleTargetRemoved(const Rule* rule, Variable::FullName full_name) const;

  /**
   * Get the message macro expanded of current matched rule.
   * @return the message macro expanded of current matched rule.
   */
  std::string_view getMsgMacroExpanded();

  /**
   * Get the log data macro expanded of current matched rule.
   * @return the log data macro expanded of current matched rule.
   */
  std::string_view getLogDataMacroExpanded();

  /**
   * Get the reply macro expanded of current matched rule.
   * @return the reply macro expanded of current matched rule.
   */
  std::string_view getReplyMacroExpanded();

  TransformCache& getTransformCache() { return transform_cache_; }

  std::string_view getPersistentStorageKey(PersistentStorage::Storage::Type type) const;

  void setPersistentStorageKey(PersistentStorage::Storage::Type type, const std::string& key) {
    persistent_storage_keys_[static_cast<size_t>(type)] = key;
  }

  void setPersistentStorageKey(PersistentStorage::Storage::Type type, const Macro::MacroBase* key) {
    persistent_storage_keys_[static_cast<size_t>(type)] = key;
  }

  // Configuration options by ctl action
public:
  void setRequestBodyProcessor(BodyProcessorType type) {
    request_body_processor_ = type;
    ++body_processor_gen_;
  }
  BodyProcessorType getRequestBodyProcessor() const { return *request_body_processor_; }
  void setParseXmlIntoArgs(ParseXmlIntoArgsOption option) { parse_xml_into_args_ = option; }
  ParseXmlIntoArgsOption getParseXmlIntoArgs() const;

public:
  std::string_view getUniqueId() const;
  Common::EvaluationBudget& evaluationBudget() { return evaluation_budget_; }
  const Common::EvaluationBudget& evaluationBudget() const { return evaluation_budget_; }
  const Common::TransactionStats& stats() const { return stats_; }
  Common::TransactionStats& mutableStats() { return stats_; }
  bool isInterrupted() const noexcept { return is_interrupted_; }
  bool isAntiDosTriggered() const noexcept {
    return request_line_info_.query_params_.isParamLimitExceeded() ||
           (body_query_param_.has_value() && body_query_param_->isParamLimitExceeded()) ||
           (body_multi_part_.has_value() && body_multi_part_->isPartLimitExceeded()) ||
           (body_xml_.has_value() && body_xml_->isDepthLimitExceeded());
  }
  AdditionalCondCallback getAdditionalCond() const { return additional_cond_; }
  void* getAdditionalCondUserdata() const { return additional_cond_user_data_; }

  /**
   * Intern a string into the string pool.
   * @param str the string to be interned.
   * @return the string view of the interned string.
   */
  std::string_view internString(std::string&& str) {
    const size_t sz = str.size();
    if (sz == 0) {
      return EMPTY_STRING;
    }
    if (string_arena_used_ + sz <= sizeof(string_arena_))
      [[likely]] {
        char* dst = string_arena_ + string_arena_used_;
        ::memcpy(dst, str.data(), sz);
        string_arena_used_ += sz;
        return std::string_view(dst, sz);
      }
    string_pool_.emplace_front(std::move(str));
    return string_pool_.front();
  }

  const Common::PropertyTree* propertyTree() {
    if (property_store_) {
      return &property_store_->getPropertyTree();
    }
    return nullptr;
  }

private:
  void setVariableSlow(const std::string& ns, size_t index, const Common::Variant& value);
  void removeVariableSlow(const std::string& ns, size_t index);
  void increaseVariableSlow(const std::string& ns, size_t index, int64_t value);
  const Common::Variant& getVariableSlow(const std::string& ns, size_t index) const;
  bool hasVariableSlow(const std::string& ns, size_t index) const;
  void initUniqueId() const;
  inline bool process(RulePhaseType phase);
  void clearRuleDirtyState();
  uint32_t checkGateBucketsNonEmpty(uint32_t bucket_mask) const;
  void computeGateBucketMask(uint8_t bucket, size_t& out_max_len,
                             Common::ByteMask256& out_mask) const;
  void initSingleHeaderGate(bool is_resp, uint32_t& out_present, size_t* out_max_len,
                            Common::ByteMask256* out_mask, Common::ByteMask256* out_lower_mask,
                            uint8_t* out_triggers, RulePhaseType phase) const;
  inline std::optional<size_t> getLocalVariableIndex(const std::string& ns,
                                                     const std::string& key) const;
  inline size_t getOrCreateLocalVariableIndex(const std::string& ns, const std::string& key);
  void initCookiesList() const;
  void initCookies() const;
  void initRequestHeadersList() const;
  void initResponseHeadersList() const;
  inline void flushEngineMetrics();
  inline std::optional<bool> doDisruptive(const Rule& rule, const Rule* default_action);

  // Http transaction data
private:
  HttpExtractor extractor_;
  ConnectionInfo connection_info_;
  std::string_view request_line_;
  RequestLineInfo request_line_info_;
  ResponseLineInfo response_line_info_;
  std::string_view request_body_;
  std::string_view response_body_;
  std::optional<Common::Ragel::QueryParam> body_query_param_;
  std::optional<Common::Ragel::MultiPart> body_multi_part_;
  std::optional<Common::Ragel::Xml> body_xml_;
  std::optional<Common::Ragel::Json> body_json_;
  std::string req_body_error_msg_;
  mutable std::optional<std::unordered_multimap<std::string_view, std::string_view>> cookies_;
  mutable std::optional<CookieList> cookies_list_;
  mutable std::optional<HeaderList> request_headers_list_;
  mutable std::optional<HeaderList> response_headers_list_;
  std::vector<std::pair<size_t, size_t>> rx_match_scratch_;
  Common::EvaluateResults rule_eval_scratch_;

  static constexpr size_t kByteMaskCacheBits = 6;
  static constexpr size_t kByteMaskCacheSize = 1ULL << kByteMaskCacheBits;
  union ByteMaskSlot {
    uint8_t uninit;
    Common::ByteMask256 val;
    ByteMaskSlot() {}
  };
  // Generation-stamped 64-slot byte-mask cache: only 128B of slot generations zeroed in ctor,
  // and O(1) generation bump in reset().
  mutable uint16_t byte_mask_gen_[kByteMaskCacheSize]{};
  mutable uint16_t byte_mask_cur_gen_{1};
  mutable const char* byte_mask_keys_[kByteMaskCacheSize];
  mutable size_t byte_mask_sizes_[kByteMaskCacheSize];
  mutable ByteMaskSlot byte_mask_vals_[kByteMaskCacheSize];

  // Current evaluation state
private:
  const Engine& engine_;
  RulePhaseType current_phase_{1};
  const Rule* current_rule_{nullptr};

  struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
    size_t operator()(const std::string& s) const noexcept {
      return std::hash<std::string_view>{}(s);
    }
  };
  struct TransparentStringEqual {
    using is_transparent = void;
    bool operator()(std::string_view a, std::string_view b) const noexcept { return a == b; }
  };

  struct TxVariables {
    static_assert(std::is_trivially_copyable_v<Common::Variant> &&
                  std::is_trivially_destructible_v<Common::Variant>);
    static constexpr size_t kInlineWords = 3; // 192 inline slots (covers OWASP CRS literal TX vars)
    static constexpr size_t kInlineCapacity = kInlineWords * 64;

    union VariantSlot {
      uint8_t uninit;
      Common::Variant val;
      VariantSlot() {}
    };

    // Only present_bits_ (24B) is zeroed in ctor; inline_vals_ (4.6KB) is lazily populated.
    uint64_t present_bits_[kInlineWords]{0, 0, 0};
    size_t literal_size_{0};
    size_t total_size_{0};
    VariantSlot inline_vals_[kInlineCapacity];
    std::vector<Common::Variant> overflow_;
    boost::unordered_flat_map<std::string, size_t, TransparentStringHash, TransparentStringEqual>
        local_index_;
    std::vector<std::string> local_index_reverse_;

    inline void initLiteralSize(size_t size) {
      literal_size_ = size;
      total_size_ = size;
      if (size > kInlineCapacity)
        [[unlikely]] { overflow_.resize(size - kInlineCapacity); }
    }

    inline void resetToLiteralSize() {
      present_bits_[0] = 0;
      present_bits_[1] = 0;
      present_bits_[2] = 0;
      total_size_ = literal_size_;
      if (!overflow_.empty())
        [[unlikely]] {
          const size_t target_overflow =
              (literal_size_ > kInlineCapacity) ? (literal_size_ - kInlineCapacity) : 0;
          overflow_.assign(target_overflow, EMPTY_VARIANT);
        }
      if (!local_index_.empty())
        [[unlikely]] {
          local_index_.clear();
          local_index_reverse_.clear();
        }
    }

    inline size_t appendEmpty() {
      const size_t idx = total_size_++;
      if (idx >= kInlineCapacity)
        [[unlikely]] { overflow_.emplace_back(); }
      return idx;
    }

    inline bool has(size_t index) const {
      assert(index < total_size_);
      if (index < kInlineCapacity)
        [[likely]] {
          return index < total_size_ &&
                 (present_bits_[index >> 6] & (1ULL << (index & 63))) != 0;
        }
      const size_t ov = index - kInlineCapacity;
      return ov < overflow_.size() && !IS_EMPTY_VARIANT(overflow_[ov]);
    }

    inline const Common::Variant& get(size_t index) const {
      assert(index < total_size_);
      if (index < kInlineCapacity)
        [[likely]] {
          if (index < total_size_ && (present_bits_[index >> 6] & (1ULL << (index & 63))) != 0) {
            return inline_vals_[index].val;
          }
          return EMPTY_VARIANT;
        }
      const size_t ov = index - kInlineCapacity;
      if (ov < overflow_.size()) {
        return overflow_[ov];
      }
      return EMPTY_VARIANT;
    }

    inline void set(size_t index, const Common::Variant& value) {
      assert(index < total_size_);
      assert(!IS_EMPTY_VARIANT(value));
      if (index < kInlineCapacity)
        [[likely]] {
          if (index < total_size_)
            [[likely]] {
              std::construct_at(&inline_vals_[index].val, value);
              present_bits_[index >> 6] |= (1ULL << (index & 63));
            }
          return;
        }
      const size_t ov = index - kInlineCapacity;
      if (ov < overflow_.size()) {
        overflow_[ov] = value;
      }
    }

    inline void remove(size_t index) {
      assert(index < total_size_);
      if (index < kInlineCapacity)
        [[likely]] {
          if (index < total_size_)
            [[likely]] {
              assert((present_bits_[index >> 6] & (1ULL << (index & 63))) != 0);
              present_bits_[index >> 6] &= ~(1ULL << (index & 63));
            }
          return;
        }
      const size_t ov = index - kInlineCapacity;
      if (ov < overflow_.size()) {
        assert(!IS_EMPTY_VARIANT(overflow_[ov]));
        overflow_[ov] = EMPTY_VARIANT;
      }
    }

    inline void increase(size_t index, int64_t value) {
      assert(index < total_size_);
      if (index < kInlineCapacity)
        [[likely]] {
          if (index < total_size_)
            [[likely]] {
              const uint64_t bit = 1ULL << (index & 63);
              uint64_t& word = present_bits_[index >> 6];
              if (word & bit)
                [[likely]] {
                  if (IS_INT_VARIANT(inline_vals_[index].val))
                    [[likely]] {
                      inline_vals_[index].val = std::get<int64_t>(inline_vals_[index].val) + value;
                    }
                }
              else {
                std::construct_at(&inline_vals_[index].val, value);
                word |= bit;
              }
            }
          return;
        }
      const size_t ov = index - kInlineCapacity;
      if (ov < overflow_.size()) {
        auto& variant = overflow_[ov];
        if (IS_INT_VARIANT(variant))
          [[likely]] { variant = std::get<int64_t>(variant) + value; }
        else if (IS_EMPTY_VARIANT(variant)) {
          variant = value;
        }
      }
    }
  };
  TxVariables default_tx_variables_;
  size_t default_tx_literal_size_{0};
  std::unordered_map<std::string /*namespace*/, TxVariables> tx_variables_;

  absl::InlinedVector<std::string_view, 8> captured_;

  static constexpr uint8_t kDirtyCaptured = 1 << 0;
  static constexpr uint8_t kDirtyMatchedVars = 1 << 1;
  static constexpr uint8_t kDirtyMatchedOP = 1 << 2;
  static constexpr uint8_t kDirtyMatchedVP = 1 << 3;
  static constexpr uint8_t kDirtyRefs = 1 << 4;
  uint8_t rule_dirty_flags_{0};

  // Stores all matched variables indexed by (rule_chain_index + 1).
  // - Index 0 for top-level rules (chain_index == -1), >=1 for chained rules.
  // Used by MATCHED_VAR, MATCHED_VARS, MATCHED_VAR_NAME, MATCHED_VARS_NAMES variables.
  absl::InlinedVector<std::vector<MatchedVariable>, 2> matched_variables_;

  // Stores all matched PTree nodes indexed by (rule_chain_index + 1).
  // Used by MATCHED_OPTREE and MATCHED_VPTREE variables.
  absl::InlinedVector<std::vector<const Common::PropertyTree*>, 2> matched_optrees_;
  absl::InlinedVector<std::vector<const Common::PropertyTree*>, 2> matched_vptrees_;

  // Stores all references to property tree nodes.
  std::unordered_map<std::string, const Common::PropertyTree*> tx_references_;

  // All of the transaction instances share the same rule instances, and each transaction instance
  // may be removed or updated some different rules by the ctl action. So, we need to mark the rules
  // that need to be removed or updated in local.
  // The allocation memory behavior is lazy, and only the rules that need to be removed or updated
  // will be stored in removed_rule_targets_.
  using RemovedTargetList = absl::InlinedVector<Variable::FullName, 2>;
  std::array<std::vector<bool>, PHASE_TOTAL> rule_remove_flags_;
  boost::unordered_flat_map<const Rule*, RemovedTargetList> removed_rule_targets_;
  const RemovedTargetList* current_rule_removed_targets_{nullptr};

  TransformCache transform_cache_;
  std::bitset<PHASE_TOTAL> allow_phases_;

  std::array<std::variant<std::monostate, std::string, const Macro::MacroBase*>,
             static_cast<size_t>(PersistentStorage::Storage::Type::SizeOfType)>
      persistent_storage_keys_;

  // Configuration options by ctl action
private:
  std::optional<AuditLogConfig::AuditEngine> audit_engine_;
  std::optional<AuditLogConfig::AuditLogPart> audit_log_part_;
  std::optional<EngineConfig::Option> request_body_access_;
  std::optional<BodyProcessorType> request_body_processor_;
  uint32_t body_processor_gen_{0};
  std::optional<ParseXmlIntoArgsOption> parse_xml_into_args_;
  std::optional<EngineConfig::Option> rule_engine_;

private:
  mutable std::optional<std::string> unique_id_;
  LogCallback log_callback_{nullptr};
  void* log_user_data_{nullptr};
  AdditionalCondCallback additional_cond_{nullptr};
  void* additional_cond_user_data_{nullptr};
  std::forward_list<std::string> string_pool_;
  size_t string_arena_used_{0};
  char string_arena_[2048];
  std::shared_ptr<Common::PropertyStore> property_store_;
  Common::EvaluationBudget evaluation_budget_;
  Common::TransactionStats stats_;
  bool is_interrupted_{false};
  bool metrics_recorded_{false};
};

using TransactionPtr = std::unique_ptr<Transaction>;
} // namespace Wge