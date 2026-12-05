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
#include "lowercase.h"

#include <cstring>

#include <lowercase.h>

namespace Wge {
namespace Transformation {
bool LowerCase::evaluate(std::string_view data, std::string& result) const {
  (void)&lowercase;
  const char* p = data.data();
  const size_t n = data.size();
  size_t first_upper = n;
  for (size_t i = 0; i < n; ++i) {
    if (static_cast<unsigned char>(p[i] - 'A') <= static_cast<unsigned char>('Z' - 'A')) {
      first_upper = i;
      break;
    }
  }
  if (first_upper == n) {
    result.clear();
    return false;
  }

  result.resize(n);
  char* out = result.data();
  if (first_upper > 0) {
    std::memcpy(out, p, first_upper);
  }
  for (size_t i = first_upper; i < n; ++i) {
    unsigned char c = static_cast<unsigned char>(p[i]);
    out[i] = (static_cast<unsigned char>(c - 'A') <= static_cast<unsigned char>('Z' - 'A'))
                 ? static_cast<char>(c + 32)
                 : static_cast<char>(c);
  }
  return true;
}

std::unique_ptr<StreamState, std::function<void(StreamState*)>> LowerCase::newStream() const {
  return lowercaseNewStream();
}

StreamResult LowerCase::evaluateStream(std::string_view input, std::string& output,
                                       StreamState& state, bool end_stream) const {
  return lowercaseStream(input, output, state, end_stream);
}
} // namespace Transformation
} // namespace Wge
