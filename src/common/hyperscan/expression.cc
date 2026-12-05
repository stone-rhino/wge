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
#include "expression.h"

#include <fstream>
#include <regex>

#include <hs/hs.h>

#include "../log.h"
#include "../sha1.h"

namespace Wge {
namespace Common {
namespace Hyperscan {
bool ExpressionList::load(std::ifstream& ifs, bool utf8, bool case_less, bool som_leftmost,
                          bool prefilter, bool multi_line) {
  assert(ifs.is_open());
  if (!ifs.is_open()) {
    return false;
  }

  // constexpr size_t max_character = 2048;
  unsigned int flag = HS_FLAG_SINGLEMATCH;

  if (case_less) {
    flag |= HS_FLAG_CASELESS;
  }

  if (utf8 && !literal_) {
    flag |= HS_FLAG_UTF8;
  }

  if (som_leftmost) {
    flag |= HS_FLAG_SOM_LEFTMOST;
  }

  if (multi_line && !literal_) {
    flag |= HS_FLAG_MULTILINE;
  }

  clear();

  std::string prefix;
  std::string suffix;

  std::string buffer;
  uint64_t id = 0;
  while (std::getline(ifs, buffer)) {
    if (buffer.empty()) {
      continue;
    }

    if (buffer == "##") {
      break;
    }

    if (buffer.starts_with("#")) {
      if (buffer.starts_with("##!^ ")) {
        // Prefix
        prefix = buffer.substr(5);
      } else if (buffer.starts_with("##!$ ")) {
        // Suffix
        suffix = buffer.substr(5);
      } else if (buffer == "##!+ i") {
        // Ignore case
        flag |= HS_FLAG_CASELESS;
      } else if (buffer == "##!+ -i") {
        // Consider case
        flag &= ~HS_FLAG_CASELESS;
      } else if (buffer == "##!+ l") {
        literal_ = true;
      } else if (buffer == "##!+ -l") {
        literal_ = false;
      }

      continue;
    }

    if (prefix.empty() && suffix.empty()) {
      // No prefix and suffix, just add the pattern
      add({std::move(buffer), flag, id}, prefilter, false);
    } else {
      // Add prefix and suffix to the pattern
      add({prefix + buffer + suffix, flag, id}, prefilter, false);
    }

    ++id;
  }

  // Must call initRawData() for the list to get raw data. It same as at last call add() with true.
  initRawData();

  return true;
}

void ExpressionList::add(Expression&& exp, bool prefilter, bool init_raw_data) {
  auto iter = logic_id_map_.find(exp.id_);
  if (iter == logic_id_map_.end()) {
    bool is_pre_filter = prefilter;
    unsigned int local_flag = exp.flag_;
    if (!literal_) {
      if (!is_pre_filter) {
        // The hyperscan not supported complete pcre syntax, that means it can't process some
        // expression such as lookaround ahead/behind and backreference.
        // To support these pcre syntax, we use HS_FLAG_PREFILTER to complie first, hyperscan
        // transform the expressions so it can be processed. E.g the pattern (?<=hello)world may be
        // transform to \w+world. After the hyperscan matched the pattern, we use pcre to scan again
        // exactly.
        is_pre_filter = isPcre(exp.exp_);
      }
      if (is_pre_filter) {
        // the HS_FLAG_PREFILTER flag can't be used in combination whit HS_FLAG_SOM_LEFTMOST.
        local_flag &= ~HS_FLAG_SOM_LEFTMOST;
        local_flag |= HS_FLAG_PREFILTER;
        local_flag |= HS_FLAG_ALLOWEMPTY;
      }
    }

    // HS_FLAG_SINGLEMATCH is not supported in combination with HS_FLAG_SOM_LEFTMOST.
    if (local_flag & HS_FLAG_SOM_LEFTMOST) {
      local_flag &= ~HS_FLAG_SINGLEMATCH;
    }

    exprs_.emplace_back(std::move(exp.exp_));
    flags_.emplace_back(local_flag);
    ids_.emplace_back(static_cast<unsigned int>(ids_.size()));
    real_ids_.emplace_back(exp.id_);
    logic_id_map_.insert({exp.id_, ids_.size()});
    if (is_pre_filter) {
      pcre_pattern_list_.add(exprs_.back(), (exp.flag_ & HS_FLAG_CASELESS) != 0, true, exp.id_);
    }

    if (init_raw_data) {
      initRawData();
    }
  }

  assert(exprs_.size() == flags_.size());
  assert(exprs_.size() == ids_.size());
  assert(exprs_.size() == logic_id_map_.size());
  assert(exprs_.size() == real_ids_.size());
}

size_t ExpressionList::size() const { return exprs_.size(); }

void ExpressionList::clear() {
  expr_pointers_.clear();
  expr_lens_.clear();
  exprs_.clear();
  flags_.clear();
  ids_.clear();
  real_ids_.clear();
  logic_id_map_.clear();
  pcre_pattern_list_.clear();
}

std::string ExpressionList::sha1() const {
  Common::Sha1 sha1;

  // The literal_
  sha1.update(reinterpret_cast<const char*>(&literal_), sizeof(literal_));

  // The exprs_
  for (const auto& expr : exprs_) {
    sha1.update(expr);
  }

  // The flags_
  sha1.update(reinterpret_cast<const char*>(flags_.data()), flags_.size() * sizeof(unsigned int));

  // The real_ids_
  return sha1.update(reinterpret_cast<const char*>(real_ids_.data()),
                     real_ids_.size() * sizeof(uint64_t), true);
}
} // namespace Hyperscan
} // namespace Common
} // namespace Wge