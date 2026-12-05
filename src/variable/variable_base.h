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

#include <string>
#include <string_view>

#include "full_name.h"

#include "../common/assert.h"
#include "../common/evaluate_result.h"
#include "../common/string.h"
#include "../common/variant.h"
#include "../http_extractor.h"
#include "../transaction.h"

#define DECLARE_VIRABLE_NAME(name)                                                                 \
public:                                                                                            \
  FullName fullName() const override { return {main_name_, sub_name_}; }                           \
  std::string_view mainName() const override { return main_name_; }                                \
                                                                                                   \
public:                                                                                            \
  static constexpr std::string_view main_name_{#name};

namespace Wge {
namespace Variable {

/**
 * Base class for all variables.
 */
class VariableBase {
public:
  VariableBase(std::string&& sub_name, bool is_not, bool is_counter)
      : sub_name_(std::move(sub_name)), is_not_(is_not), is_counter_(is_counter),
        eval_mode_(static_cast<uint8_t>((is_counter ? 2 : 0) | (sub_name_.empty() ? 0 : 1))) {
    // The name of variable is case-insensitive.
    for (char& c : sub_name_) {
      c = static_cast<char>(Common::asciiToLower(static_cast<unsigned char>(c)));
    }
  }
  virtual ~VariableBase() = default;

public:
  /**
   * Evaluate the variable.
   * @param t the transaction.
   * @param result the result of the evaluation.
   */
  void evaluate(Transaction& t, Common::EvaluateResults& result) const {
    switch (eval_mode_) {
    case 0:
      evaluateCollection(t, result);
      break;
    case 1:
      evaluateSpecify(t, result);
      break;
    case 2:
      evaluateCollectionCounter(t, result);
      break;
    case 3:
      evaluateSpecifyCounter(t, result);
      break;
    default:
      UNREACHABLE();
      break;
    }
  }

  /**
   * Get the full name of the variable.
   * @return the full name of the variable.
   */
  virtual FullName fullName() const = 0;

  /**
   * Get the main(collection) name of the variable.
   * @return the main(collection) name of the variable.
   */
  virtual std::string_view mainName() const = 0;

  /**
   * Get whether the variable is a collection.
   * @return true if the variable is a collection, false otherwise.
   */
  virtual bool isCollection() const { return false; }

public:
  /**
   * Get the sub name of the variable.
   * @return the sub name of the variable.
   */
  const std::string& subName() const { return sub_name_; }

  /**
   * Get whether the variable is negated.
   * @return true if the variable is negated, false otherwise.
   */
  bool isNot() const { return is_not_; }

  /**
   * Get whether the variable is a counter.
   * @return true if the variable is a counter, false otherwise.
   */
  bool isCounter() const { return is_counter_; }

protected:
  virtual void evaluateCollectionCounter(Transaction& t, Common::EvaluateResults& result) const {
    UNREACHABLE();
    throw "Not implemented!";
  }
  virtual void evaluateSpecifyCounter(Transaction& t, Common::EvaluateResults& result) const {
    UNREACHABLE();
    throw "Not implemented!";
  }
  virtual void evaluateCollection(Transaction& t, Common::EvaluateResults& result) const {
    UNREACHABLE();
    throw "Not implemented!";
  }
  virtual void evaluateSpecify(Transaction& t, Common::EvaluateResults& result) const {
    UNREACHABLE();
    throw "Not implemented!";
  }

protected:
  std::string sub_name_;
  bool is_not_;
  bool is_counter_;
  uint8_t eval_mode_;
};
} // namespace Variable
} // namespace Wge