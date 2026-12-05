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

#include <cstddef>
#include <forward_list>
#include <string>
#include <string_view>
#include <vector>

namespace Wge {
namespace Common {
namespace Ragel {
class Xml {
public:
  void init(std::string_view xml_str, std::forward_list<std::string>& html_decode_buffer,
            size_t max_depth = 0);

  void setMaxDepth(size_t max_depth) noexcept { max_depth_ = max_depth; }
  [[nodiscard]] size_t maxDepth() const noexcept { return max_depth_; }
  [[nodiscard]] bool isDepthLimitExceeded() const noexcept { return depth_limit_exceeded_; }

public:
  const std::vector<std::pair<std::string_view, std::string_view>>& getAttributes() const {
    return attributes_;
  }
  const std::vector<std::pair<std::string_view, std::string_view>>& getTags() const {
    return tags_;
  }
  const std::string& getTagValuesStr() const { return tag_values_str_; }

  void clear() {
    attributes_.clear();
    tags_.clear();
    tag_values_str_.clear();
    depth_limit_exceeded_ = false;
  }

private:
  std::vector<std::pair<std::string_view, std::string_view>> attributes_;
  std::vector<std::pair<std::string_view, std::string_view>> tags_;
  std::string tag_values_str_;
  size_t max_depth_{0};
  bool depth_limit_exceeded_{false};
};
} // namespace Ragel
} // namespace Common
} // namespace Wge
