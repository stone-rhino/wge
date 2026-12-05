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
#include "xml.h"

#include <xml.h>

namespace Wge {
namespace Common {
namespace Ragel {
void Xml::init(std::string_view xml_str, std::forward_list<std::string>& html_decode_buffer,
               size_t max_depth) {
  attributes_.clear();
  tags_.clear();
  tag_values_str_.clear();
  depth_limit_exceeded_ = false;

  const size_t effective_max_depth = (max_depth > 0) ? max_depth : max_depth_;
  attributes_.reserve(20);
  tags_.reserve(20);
  tag_values_str_.reserve(xml_str.size() / 2 + 1);
  parseXml(xml_str, attributes_, tags_, tag_values_str_, html_decode_buffer, effective_max_depth,
           &depth_limit_exceeded_);
}
} // namespace Ragel
} // namespace Common
} // namespace Wge
