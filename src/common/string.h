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

#include <cctype>
#include <string_view>
#include <vector>

namespace Wge {
namespace Common {
inline unsigned char asciiToLower(unsigned char c) {
  return (c >= 'A' && c <= 'Z') ? static_cast<unsigned char>(c + ('a' - 'A')) : c;
}

inline bool startsWithCaseInsensitive(std::string_view str, std::string_view prefix) {
  if (str.size() < prefix.size()) {
    return false;
  }
  for (size_t i = 0; i < prefix.size(); ++i) {
    if (asciiToLower(static_cast<unsigned char>(str[i])) !=
        asciiToLower(static_cast<unsigned char>(prefix[i]))) {
      return false;
    }
  }
  return true;
}

static std::vector<std::string_view> SplitTokens(std::string_view value, char delimiter = ' ') {
  std::vector<std::string_view> tokens;
  size_t pos = 0;
  size_t next_pos = 0;

  while ((next_pos = value.find(delimiter, pos)) != std::string_view::npos) {
    tokens.emplace_back(value.substr(pos, next_pos - pos));
    pos = next_pos + 1;
  }

  if (pos < value.size()) {
    tokens.emplace_back(value.substr(pos));
  }

  return tokens;
}

static std::string_view trim(std::string_view str) {
  size_t start = str.find_first_not_of(" \t\n\r");
  if (start == std::string_view::npos) {
    return {};
  }
  size_t end = str.find_last_not_of(" \t\n\r");
  return str.substr(start, end - start + 1);
}
} // namespace Common
} // namespace Wge
