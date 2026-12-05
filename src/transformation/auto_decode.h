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
#pragma once

#include <string>
#include <string_view>
#include <utility>

#include "transform_base.h"

#include "../common/auto_canonicalize.h"

namespace Wge {
namespace Transformation {
/**
 * First-class SecLang++ transformation (`t:autoDecode`) wrapping Common::AutoCanonicalize.
 * Uses a zero-allocation fast path when no decoding trigger bytes are present, and iteratively
 * unwraps nested URL/%uXXXX/full-width, HTML entities, backslash/hex/unicode/CSS/octal escapes,
 * and embedded NUL bytes up to bounded depth.
 */
class AutoDecode final : public TransformBase {
  DECLARE_TRANSFORM_NAME(autoDecode);

public:
  explicit AutoDecode(Common::CanonicalizeConfig config = {}) : config_(config) {}

public:
  bool evaluate(std::string_view data, std::string& result) const override {
    auto canonical = Common::AutoCanonicalize::canonicalize(data, config_);
    if (!canonical.modified()) {
      return false;
    }
    result = std::move(canonical.owned_);
    return true;
  }

private:
  Common::CanonicalizeConfig config_;
};
} // namespace Transformation
} // namespace Wge
