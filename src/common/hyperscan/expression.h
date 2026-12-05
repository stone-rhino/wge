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

#include <regex>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include <stdint.h>

#include "../pcre/pattern.h"

namespace Wge {
namespace Common {
namespace Hyperscan {
struct Expression {
  std::string exp_;
  unsigned int flag_;
  uint64_t id_;
};

class ExpressionList {
public:
  /**
   * Constructor
   * @param literal whether the expression is literal. if true, when call load() and add() the
   * pattern will be literal
   */
  ExpressionList(bool literal) : literal_(literal) {}

  ExpressionList(ExpressionList&& other) noexcept {
    literal_ = other.literal_;
    expr_pointers_ = std::move(other.expr_pointers_);
    expr_lens_ = std::move(other.expr_lens_);
    exprs_ = std::move(other.exprs_);
    flags_ = std::move(other.flags_);
    ids_ = std::move(other.ids_);
    real_ids_ = std::move(other.real_ids_);
    logic_id_map_ = std::move(other.logic_id_map_);
    pcre_pattern_list_ = std::move(other.pcre_pattern_list_);
  }

public:
  void operator=(ExpressionList&& other) noexcept {
    if (this != &other) {
      literal_ = other.literal_;
      expr_pointers_ = std::move(other.expr_pointers_);
      expr_lens_ = std::move(other.expr_lens_);
      exprs_ = std::move(other.exprs_);
      flags_ = std::move(other.flags_);
      ids_ = std::move(other.ids_);
      real_ids_ = std::move(other.real_ids_);
      logic_id_map_ = std::move(other.logic_id_map_);
      pcre_pattern_list_ = std::move(other.pcre_pattern_list_);
    }
  }

public:
  /**
   * Load patterns from the specified file.
   * Each line in the file is a pattern.
   * @param ifs the file stream
   * @param utf8 whether the pattern is utf8
   * @param case_less whether the pattern is case insensitive
   * @param som_leftmost whether the pattern is som_leftmost
   * @param prefilter whether enable HS_FLAG_PREFILTER flag when compile
   * @param multi_line whether the pattern is multi_line
   * @note:
   * Starts with charactor '#' means comment this line
   * Starts with double charactor '#' means comment all of follow
   */
  bool load(std::ifstream& ifs, bool utf8, bool case_less, bool som_leftmost, bool prefilter,
            bool multi_line);

  /**
   * Add a pattern to the list
   * @param exp the pattern
   * @param prefilter whether enable HS_FLAG_PREFILTER flag when compile
   * @param init_raw_data whether init raw data now. we must specify true at last call add() for the
   * list to get raw data.
   */
  void add(Expression&& exp, bool prefilter, bool init_raw_data);
  size_t size() const;
  void clear();
  bool literal() const { return literal_; }

  // Get raw data of array
  const char** exprRawData() { return expr_pointers_.data(); }
  const size_t* exprLenRawData() { return expr_lens_.data(); }
  const unsigned int* flagsRawData() { return flags_.data(); }
  const unsigned int* idsRawData() { return ids_.data(); }

  inline uint64_t getRealId(unsigned int id) const {
    if (id < real_ids_.size())
      [[likely]] { return real_ids_[id]; }
    return static_cast<uint64_t>(-1);
  }
  const Pcre::PatternList& getPcrePatternList() const { return pcre_pattern_list_; }

  /**
   * Get the SHA1 hash of the expression list.
   * @return the SHA1 hash as a string
   */
  std::string sha1() const;

  static bool isPcre(const std::string& expression) {
    static std::regex is_pcre_pattern(R"(.*(?:\(\?=|\(\?!|\(\?<=|\(\?<!|\(\?>|\\\d|[?*+}]\+).*)");
    return std::regex_match(expression, is_pcre_pattern);
  }

private:
  void initRawData() {
    expr_pointers_.reserve(exprs_.size());
    expr_lens_.reserve(exprs_.size());
    for (const auto& expr : exprs_) {
      expr_pointers_.emplace_back(expr.c_str());
      expr_lens_.emplace_back(expr.length());
    }
  }

private:
  bool literal_{false};
  std::vector<const char*> expr_pointers_;
  std::vector<size_t> expr_lens_;
  std::vector<std::string> exprs_;
  std::vector<unsigned int> flags_;
  std::vector<unsigned int> ids_;
  std::vector<uint64_t> real_ids_;
  std::unordered_map<uint64_t, unsigned int> logic_id_map_;
  Pcre::PatternList pcre_pattern_list_;
};
} // namespace Hyperscan
} // namespace Common
} // namespace Wge