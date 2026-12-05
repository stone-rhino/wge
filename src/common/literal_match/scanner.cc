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
#include "scanner.h"

#include <algorithm>

#include "../assert.h"
#include "../string.h"

namespace Wge {
namespace Common {
namespace LiteralMatch {
namespace {
inline bool equalsIgnoreCase(std::string_view subject, std::string_view lower_pattern) {
  if (subject.size() != lower_pattern.size()) {
    return false;
  }
  for (size_t i = 0; i < subject.size(); ++i) {
    if (asciiToLower(static_cast<unsigned char>(subject[i])) !=
        static_cast<unsigned char>(lower_pattern[i])) {
      return false;
    }
  }
  return true;
}

inline bool startsWithIgnoreCase(std::string_view subject, std::string_view lower_pattern) {
  if (subject.size() < lower_pattern.size()) {
    return false;
  }
  for (size_t i = 0; i < lower_pattern.size(); ++i) {
    if (asciiToLower(static_cast<unsigned char>(subject[i])) !=
        static_cast<unsigned char>(lower_pattern[i])) {
      return false;
    }
  }
  return true;
}

inline bool endsWithIgnoreCase(std::string_view subject, std::string_view lower_pattern) {
  if (subject.size() < lower_pattern.size()) {
    return false;
  }
  const size_t offset = subject.size() - lower_pattern.size();
  for (size_t i = 0; i < lower_pattern.size(); ++i) {
    if (asciiToLower(static_cast<unsigned char>(subject[offset + i])) !=
        static_cast<unsigned char>(lower_pattern[i])) {
      return false;
    }
  }
  return true;
}

inline size_t findIgnoreCase(std::string_view subject, std::string_view lower_pattern) {
  if (lower_pattern.empty()) {
    return 0;
  }
  if (subject.size() < lower_pattern.size()) {
    return std::string_view::npos;
  }
  auto it = std::search(subject.begin(), subject.end(), lower_pattern.begin(), lower_pattern.end(),
                        [](char a, char b) {
                          return asciiToLower(static_cast<unsigned char>(a)) ==
                                 static_cast<unsigned char>(b);
                        });
  return it != subject.end() ? static_cast<size_t>(it - subject.begin()) : std::string_view::npos;
}
} // namespace

Scanner::Scanner(const std::string& pattern, bool case_less)
    : Scanner(std::string_view(pattern), case_less) {}

Scanner::Scanner(std::string_view pattern, bool case_less) : case_less_(case_less) {
  determineType(pattern);
}

bool Scanner::isLiteralPattern(std::string_view pattern) {
  static constexpr std::string_view regex_chars = ".*+?{}[]|()\\^$";

  if (pattern.starts_with("(?i)")) {
    pattern.remove_prefix(4);
  }

  if (pattern == "^.*$" || pattern == "^.+$" || pattern == "^$") {
    return true;
  }

  bool has_anchor_start = pattern.starts_with('^');
  bool has_anchor_end = pattern.ends_with('$');
  if (has_anchor_start) {
    pattern.remove_prefix(1);
  }
  if (has_anchor_end && !pattern.empty()) {
    pattern.remove_suffix(1);
  }

  // Bare "", "^", "$" should fall back to regex engine to preserve exact anchor semantics.
  if (pattern.empty()) {
    return false;
  }

  return pattern.find_first_of(regex_chars) == std::string_view::npos;
}

void Scanner::match(std::string_view subject,
                    std::vector<std::pair<size_t, size_t>>& result) const {
  switch (type_) {
  case LiteralType::Any: {
    result.emplace_back(0, subject.size());
  } break;
  case LiteralType::Empty: {
    if (subject.empty()) {
      result.emplace_back(0, 0);
    }
  } break;
  case LiteralType::NotEmpty: {
    if (!subject.empty()) {
      result.emplace_back(0, subject.size());
    }
  } break;
  case LiteralType::Exact: {
    if (case_less_ ? equalsIgnoreCase(subject, pattern_) : (subject == pattern_)) {
      result.emplace_back(0, subject.size());
    }
  } break;
  case LiteralType::Prefix: {
    if (case_less_ ? startsWithIgnoreCase(subject, pattern_) : subject.starts_with(pattern_)) {
      result.emplace_back(0, pattern_.size());
    }
  } break;
  case LiteralType::Suffix: {
    if (case_less_ ? endsWithIgnoreCase(subject, pattern_) : subject.ends_with(pattern_)) {
      result.emplace_back(subject.size() - pattern_.size(), subject.size());
    }
  } break;
  case LiteralType::SubString: {
    auto pos = case_less_ ? findIgnoreCase(subject, pattern_) : subject.find(pattern_);
    if (pos != std::string_view::npos) {
      result.emplace_back(pos, pos + pattern_.size());
    }
  } break;
  default:
    UNREACHABLE();
    break;
  }
}

bool Scanner::match(std::string_view subject) const {
  switch (type_) {
  case LiteralType::Any: {
    return true;
  } break;
  case LiteralType::Empty: {
    return subject.empty();
  } break;
  case LiteralType::NotEmpty: {
    return !subject.empty();
  } break;
  case LiteralType::Exact: {
    return case_less_ ? equalsIgnoreCase(subject, pattern_) : (subject == pattern_);
  } break;
  case LiteralType::Prefix: {
    return case_less_ ? startsWithIgnoreCase(subject, pattern_) : subject.starts_with(pattern_);
  } break;
  case LiteralType::Suffix: {
    return case_less_ ? endsWithIgnoreCase(subject, pattern_) : subject.ends_with(pattern_);
  } break;
  case LiteralType::SubString: {
    return (case_less_ ? findIgnoreCase(subject, pattern_) : subject.find(pattern_)) !=
           std::string_view::npos;
  } break;
  default:
    UNREACHABLE();
    return false;
  }
}

void Scanner::determineType(std::string_view pattern) {
  std::string_view actual_pattern = pattern;
  if (actual_pattern.starts_with("(?i)")) {
    // Remove "(?i)"
    actual_pattern.remove_prefix(4);
    case_less_ = true;
  }

  bool has_anchor_start = actual_pattern.starts_with('^');
  if (has_anchor_start) {
    actual_pattern.remove_prefix(1);
  }
  bool has_anchor_end = actual_pattern.ends_with('$');
  if (has_anchor_end) {
    actual_pattern.remove_suffix(1);
  }

  if (case_less_) {
    // Convert to lower case for case-insensitive matching
    pattern_.clear();
    pattern_.reserve(actual_pattern.size());
    for (char c : actual_pattern) {
      pattern_.push_back(static_cast<char>(asciiToLower(static_cast<unsigned char>(c))));
    }
  } else {
    pattern_ = actual_pattern;
  }

  if (pattern_.empty()) {
    type_ = (has_anchor_start && has_anchor_end) ? LiteralType::Empty : LiteralType::Any;
  } else if (has_anchor_start && has_anchor_end && pattern_ == ".*") {
    type_ = LiteralType::Any;
  } else if (has_anchor_start && has_anchor_end && pattern_ == ".+") {
    type_ = LiteralType::NotEmpty;
  } else if (has_anchor_start && has_anchor_end) {
    type_ = LiteralType::Exact;
  } else if (has_anchor_start) {
    type_ = LiteralType::Prefix;
  } else if (has_anchor_end) {
    type_ = LiteralType::Suffix;
  } else {
    type_ = LiteralType::SubString;
  }
}
} // namespace LiteralMatch
} // namespace Common
} // namespace Wge