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

#include "matched_ptree_base.h"

#include "../macro/variable_macro.h"
#include "../rule.h"

namespace Wge {
namespace Variable {
class MatchedOPTree final : public MatchedPTreeBase {
  DECLARE_VIRABLE_NAME(MATCHED_OPTREE);

public:
  MatchedOPTree(std::string&& sub_name, bool is_not, bool is_counter,
                std::string_view curr_rule_file_path)
      : MatchedPTreeBase(std::move(sub_name), is_not, is_counter, curr_rule_file_path) {}

  MatchedOPTree(std::unique_ptr<Macro::VariableMacro>&& sub_name_macro, bool is_not,
                bool is_counter, std::string_view curr_rule_file_path)
      : MatchedPTreeBase("", is_not, is_counter, curr_rule_file_path) {
    // Does not support sub_name macro
    UNREACHABLE();
  }

public:
  const std::vector<const Common::PropertyTree*>&
  getAllMatchedPtrees(Transaction& t) const override {
    // If the current evaluate rule is a chained rule, we should get the matched vptree from the
    // parent rule. If the current evaluate rule is not a chained rule, we should get the matched
    // variable from the current rule.
    int rule_chain_index = -1;
    if (t.getCurrentEvaluateRule()) {
      rule_chain_index = t.getCurrentEvaluateRule()->chainIndex();
      if (rule_chain_index >= 0) {
        rule_chain_index--;
      }
    }

    return t.getMatchedOPTrees(rule_chain_index);
  }

  const Common::PropertyTree* getMatchedPTree(Transaction& t) const override {
    auto& all_matched_optrees = getAllMatchedPtrees(t);
    if (all_matched_optrees.empty()) {
      return nullptr;
    }

    auto matched_optree = all_matched_optrees.back();
    if (!matched_optree) {
      return nullptr;
    }

    for (size_t i = 0; i < parent_count_; ++i) {
      matched_optree = matched_optree->parent();
      if (!matched_optree) {
        WGE_LOG_WARN("MatchedOPTree parent is nullptr!");
        break;
      }
    }

    return matched_optree;
  }
};
} // namespace Variable
} // namespace Wge