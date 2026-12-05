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
#include "rule.h"

#include "common/assert.h"
#include "common/log.h"
#include "common/try.h"
#include "engine.h"
#include "operator/operator_include.h"
#include "variable/collection_base.h"
#include "variable/ref.h"

namespace Wge {
std::unordered_set<std::string> Rule::string_pool_;
void Rule::initExceptVariables() {
  ASSERT_IS_MAIN_THREAD();

  // Traverse the except variables and remove the matched variables from the variables list, or add
  // the except variable to the collection except list.
  for (auto& except_var : detail_->except_variables_) {
    auto except_var_name = except_var->fullName();

    // Init the except scanner
    std::unique_ptr<Common::Pcre::Scanner> except_scanner;
    if (!except_var_name.sub_name_.empty() && except_var_name.sub_name_.front() == '/' &&
        except_var_name.sub_name_.back() == '/') {
      except_scanner = std::make_unique<Common::Pcre::Scanner>(
          std::string_view{except_var_name.sub_name_.data() + 1,
                           except_var_name.sub_name_.size() - 2},
          false, false);
    }

    for (auto iter = variables_.begin(); iter != variables_.end();) {
      auto var_name = (*iter)->fullName();

      // They are not the same collection
      if (var_name.main_name_ != except_var_name.main_name_) {
        ++iter;
        continue;
      }

      // The specific exception is collection or they are the same variable, we remove the variable
      // directly for the performance.
      if (except_var_name.sub_name_.empty() || var_name.sub_name_ == except_var_name.sub_name_) {
        detail_->variables_index_by_full_name_.erase(var_name);
        iter = variables_.erase(iter);
        continue;
      }

      // The specific exception is a regex, if matched, we remove the variable directly
      if (!var_name.sub_name_.empty() && except_scanner &&
          except_scanner->match(var_name.sub_name_)) {
        detail_->variables_index_by_full_name_.erase(var_name);
        iter = variables_.erase(iter);
        continue;
      }

      // The specific exception is a variable and the variable that will be evaluate is a
      // collection, we add the exception variable to the collection except list. It's use for
      // except the specific variable when the collection is evaluated.
      if (var_name.sub_name_.empty() && !except_var_name.sub_name_.empty()) {
        Variable::CollectionBase* collection = dynamic_cast<Variable::CollectionBase*>(iter->get());
        if (collection) {
          collection->addExceptVariable(except_var_name.sub_name_);
        }
      }

      ++iter;
    }
  }
}

void Rule::initPmfOperator(const std::string& serialize_dir) {
  ASSERT_IS_MAIN_THREAD();

  for (auto& op : operators_) {
    Operator::PmFromFile* pm_from_file = dynamic_cast<Operator::PmFromFile*>(op.get());
    if (pm_from_file) {
      pm_from_file->init(serialize_dir);
    }
  }

  // init the pmf operator of chained rule
  if (chain_) {
    chain_->initPmfOperator(serialize_dir);
  }
}

void Rule::initFlags(const Rule& default_action_rule) {
  ASSERT_IS_MAIN_THREAD();

  // Initialize the flags according to the default action rule
  auditLog((default_action_rule.auditLog() || auditLog()) && !noAuditLog());
  log((default_action_rule.log() || log()) && !noLog());
  capture(default_action_rule.capture() || capture());
  multiMatch(default_action_rule.multiMatch() || multiMatch());
}

void Rule::initEffectiveTransforms(const Rule* default_action_rule) {
  ASSERT_IS_MAIN_THREAD();

  effective_transforms_.clear();
  size_t count = transforms_.size();
  if (!isIgnoreDefaultTransform() && default_action_rule) {
    count += default_action_rule->transforms().size();
  }
  effective_transforms_.reserve(count);

  if (!isIgnoreDefaultTransform() && default_action_rule) {
    for (const auto& transform : default_action_rule->transforms()) {
      transform->initCacheMeta();
      effective_transforms_.emplace_back(transform.get());
    }
  }
  for (const auto& transform : transforms_) {
    transform->initCacheMeta();
    effective_transforms_.emplace_back(transform.get());
  }

  if (chain_) {
    chain_->initEffectiveTransforms(default_action_rule);
  }
}

void Rule::initFastPaths(uint32_t pcre_match_limit) {
  ASSERT_IS_MAIN_THREAD();

  fast_rx_op_ = nullptr;
  fast_rx_is_not_ = false;
  for (auto& op : operators_) {
    if (auto* rx = dynamic_cast<Operator::Rx*>(op.get())) {
      rx->initMatchLimit(pcre_match_limit);
    }
  }
  if (operators_.size() == 1) {
    if (auto* rx = dynamic_cast<Operator::Rx*>(operators_[0].get())) {
      if (!rx->macro() && !rx->capture()) {
        fast_rx_op_ = rx;
        fast_rx_is_not_ = rx->isNot();
      }
    }
  }
  if (chain_) {
    chain_->initFastPaths(pcre_match_limit);
  }
}

/**
 * The evaluation process is as follows:
 * 1. Evaluate the variables
 *    - If the variable is a collection, evaluated each element.
 * 2. Evaluate the transformations
 *    - Evaluate the default transformations and the transformation that defined in the rule.
 * 3. Evaluate the operator
 *    - Before evaluating the operator, the variable value was transformed by the transformations.
 *    - If any variable is matched, the rule is matched.
 *    - If any variable is matched, the remaining variables will be evaluated always.
 * 4. Evaluate the actions
 *    - Evaluate the default actions and the action that defined in the rule when each variable is
 *      matched.
 * 5. Evaluate the chained rules
 *    - The chained rule evaluated after the all variables of the rule that prev aspect of the
 *      evaluation process are evaluated.
 *    - Any chained rule is not matched, the rule is not matched, and the remaining chained rules
 *      will not be evaluated.
 * 6. Evaluate the msg macro
 * 7. Evaluate the logdata macro
 */
bool Rule::evaluate(Transaction& t) const {
  WGE_LOG_TRACE("------------------------------------");

  // Check whether the rule is unconditional(SecAction)
  if (operators_.empty())
    [[unlikely]] {
      WGE_LOG_TRACE("evaluate SecAction. id: {} [{}:{}]", id(), filePath(), line());
      // Evaluate the actions
      for (auto& action : matched_branch_actions_) {
        action->evaluate(t);
      }
      return true;
    }

  WGE_LOG_TRACE("evaluate SecRule. id: {} [{}:{}]", id(), filePath(), line());

  // If the multi match is enabled, then perform multiple operator invocations for every target,
  // before and after every anti-evasion transformation is performed.
  if (multiMatch())
    [[unlikely]] {
      WGE_LOG_TRACE("multi match is enabled");
      return evaluateWithMultiMatch(t);
    }

  Common::EvaluateResults stack_result;
  Common::EvaluateResults& result = (chain_index_ == -1) ? t.getRuleEvalScratch() : stack_result;
  Common::EvaluateElement transformed_value;
  Transaction::TransformList transform_list;
  Operator::OperatorBase::Results op_results;
  const bool need_push_matched = isNeedPushMatched();
  const bool has_transforms = !effective_transforms_.empty();
  const bool has_unmatched_work =
      !unmatched_branch_actions_.empty() || (chain_ && unmatchedMultiChain()) || allMatch();
  const bool check_budget = t.evaluationBudget().enabled();
  const int8_t cur_phase = static_cast<int8_t>(t.getCurrentPhase());
  uint64_t pending_budget_steps = 0;
  uint64_t local_op_evals = 0;
  struct EvalExitGuard {
    Transaction& tx;
    bool check_budget;
    int8_t phase;
    uint64_t& pending_steps;
    uint64_t& op_evals;
    ~EvalExitGuard() {
      tx.mutableStats().operator_evals += op_evals;
      if (check_budget && pending_steps > 0)
        [[unlikely]] { (void)tx.evaluationBudget().flushInner(pending_steps, phase); }
    }
  } exit_guard{t, check_budget, cur_phase, pending_budget_steps, local_op_evals};

  // Evaluate the variables
  bool rule_matched = false;
  bool first_eval = true;
  for (auto& var : variables_) {
    result.clear();
    evaluateVariable(t, var, result);

    // Evaluate each variable result
    for (size_t i = 0; i < result.size(); ++i) {
      if (check_budget)
        [[unlikely]] {
          if (first_eval) {
            first_eval = false;
          } else if (!t.evaluationBudget().consumeInner(pending_budget_steps, cur_phase))
            [[unlikely]] { return false; }
        }
      const Common::EvaluateElement& variable_value = result[i];
      bool transformed = false;
      if (has_transforms && IS_STRING_VIEW_VARIANT(variable_value.variant_))
        [[likely]] {
          if (need_push_matched) {
            transformed_value.clear();
            transform_list.clear();
          }
          // Evaluate the transformations
          transformed = evaluateTransform(t, var.get(), variable_value, transformed_value,
                                          transform_list, need_push_matched);
        }
      else if (need_push_matched) {
        transformed_value.clear();
        transform_list.clear();
      }

      // Evaluate the operator
      ++local_op_evals;
      const Common::Variant& eval_val =
          transformed ? transformed_value.variant_ : variable_value.variant_;
      if (fast_rx_op_ != nullptr && t.getAdditionalCond() == nullptr)
        [[likely]] {
          const bool raw_match = IS_STRING_VIEW_VARIANT(eval_val)
                                     ? fast_rx_op_->matchNoCapture(
                                           t, std::get<std::string_view>(eval_val))
                                     : false;
          const bool matched = raw_match ^ fast_rx_is_not_;
          if (!matched && !has_unmatched_work)
            [[likely]] { continue; }
          op_results.clear();
          op_results.emplace_back(matched);
        }
      else {
        op_results.clear();
        evaluateOperator(t, eval_val, var, op_results);
        assert(!op_results.empty());
      }

      const size_t op_result_count = op_results.size();
      if (op_result_count == 1 && !op_results[0].matched_ && !has_unmatched_work)
        [[likely]] { continue; }

      for (size_t op_idx = 0; op_idx < op_result_count; ++op_idx) {
        auto& op_result = op_results[op_idx];
        // If the variable is matched, evaluate the actions
        bool cartesian_matched = false;
        if (op_result.matched_) {
          WGE_LOG_TRACE([&]() {
            Wge::Variable::Ref* ref_var = dynamic_cast<Wge::Variable::Ref*>(var.get());
            if (ref_var) {
              return std::format("variable is matched. {}[{}]{}", ref_var->mainName(),
                                 ref_var->key(),
                                 ref_var->subName().empty() ? "" : "." + ref_var->subName());
            } else {
              if (!var->isCollection()) {
                return std::format("variable is matched. {}{}", var->mainName(),
                                   var->subName().empty() ? "" : "." + var->subName());
              } else {
                return std::format("variable of collection is matched. {}:{}", var->mainName(),
                                   var->subName().empty() ? variable_value.variable_sub_name_
                                                          : var->subName());
              }
            }
          }());

          if (need_push_matched) {
            if (op_idx + 1 == op_result_count)
              [[likely]] {
                t.pushMatchedVariable(var.get(), chain_index_, result[i], transformed_value,
                                      op_result.capture_, std::move(transform_list));
              }
            else {
              t.pushMatchedVariable(var.get(), chain_index_, result[i], transformed_value,
                                    op_result.capture_, transform_list);
            }
          }

          if (variable_value.ptree_node_) {
            t.pushMatchedVPTree(chain_index_, variable_value.ptree_node_);
          }

          if (op_result.ptree_node_) {
            t.pushMatchedOPTree(chain_index_, op_result.ptree_node_);
          }

          cartesian_matched = true;
          rule_matched = true;

          // Evaluate the matched branch actions
          evaluateActions(t, Action::ActionBase::Branch::Matched);

          // If enable multi match, evaluate the chained rules every time when the variable is
          // matched
          if (chain_ && matchedMultiChain())
            [[unlikely]] {
              cartesian_matched = evaluateChain(t);
              rule_matched = cartesian_matched;
            }

          // If the first match is enabled, stop evaluating the rule
          if (firstMatch())
            [[unlikely]] {
              WGE_LOG_TRACE("first match is enabled, stop evaluating the rule");
              break;
            }
        } else {
          // Evaluate the unmatched branch actions
          if (!unmatched_branch_actions_.empty())
            [[unlikely]] { evaluateActions(t, Action::ActionBase::Branch::Unmatched); }

          // If enable unmatched multi chain, evaluate the chained rules every time when the
          // variable is not matched
          if (chain_ && unmatchedMultiChain())
            [[unlikely]] {
              cartesian_matched = evaluateChain(t);
              rule_matched = cartesian_matched;
            }
        }

        // If all match is enabled, and the cartesian product is not matched, stop evaluating the
        // rule
        if (allMatch() && !cartesian_matched)
          [[unlikely]] {
            WGE_LOG_TRACE(
                "all match is enabled, but variable is not matched, stop evaluating the rule");
            return false;
          }
      }

      if (firstMatch() && rule_matched)
        [[unlikely]] { break; }
    }
    if (firstMatch() && rule_matched)
      [[unlikely]] { break; }
  }

  // Evaluate the chained rules
  if (check_budget && t.evaluationBudget().isTripped())
    [[unlikely]] { return false; }
  if (chain_ && !matchedMultiChain() && !unmatchedMultiChain())
    [[unlikely]] {
      if ((rule_matched && matchedChain()) || (!rule_matched && unmatchedChain())) {
        rule_matched = evaluateChain(t);
      }
    }

  return rule_matched;
}

void Rule::appendAction(std::unique_ptr<Action::ActionBase>&& action) {
  ASSERT_IS_MAIN_THREAD();
  detail_->actions_.emplace_back(std::move(action));
  switch (detail_->actions_.back()->branch()) {
  case Action::ActionBase::Branch::Matched:
    matched_branch_actions_.emplace_back(detail_->actions_.back().get());
    break;
  case Action::ActionBase::Branch::Unmatched:
    unmatched_branch_actions_.emplace_back(detail_->actions_.back().get());
    break;
  case Action::ActionBase::Branch::Always:
    matched_branch_actions_.emplace_back(detail_->actions_.back().get());
    unmatched_branch_actions_.emplace_back(detail_->actions_.back().get());
    break;
  }
}

void Rule::appendVariable(std::unique_ptr<Variable::VariableBase>&& var) {
  ASSERT_IS_MAIN_THREAD();

  if (!var->isNot()) {
    auto full_name = var->fullName();
    auto iter = detail_->variables_index_by_full_name_.find(full_name);

    // Not accept the same variable
    if (iter == detail_->variables_index_by_full_name_.end()) {
      variables_.emplace_back(std::move(var));
      detail_->variables_index_by_full_name_.insert({full_name, *variables_.back()});
    }
  } else {
    detail_->except_variables_.emplace_back(std::move(var));
  }
}

void Rule::capture(bool value) {
  for (auto& op : operators_) {
    Operator::Rx* rx = dynamic_cast<Operator::Rx*>(op.get());
    if (rx) {
      rx->capture(value);
    }
  }
  flags_.set(static_cast<size_t>(Flags::CAPTURE), value);
}

void Rule::emptyMatch(bool value) {
  for (auto& op : operators_) {
    op->emptyMatch(value);
  }
  flags_.set(static_cast<size_t>(Flags::EMPTY_MATCH), value);
}

void Rule::appendOperator(std::unique_ptr<Operator::OperatorBase>&& op) {
  ASSERT_IS_MAIN_THREAD();
  operators_.emplace_back(std::move(op));
}

void Rule::appendChainRule(std::unique_ptr<Rule>&& rule) {
  ASSERT_IS_MAIN_THREAD();
  assert(!chain_);
  chain_ = std::move(rule);
  detail_->chain_rule_count_ = 1;

  // The chained rule inherits the phase of the parent rule.
  chain_->phase_ = phase_;

  // Sets the chain index and parent rule for the chained rule.
  chain_->detail_->parent_rule_ = this;
  chain_->detail_->top_rule_ = this;
  chain_->chain_index_ = 0;
  Rule* parent = detail_->parent_rule_;
  while (parent) {
    parent->detail_->chain_rule_count_++;
    chain_->detail_->top_rule_ = parent;
    parent = parent->detail_->parent_rule_;
    // Update the chain index
    chain_->chain_index_++;
  }
}

Rule* Rule::chainRule(size_t index) {
  Rule* result = nullptr;
  Rule* parent = this;
  for (size_t i = 0; i <= index; ++i) {
    if (parent->chain_) {
      result = parent->chain_.get();
      parent = parent->chain_.get();
    } else {
      break;
    }
  }
  return result;
}

void Rule::evaluateVariable(Transaction& t, const std::unique_ptr<Wge::Variable::VariableBase>& var,
                            Common::EvaluateResults& result) const {
  var->evaluate(t, result);
  WGE_LOG_TRACE([&]() {
    Wge::Variable::Ref* ref_var = dynamic_cast<Wge::Variable::Ref*>(var.get());
    if (ref_var) {
      return std::format("evaluate variable: {}{}{}[{}]{} = {}", ref_var->isNot() ? "!" : "",
                         ref_var->isCounter() ? "&" : "", ref_var->mainName(), ref_var->key(),
                         ref_var->subName().empty() ? "" : ":" + ref_var->subName(),
                         result.empty() ? "nil"
                                        : VISTIT_VARIANT_AS_STRING(result.front().variant_));
    } else {
      if (!var->isCollection()) {
        return std::format("evaluate variable: {}{}{}{} = {}", var->isNot() ? "!" : "",
                           var->isCounter() ? "&" : "", var->mainName(),
                           var->subName().empty() ? "" : ":" + var->subName(),
                           result.empty() ? "nil"
                                          : VISTIT_VARIANT_AS_STRING(result.front().variant_));
      } else {
        if (var->isCounter()) {
          return std::format(
              "evaluate collection: {}&{} = {}", var->isNot() ? "!" : "", var->mainName(),
              result.empty() ? "nil" : VISTIT_VARIANT_AS_STRING(result.front().variant_));
        } else {
          return std::format("evaluate collection: {}{}", var->isNot() ? "!" : "", var->mainName());
        }
      }
    }
  }());
}

bool Rule::evaluateTransform(Transaction& t, const Wge::Variable::VariableBase* var,
                             const Common::EvaluateElement& input, Common::EvaluateElement& output,
                             Transaction::TransformList& transform_list,
                             bool record_transforms) const {
  const Common::EvaluateElement* p_input = &input;
  bool transformed = false;

  for (const auto* transform : effective_transforms_) {
    bool ret = transform->evaluate(t, var, *p_input, output);
    if (ret) {
      if (record_transforms) {
        transform_list.emplace_back(transform);
      }
      transformed = true;
      p_input = &output;
    }
    WGE_LOG_TRACE("evaluate transformation: {} {}", transform->name(), ret);
  }

  return transformed;
}

void Rule::evaluateOperator(Transaction& t, const Common::Variant& var_value,
                            const std::unique_ptr<Wge::Variable::VariableBase>& var,
                            Operator::OperatorBase::Results& results) const {
  if (operators_.size() == 1 && t.getAdditionalCond() == nullptr)
    [[likely]] {
      const auto& op = operators_[0];
      op->evaluate(t, var_value, results);
      const bool is_not = op->isNot();
      if (results.size() == 1)
        [[likely]] {
          auto& elem = results[0];
          elem.matched_ ^= is_not;
          if (elem.matched_ && !elem.capture_.empty())
            [[unlikely]] { t.setCapture(0, elem.capture_); }
        }
      else {
        size_t capture_index = 0;
        for (auto& elem : results) {
          elem.matched_ ^= is_not;
          if (elem.matched_ && !elem.capture_.empty()) {
            t.setCapture(capture_index++, elem.capture_);
          }
        }
      }
      WGE_LOG_TRACE([&]() {
        return std::format("evaluate operator: {}@{} {}", op->isNot() ? "!" : "", op->name(),
                           op->macro() ? op->macro()->literalValue() : op->literalValue());
      }());
      return;
    }

  std::optional<bool> additional_cond_matched;
  size_t index = 0;
  bool any_matched = false;
  for (auto& op : operators_) {
    op->evaluate(t, var_value, results);
    for (; index < results.size(); ++index) {
      results[index].matched_ ^= op->isNot();
      if (results[index].matched_) {
        any_matched = true;
        // Call additional condition if defined and just call once
        if (t.getAdditionalCond() && !additional_cond_matched.has_value() &&
            IS_STRING_VIEW_VARIANT(var_value)) {
          additional_cond_matched =
              t.getAdditionalCond()(*this, *var.get(), std::get<std::string_view>(var_value),
                                    t.getAdditionalCondUserdata());
          WGE_LOG_TRACE("call additional condition: {}", *additional_cond_matched);
          if (*additional_cond_matched == false) {
            break;
          }
        }
      }
    }

    if (additional_cond_matched.has_value() && *additional_cond_matched == false) {
      results.resize(1);
      results.front().matched_ = false;
      any_matched = false;
      break;
    }
  }

  // Set the captured strings to the transaction
  if (any_matched)
    [[unlikely]] {
      size_t capture_index = 0;
      for (auto& element : results) {
        if (element.matched_ && !element.capture_.empty()) {
          t.setCapture(capture_index++, element.capture_);
        }
      }
    }

  WGE_LOG_TRACE([&]() {
    std::string operators_str;
    for (auto& op : operators_) {
      if (!operators_str.empty()) {
        operators_str += " | ";
      }

      operators_str += std::format("{}@{} {}", op->isNot() ? "!" : "", op->name(),
                                   op->macro() ? op->macro()->literalValue() : op->literalValue());
    }

    return std::format("evaluate operator: {}", operators_str);
  }());
}

bool Rule::evaluateChain(Transaction& t) const {
  bool matched = true;
  assert(chain_);
  WGE_LOG_TRACE("evaluate chained rule. id: {}", chain_->id());
  WGE_LOG_TRACE("↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓↓");

  // Set the chained rule as the current evaluate rule
  t.setCurrentEvaluateRule(chain_.get());

  matched = chain_->evaluate(t);

  // Restore the current rule to the transaction
  t.setCurrentEvaluateRule(this);

  if (matchedMultiChain() || unmatchedMultiChain())
    [[unlikely]] {
      t.clearMatchedVariables(chain_->chain_index_,
                              chain_->chain_index_ + detail_->chain_rule_count_);
      t.clearMatchedOPTrees(chain_->chain_index_,
                            chain_->chain_index_ + detail_->chain_rule_count_);
      t.clearMatchedVPTrees(chain_->chain_index_,
                            chain_->chain_index_ + detail_->chain_rule_count_);
    }

  return matched;
}

void Rule::evaluateActions(Transaction& t, Action::ActionBase::Branch branch) const {
  if (branch != Action::ActionBase::Branch::Unmatched) {
    // Evaluate the default actions
    const Wge::Rule* default_action = t.getEngine().defaultActions(phase_);
    if (default_action) {
      for (auto& action : default_action->actions()) {
        action->evaluate(t);
      }
    }

    // Evaluate the matched branch actions
    for (auto& action : matched_branch_actions_) {
      action->evaluate(t);
    }
  } else {
    // Evaluate the unmatched branch actions
    for (auto& action : unmatched_branch_actions_) {
      action->evaluate(t);
    }
  }
}

// Normally, variables are inspected only once per rule, and only after all transformation
// functions have been completed. With multiMatch, variables are checked against the operator
// before and after every transformation function that changes the input.
bool Rule::evaluateWithMultiMatch(Transaction& t) const {
  const auto& transforms = effective_transforms_;

  Common::EvaluateResults result;
  Common::EvaluateElement transformed_value;
  Transaction::TransformList transform_list;
  Operator::OperatorBase::Results op_results;
  const bool need_push_matched = isNeedPushMatched();
  const bool check_budget = t.evaluationBudget().enabled();
  const int8_t cur_phase = static_cast<int8_t>(t.getCurrentPhase());
  uint64_t pending_budget_steps = 0;
  uint64_t local_op_evals = 0;
  struct MultiMatchExitGuard {
    Transaction& tx;
    bool check_budget;
    int8_t phase;
    uint64_t& pending_steps;
    uint64_t& op_evals;
    ~MultiMatchExitGuard() {
      tx.mutableStats().operator_evals += op_evals;
      if (check_budget && pending_steps > 0)
        [[unlikely]] { (void)tx.evaluationBudget().flushInner(pending_steps, phase); }
    }
  } exit_guard{t, check_budget, cur_phase, pending_budget_steps, local_op_evals};

  // Evaluate the variables
  bool rule_matched = false;
  bool first_eval = true;
  for (auto& var : variables_) {
    result.clear();
    evaluateVariable(t, var, result);

    size_t curr_transform_index = 0;

    // Evaluate each variable result
    const Common::EvaluateElement* evaluated_value = nullptr;
    for (size_t i = 0; i < result.size();) {
      if (check_budget)
        [[unlikely]] {
          if (first_eval) {
            first_eval = false;
          } else if (!t.evaluationBudget().consumeInner(pending_budget_steps, cur_phase))
            [[unlikely]] { return false; }
        }
      if (evaluated_value == nullptr) {
        evaluated_value = &result[i];
        transformed_value.clear();
        if (need_push_matched) {
          transform_list.clear();
        }
      }

      // Evaluate the operator
      op_results.clear();
      ++local_op_evals;
      evaluateOperator(t, evaluated_value->variant_, var, op_results);
      assert(!op_results.empty());

      bool variable_matched = false;
      const size_t op_result_count = op_results.size();
      for (size_t op_idx = 0; op_idx < op_result_count; ++op_idx) {
        auto& op_result = op_results[op_idx];
        // If the variable is matched, evaluate the actions
        bool cartesian_matched = false;
        if (op_result.matched_) {
          WGE_LOG_TRACE([&]() {
            Wge::Variable::Ref* ref_var = dynamic_cast<Wge::Variable::Ref*>(var.get());
            if (ref_var) {
              return std::format("variable is matched. {}[{}]{}", ref_var->mainName(),
                                 ref_var->key(),
                                 ref_var->subName().empty() ? "" : "." + ref_var->subName());
            } else {
              if (!var->isCollection()) {
                return std::format("variable is matched. {}{}", var->mainName(),
                                   var->subName().empty() ? "" : "." + var->subName());
              } else {
                return std::format("variable of collection is matched. {}:{}", var->mainName(),
                                   var->subName().empty() ? evaluated_value->variable_sub_name_
                                                          : var->subName());
              }
            }
          }());

          if (need_push_matched) {
            if (op_idx + 1 == op_result_count)
              [[likely]] {
                t.pushMatchedVariable(var.get(), chain_index_, result[i], transformed_value,
                                      op_result.capture_, std::move(transform_list));
              }
            else {
              t.pushMatchedVariable(var.get(), chain_index_, result[i], transformed_value,
                                    op_result.capture_, transform_list);
            }
          }

          if (evaluated_value->ptree_node_) {
            t.pushMatchedVPTree(chain_index_, evaluated_value->ptree_node_);
          }

          if (op_result.ptree_node_) {
            t.pushMatchedOPTree(chain_index_, op_result.ptree_node_);
          }

          variable_matched = true;
          cartesian_matched = true;
          rule_matched = true;

          // Evaluate the matched branch actions
          evaluateActions(t, Action::ActionBase::Branch::Matched);

          // If enable multi match, evaluate the chained rules every time when the variable is
          // matched
          if (chain_ && matchedMultiChain())
            [[unlikely]] {
              cartesian_matched = evaluateChain(t);
              rule_matched = cartesian_matched;
            }

          // If the first match is enabled, stop evaluating the rule
          if (firstMatch())
            [[unlikely]] {
              WGE_LOG_TRACE("first match is enabled, stop evaluating the rule");
              break;
            }
        } else {
          // Evaluate the unmatched branch actions
          if (!unmatched_branch_actions_.empty())
            [[unlikely]] { evaluateActions(t, Action::ActionBase::Branch::Unmatched); }

          // If enable unmatched multi chain, evaluate the chained rules every time when the
          // variable is not matched
          if (chain_ && unmatchedMultiChain())
            [[unlikely]] {
              cartesian_matched = evaluateChain(t);
              rule_matched = cartesian_matched;
            }
        }

        // If all match is enabled, and the cartesian product is not matched, stop evaluating the
        // rule
        if (allMatch() && !cartesian_matched)
          [[unlikely]] {
            WGE_LOG_TRACE(
                "all match is enabled, but variable is not matched, stop evaluating the rule");
            return false;
          }
      }

      if (firstMatch() && rule_matched)
        [[unlikely]] { break; }

      if (variable_matched) {
        // The variable value is matched, evaluate next variable value
        i++;
        curr_transform_index = 0;
        evaluated_value = nullptr;
      } else {
        // The variable value is not matched, evaluate the transformation and try to match again
        if (IS_STRING_VIEW_VARIANT(evaluated_value->variant_))
          [[likely]] {
            // Evaluate the transformation
            bool ret = false;
            while (!ret && curr_transform_index < transforms.size()) {
              ret = transforms[curr_transform_index]->evaluate(t, var.get(), *evaluated_value,
                                                               transformed_value);
              WGE_LOG_TRACE("evaluate transformation: {} {}",
                            transforms[curr_transform_index]->name(), ret);
              curr_transform_index++;
            }

            if (!ret) {
              // All of the transformations have been evaluated, and the variable value is not
              // matched We need to evaluate the next variable value
              i++;
              curr_transform_index = 0;
              evaluated_value = nullptr;
            } else {
              evaluated_value = &transformed_value;
              if (need_push_matched) {
                transform_list.emplace_back(transforms[curr_transform_index - 1]);
              }
            }
          }
        else {
          i++;
          curr_transform_index = 0;
          evaluated_value = nullptr;
        }
      }
    }
    if (firstMatch() && rule_matched)
      [[unlikely]] { break; }
  }

  // Evaluate the chained rules
  if (chain_ && !matchedMultiChain() && !unmatchedMultiChain()) {
    if ((rule_matched && matchedChain()) || (!rule_matched && unmatchedChain())) {
      rule_matched = evaluateChain(t);
    }
  }

  return rule_matched;
}
} // namespace Wge