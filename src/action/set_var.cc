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
#include "set_var.h"

#include <limits>

#include "../common/assert.h"
#include "../common/log.h"

namespace Wge {
namespace Action {
namespace {
bool extractMacroKey(const Macro::MacroBase& key_macro, Transaction& t, std::string& out_key) {
  Common::EvaluateResults result;
  key_macro.evaluate(t, result);
  if (result.empty()) {
    return false;
  }
  if (IS_STRING_VIEW_VARIANT(result.front().variant_)) {
    std::string_view sv = std::get<std::string_view>(result.front().variant_);
    out_key.assign(sv.data(), sv.size());
    return true;
  }
  if (IS_INT_VARIANT(result.front().variant_)) {
    out_key = std::to_string(std::get<int64_t>(result.front().variant_));
    return true;
  }
  return false;
}

int64_t safeNegate(int64_t v) {
  if (v == std::numeric_limits<int64_t>::min()) {
    return std::numeric_limits<int64_t>::max();
  }
  return -v;
}
} // namespace

SetVar::SetVar(ActionBase::Branch branch, const std::string& ns, std::string&& key, size_t index,
               Common::Variant&& value, EvaluateType type)
    : ActionBase(branch), namespace_(ns), key_(std::move(key)), index_(index),
      value_(std::move(value)), type_(type) {
  // Holds the string value of the variant
  if (IS_STRING_VIEW_VARIANT(value_)) {
    value_buffer_ = std::get<std::string_view>(value_);
    value_ = std::string_view(value_buffer_);
  }
}

SetVar::SetVar(ActionBase::Branch branch, const std::string& ns, std::string&& key, size_t index,
               std::unique_ptr<Macro::MacroBase>&& value, EvaluateType type)
    : ActionBase(branch), namespace_(ns), key_(std::move(key)), index_(index),
      type_(type), value_macro_(std::move(value)) {}

SetVar::SetVar(ActionBase::Branch branch, const std::string& ns,
               std::unique_ptr<Macro::MacroBase>&& key, Common::Variant&& value, EvaluateType type)
    : ActionBase(branch), namespace_(ns), value_(std::move(value)), type_(type),
      key_macro_(std::move(key)) {
  // Holds the string value of the variant
  if (IS_STRING_VIEW_VARIANT(value_)) {
    value_buffer_ = std::get<std::string_view>(value_);
    value_ = std::string_view(value_buffer_);
  }
}

SetVar::SetVar(ActionBase::Branch branch, const std::string& ns,
               std::unique_ptr<Macro::MacroBase>&& key, std::unique_ptr<Macro::MacroBase>&& value,
               EvaluateType type)
    : ActionBase(branch), namespace_(ns), type_(type), key_macro_(std::move(key)),
      value_macro_(std::move(value)) {}

void SetVar::evaluate(Transaction& t) const {
  switch (type_) {
  case EvaluateType::Create: {
    if (key_macro_)
      [[unlikely]] {
        std::string key;
        if (!extractMacroKey(*key_macro_, t, key)) {
          return;
        }
        WGE_LOG_TRACE("setvar(Create): tx.{}=1", key);
        t.setVariable(namespace_, std::move(key), 1);
      }
    else {
      WGE_LOG_TRACE("setvar(Create): tx.{}[{}]=1", key_, index_);
      t.setVariable(namespace_, index_, 1);
    }

  } break;
    [[likely]] case EvaluateType::CreateAndInit : {
      if (key_macro_)
        [[unlikely]] {
          std::string key;
          if (!extractMacroKey(*key_macro_, t, key)) {
            return;
          }
          if (value_macro_)
            [[unlikely]] {
              Common::EvaluateResults result;
              value_macro_->evaluate(t, result);
              if (result.empty()) {
                return;
              }
              WGE_LOG_TRACE("setvar(CreateAndInit): tx.{}={}", key,
                            VISTIT_VARIANT_AS_STRING(result.front().variant_));
              t.setVariable(namespace_, std::move(key), result.front().variant_);
            }
          else {
            WGE_LOG_TRACE("setvar(CreateAndInit): tx.{}={}", key, VISTIT_VARIANT_AS_STRING(value_));
            t.setVariable(namespace_, std::move(key), Common::Variant(value_));
          }
        }
      else {
        if (value_macro_)
          [[unlikely]] {
            Common::EvaluateResults result;
            value_macro_->evaluate(t, result);
            if (result.empty()) {
              return;
            }
            WGE_LOG_TRACE("setvar(CreateAndInit): tx.{}[{}]={}", key_, index_,
                          VISTIT_VARIANT_AS_STRING(result.front().variant_));
            t.setVariable(namespace_, index_, result.front().variant_);
          }
        else {
          WGE_LOG_TRACE("setvar(CreateAndInit): tx.{}[{}]={}", key_, index_,
                        VISTIT_VARIANT_AS_STRING(value_));
          t.setVariable(namespace_, index_, value_);
        }
      }
    }
    break;
  case EvaluateType::Remove: {
    if (key_macro_)
      [[unlikely]] {
        std::string key;
        if (!extractMacroKey(*key_macro_, t, key)) {
          return;
        }
        WGE_LOG_TRACE("setvar(Remove): tx.{}", key);
        t.removeVariable(namespace_, std::move(key));
      }
    else {
      WGE_LOG_TRACE("setvar(Remove): tx.{}[{}]", key_, index_);
      t.removeVariable(namespace_, index_);
    }

  } break;
  case EvaluateType::Increase: {
    if (key_macro_)
      [[unlikely]] {
        std::string key;
        if (!extractMacroKey(*key_macro_, t, key)) {
          return;
        }
        if (value_macro_) {
          Common::EvaluateResults result;
          value_macro_->evaluate(t, result);
          if (!result.empty() && IS_INT_VARIANT(result.front().variant_)) {
            int64_t value = std::get<int64_t>(result.front().variant_);
            WGE_LOG_TRACE("setvar(Increase): tx.{}=+{}", key, value);
            t.increaseVariable(namespace_, std::move(key), value);
          } else {
            WGE_LOG_WARN("setvar(Increase): tx.{}=+{}: value is not an integer, ignored.", key,
                         value_macro_->literalValue());
          }
        } else {
          if (IS_INT_VARIANT(value_)) {
            WGE_LOG_TRACE("setvar(Increase): tx.{}=+{}", key, std::get<int64_t>(value_));
            t.increaseVariable(namespace_, std::move(key), std::get<int64_t>(value_));
          } else {
            WGE_LOG_WARN("setvar(Increase): tx.{}=+{}: value is not an integer, ignored.", key,
                         VISTIT_VARIANT_AS_STRING(value_));
          }
        }
      }
    else {
      if (value_macro_) {
        Common::EvaluateResults result;
        value_macro_->evaluate(t, result);
        if (!result.empty() && IS_INT_VARIANT(result.front().variant_)) {
          int64_t value = std::get<int64_t>(result.front().variant_);
          WGE_LOG_TRACE("setvar(Increase): tx.{}[{}]=+{}", key_, index_, value);
          t.increaseVariable(namespace_, index_, value);
        } else {
          WGE_LOG_WARN("setvar(Increase): tx.{}[{}]=+{}: value is not an integer, ignored.", key_,
                       index_, value_macro_->literalValue());
        }
      } else {
        if (IS_INT_VARIANT(value_)) {
          WGE_LOG_TRACE("setvar(Increase): tx.{}[{}]=+{}", key_, index_, std::get<int64_t>(value_));
          t.increaseVariable(namespace_, index_, std::get<int64_t>(value_));
        } else {
          WGE_LOG_WARN("setvar(Increase): tx.{}[{}]=+{}: value is not an integer, ignored.", key_,
                       index_, VISTIT_VARIANT_AS_STRING(value_));
        }
      }
    }

  } break;
  case EvaluateType::Decrease: {
    if (key_macro_)
      [[unlikely]] {
        std::string key;
        if (!extractMacroKey(*key_macro_, t, key)) {
          return;
        }
        if (value_macro_) {
          Common::EvaluateResults result;
          value_macro_->evaluate(t, result);
          if (!result.empty() && IS_INT_VARIANT(result.front().variant_)) {
            int64_t value = std::get<int64_t>(result.front().variant_);
            WGE_LOG_TRACE("setvar(Decrease): tx.{}=-{}", key, value);
            t.increaseVariable(namespace_, std::move(key), safeNegate(value));
          } else {
            WGE_LOG_WARN("setvar(Decrease): tx.{}=-{}: value is not an integer, ignored.", key,
                         value_macro_->literalValue());
          }
        } else {
          if (IS_INT_VARIANT(value_)) {
            WGE_LOG_TRACE("setvar(Decrease): tx.{}=-{}", key, std::get<int64_t>(value_));
            t.increaseVariable(namespace_, std::move(key), safeNegate(std::get<int64_t>(value_)));
          } else {
            WGE_LOG_WARN("setvar(Decrease): tx.{}=-{}: value is not an integer, ignored.", key,
                         VISTIT_VARIANT_AS_STRING(value_));
          }
        }
      }
    else {
      if (value_macro_) {
        Common::EvaluateResults result;
        value_macro_->evaluate(t, result);
        if (!result.empty() && IS_INT_VARIANT(result.front().variant_)) {
          int64_t value = std::get<int64_t>(result.front().variant_);
          WGE_LOG_TRACE("setvar(Decrease): tx.{}[{}]-={}", key_, index_, value);
          t.increaseVariable(namespace_, index_, safeNegate(value));
        } else {
          WGE_LOG_WARN("setvar(Decrease): tx.{}[{}]=-{}: value is not an integer, ignored.", key_,
                       index_, value_macro_->literalValue());
        }
      } else {
        if (IS_INT_VARIANT(value_)) {
          WGE_LOG_TRACE("setvar(Decrease): tx.{}[{}]-={}", key_, index_, std::get<int64_t>(value_));
          t.increaseVariable(namespace_, index_, safeNegate(std::get<int64_t>(value_)));
        } else {
          WGE_LOG_WARN("setvar(Decrease): tx.{}[{}]=-{}: value is not an integer, ignored.", key_,
                       index_, VISTIT_VARIANT_AS_STRING(value_));
        }
      }
    }
  } break;
  default:
    UNREACHABLE();
    break;
  }
}
} // namespace Action
} // namespace Wge