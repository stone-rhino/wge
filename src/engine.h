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

#include <array>
#include <atomic>
#include <expected>
#include <memory>
#include <optional>
#include <unordered_map>
#include <vector>

#include "common/engine_metrics.h"
#include "common/log.h"
#include "common/property_store.h"
#include "common/regex_prefilter.h"
#include "persistent_storage/storage.h"
#include "rule.h"
#include "transaction.h"

namespace Wge::Antlr4 {
class Parser;
}

namespace Wge {

/**
 * The engine is the core of the WAF.
 * It is responsible for loading the rule set, parsing the rule set, and make a transaction to
 * evaluate the rules. The engine is a singleton, and only one instance of the engine exists in the
 * life of the program.
 */
class Engine final {
public:
  /**
   * Construct the engine
   * @param level the debug log level. if the WGE_LOG_ACTIVE_LEVEL compile-time macro is not
   * defined, the debug log will be disabled. and the log level will be ignored.
   * @param log_file the log file path. If it is empty, the log will be output to the console
   */
  Engine(spdlog::level::level_enum level = spdlog::level::info, const std::string& log_file = "");
  ~Engine();

public:
  /**
   * Load the rule set from a file
   * @param file_path the rule(SecLang) file path. support absolute path and relative path
   * @result an error string is returned if fails, and returned true otherwise
   */
  std::expected<bool, std::string> loadFromFile(const std::string& file_path);

  /**
   * Load the rule set from a configuration directive
   * @param directive configuration directive. such as "SecRuleEngine On"
   * @result an error string is returned if fails, and returned true otherwise
   */
  std::expected<bool, std::string> load(const std::string& directive);

  /**
   * Dynamically and safely update the property store from a JSON string.
   * After updating, all new transactions will use the updated property store.
   * @param json_string JSON string representing the property tree
   * @return an expected object containing true if successful, or an error string if failed
   */
  std::expected<bool, std::string> updatePropertyStore(const std::string& json_string);

  /**
   * Initialize the engine
   * @note must call once before call makeTransaction, and only once in the life of the engine
   * instance.
   */
  void init();

  /**
   * Get default actions
   * @param phase specify the phase of the default actions, the valid range is 1-5.
   * @return vector of default actions
   */
  const Rule* defaultActions(RulePhaseType phase) const;

  /**
   * Get rules
   * @param phase specify the phase of rule, the valid range is 1-5.
   * @return vector of rules
   */
  const std::vector<Rule>& rules(RulePhaseType phase) const;

public:
  /**
   * Make a transaction to evaluate rules.
   * @return pointer of transaction
   * @note must call init before call this method
   */
  TransactionPtr makeTransaction() const;

  /**
   * Get the engine configuration
   * @return reference of engine configuration
   */
  const EngineConfig& config() const;

  /**
   * Get the audit log configuration
   * @return reference of audit log configuration
   */
  const AuditLogConfig& auditLogConfig() const;

  /**
   * Get the Parse xml into args option
   * @return the Parse xml into args option
   */
  ParseXmlIntoArgsOption parseXmlIntoArgsOption() const;

  /**
   * Find the rule by id
   * @param id the rule id
   * @return pointer of rule if found, and nullptr otherwise
   */
  const Rule* findRuleById(uint64_t id) const;

  /**
   * Find the rule by tag
   * @param tag the rule tag
   */
  void findRuleByTag(const std::string& tag,
                     std::array<std::unordered_set<const Rule*>, PHASE_TOTAL>& rule_set) const;

  /**
   * Get all namespaces and their variable index sizes
   * @return map of namespace and variable index size. The key is the namespace, and the value is
   * the size of the variable index.
   */
  const std::unordered_map<std::string, size_t>& getTxVariableIndexSize() const;

  /**
   * Get the transaction variable index
   * @param ns the variable namespace
   * @param name the variable name
   * @param force if true, insert a new index if the variable is not found
   * @return the index of the variable if found, and std::nullopt otherwise
   */
  std::optional<size_t> getTxVariableIndex(const std::string& ns, const std::string& name) const;

  /**
   * Get the transaction variable index reverse
   * @param ns the variable namespace
   * @param index the index of the variable
   * @return the variable name. if the index is out of range, an empty string is returned
   */
  std::string_view getTxVariableIndexReverse(const std::string& ns, size_t index) const;

  /**
   * Get persistent storage
   * @return reference of persistent storage
   */
  PersistentStorage::Storage& storage() const { return storage_; }

  /**
   * Configure per-transaction CPU step / wall-clock evaluation budget guardrail.
   */
  void setEvaluationBudget(const Common::EvaluationBudgetConfig& config) {
    evaluation_budget_config_ = config;
    has_evaluation_budget_override_ = true;
  }

  const Common::EvaluationBudgetConfig& evaluationBudget() const {
    return has_evaluation_budget_override_ ? evaluation_budget_config_
                                           : config().evaluation_budget_;
  }

  Common::EvaluationBudgetMetrics& evaluationBudgetMetrics() const { return budget_metrics_; }

  Common::EngineMetrics& metrics() const { return metrics_; }
  void setMetricsEnabled(bool enabled) noexcept {
    metrics_enabled_.store(enabled, std::memory_order_relaxed);
  }
  bool metricsEnabled() const noexcept { return metrics_enabled_.load(std::memory_order_relaxed); }

  /**
   * Zero-startup-cost, sound per-phase rule gate built during Engine::init().
   * Combines O(1) empty-bucket fast skipping with lazy per-bucket ByteMask256 union gating using
   * exact abstract interpretation of CRS transform chains (zero eager transforms, zero Hyperscan
   * compile overhead). Read-only during transaction evaluation.
   */
  struct PhaseRuleGate {
    enum TargetBucket : uint8_t {
      kBucketArgsGet = 0,
      kBucketArgsPost,
      kBucketArgsGetNames,
      kBucketArgsPostNames,
      kBucketRequestCookies,
      kBucketRequestCookiesNames,
      kBucketRequestHeaders,
      kBucketRequestHeadersNames,
      kBucketRequestFilename,
      kBucketRequestBasename,
      kBucketRequestUri,
      kBucketRequestUriRaw,
      kBucketQueryString,
      kBucketRequestLine,
      kBucketRequestMethod,
      kBucketRequestProtocol,
      kBucketRequestBody,
      kBucketXml,
      kBucketFiles,
      kBucketFilesNames,
      kBucketMultipartPartHeaders,
      kBucketResponseHeaders,
      kBucketResponseHeadersNames,
      kBucketResponseBody,
      kBucketResponseStatus,
      kBucketResponseProtocol,
      kBucketCount
    };

    static constexpr uint32_t kEmptyableBucketMask =
        (1U << kBucketArgsGet) | (1U << kBucketArgsPost) | (1U << kBucketArgsGetNames) |
        (1U << kBucketArgsPostNames) | (1U << kBucketRequestCookies) |
        (1U << kBucketRequestCookiesNames) | (1U << kBucketRequestHeaders) |
        (1U << kBucketRequestHeadersNames) | (1U << kBucketRequestBody) | (1U << kBucketXml) |
        (1U << kBucketFiles) | (1U << kBucketFilesNames) | (1U << kBucketMultipartPartHeaders) |
        (1U << kBucketResponseHeaders) | (1U << kBucketResponseHeadersNames) |
        (1U << kBucketResponseBody);

    static constexpr uint32_t kBodyProcessorDependentBuckets =
        (1U << kBucketArgsPost) | (1U << kBucketArgsPostNames) | (1U << kBucketXml) |
        (1U << kBucketFiles) | (1U << kBucketFilesNames) | (1U << kBucketMultipartPartHeaders);

    static constexpr uint8_t kTfFoldLower = 1 << 0;
    static constexpr uint8_t kTfAddSpaceOnPlus = 1 << 1;
    static constexpr uint8_t kTfAddSpaceOnWs = 1 << 2;
    static constexpr uint8_t kTfAddSpaceOnCmdLine = 1 << 3;
    static constexpr uint8_t kTfAddSpaceOnComment = 1 << 4;
    static constexpr uint8_t kTfAddSlashOnBackslash = 1 << 5;
    static constexpr uint8_t kTfAddSpaceOnNull = 1 << 6;
    static constexpr uint8_t kTfHasBailout = 1 << 7;

    enum class RuleGateMode : uint8_t {
      None = 0,
      EmptyOnly = 1,
      ByteMask = 2,
      TxIntFast = 3,
      TxStrFast = 4,
    };

    enum class TxCmpOp : uint8_t {
      Eq = 0,
      Lt = 1,
      Le = 2,
      Gt = 3,
      Ge = 4,
    };

    struct TxIntFastInfo {
      uint32_t tx_index_{0};
      int64_t rhs_{0};
      TxCmpOp op_{TxCmpOp::Eq};
      bool is_not_{false};
    };

    struct TxStrFastInfo {
      uint32_t tx_index_{0};
      std::string rhs_;
      bool is_not_{false};
    };

    struct RuleGateInfo {
      uint32_t target_mask_{0};
      uint16_t min_len_{0};
      uint16_t mask_offset_{0};
      uint8_t mode_{0};
      uint8_t mask_count_{0};
      uint8_t transform_flags_{0};
      uint8_t bailout_idx_{0};
      int8_t single_header_idx_{-1};
      uint8_t is_resp_header_{0};
      uint16_t reserved_{0};
    };
    static_assert(sizeof(RuleGateInfo) == 16);

    static constexpr size_t kMaxSingleHeaders = 32;
    static constexpr size_t kSingleHeaderHashSize = 64;

    bool enabled_{false};
    std::vector<RuleGateInfo> rule_infos_;
    std::vector<Common::ByteMask256> req_masks_;
    std::vector<Common::ByteMask256> bailout_masks_;
    std::vector<TxIntFastInfo> tx_int_gates_;
    std::vector<TxStrFastInfo> tx_str_gates_;
    std::vector<std::string> single_req_headers_;
    std::vector<std::string> single_resp_headers_;
    std::array<int8_t, kSingleHeaderHashSize> req_hdr_hash_{};
    std::array<int8_t, kSingleHeaderHashSize> resp_hdr_hash_{};

    PhaseRuleGate() {
      req_hdr_hash_.fill(-1);
      resp_hdr_hash_.fill(-1);
    }

    static inline uint32_t hashHeaderNameLower(std::string_view name) {
      uint32_t h = 2166136261U;
      for (unsigned char c : name) {
        if (c >= 'A' && c <= 'Z') {
          c = static_cast<unsigned char>(c + ('a' - 'A'));
        }
        h ^= c;
        h *= 16777619U;
      }
      return h;
    }

    static inline bool equalsHeaderNameLower(std::string_view raw, std::string_view lower_target) {
      if (raw.size() != lower_target.size()) {
        return false;
      }
      for (size_t i = 0; i < raw.size(); ++i) {
        unsigned char c = static_cast<unsigned char>(raw[i]);
        if (c >= 'A' && c <= 'Z') {
          c = static_cast<unsigned char>(c + ('a' - 'A'));
        }
        if (c != static_cast<unsigned char>(lower_target[i])) {
          return false;
        }
      }
      return true;
    }

    inline int8_t lookupSingleHeader(std::string_view raw_name, bool is_resp) const {
      const auto& names = is_resp ? single_resp_headers_ : single_req_headers_;
      if (names.empty()) {
        return -1;
      }
      const auto& table = is_resp ? resp_hdr_hash_ : req_hdr_hash_;
      size_t slot = hashHeaderNameLower(raw_name) & (kSingleHeaderHashSize - 1);
      for (size_t probe = 0; probe < kSingleHeaderHashSize; ++probe) {
        const int8_t idx = table[slot];
        if (idx < 0) {
          return -1;
        }
        if (equalsHeaderNameLower(raw_name, names[static_cast<size_t>(idx)])) {
          return idx;
        }
        slot = (slot + 1) & (kSingleHeaderHashSize - 1);
      }
      return -1;
    }

    void clear() {
      enabled_ = false;
      rule_infos_.clear();
      req_masks_.clear();
      bailout_masks_.clear();
      tx_int_gates_.clear();
      tx_str_gates_.clear();
      single_req_headers_.clear();
      single_resp_headers_.clear();
      req_hdr_hash_.fill(-1);
      resp_hdr_hash_.fill(-1);
    }
  };

  const PhaseRuleGate& phaseGate(RulePhaseType phase) const {
    assert(phase >= 1 && phase <= PHASE_TOTAL);
    return phase_gates_[phase - 1];
  }

  size_t defaultTxVariableSize() const { return default_tx_var_size_; }
  bool hasExtraTxNamespaces() const { return has_extra_tx_namespaces_; }

private:
  void initRules();
  void initPhaseGate(RulePhaseType phase);

private:
  // Is the engine initialized
  bool is_init_{false};

  // The parser is used to parse the SecLang rule set.
  std::unique_ptr<Antlr4::Parser> parser_;

  mutable PersistentStorage::Storage storage_;
  mutable Common::EvaluationBudgetMetrics budget_metrics_;
  mutable Common::EngineMetrics metrics_;
  std::atomic<bool> metrics_enabled_{false};
  Common::EvaluationBudgetConfig evaluation_budget_config_;
  bool has_evaluation_budget_override_{false};

  std::atomic<bool> has_property_store_{false};
  std::atomic<std::shared_ptr<Common::PropertyStore>> property_store_;

  size_t default_tx_var_size_{0};
  bool has_extra_tx_namespaces_{false};
  std::array<PhaseRuleGate, PHASE_TOTAL> phase_gates_;
};
} // namespace Wge