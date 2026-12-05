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
#include "property_store.h"

#include <algorithm>
#include <cctype>
#include <charconv>
#include <cmath>
#include <exception>
#include <sstream>

#include <boost/property_tree/json_parser.hpp>

#include "log.h"

namespace Wge {
namespace Common {
namespace {
// Linear pre-scan to reject deeply nested JSON before Boost's recursive read_json can overflow the
// call stack on an Envoy worker thread.
bool checkJsonNestingDepth(std::string_view json, size_t max_depth) noexcept {
  if (max_depth == 0) {
    return true;
  }

  size_t depth = 0;
  bool in_string = false;
  bool escaped = false;
  for (char c : json) {
    if (in_string) {
      if (escaped) {
        escaped = false;
      } else if (c == '\\') {
        escaped = true;
      } else if (c == '"') {
        in_string = false;
      }
      continue;
    }

    if (c == '"') {
      in_string = true;
    } else if (c == '{' || c == '[') {
      if (++depth > max_depth) {
        return false;
      }
    } else if (c == '}' || c == ']') {
      if (depth > 0) {
        --depth;
      }
    }
  }
  return true;
}
} // namespace

std::expected<bool, std::string> PropertyStore::loadFromJsonString(const std::string& json_string,
                                                                   size_t max_depth) {
  if (!checkJsonNestingDepth(json_string, max_depth)) {
    std::string err =
        "Property tree JSON nesting depth exceeds limit (" + std::to_string(max_depth) + ")";
    WGE_LOG_ERROR("{}", err);
    return std::unexpected<std::string>(std::move(err));
  }

  std::istringstream iss(json_string);
  boost::property_tree::ptree temp_ptree;
  try {
    boost::property_tree::read_json(iss, temp_ptree);
  } catch (const boost::property_tree::json_parser_error& e) {
    WGE_LOG_ERROR("Failed to parse property tree JSON string: {}", e.what());
    return std::unexpected<std::string>(e.what());
  } catch (const std::exception& e) {
    WGE_LOG_ERROR("Failed to parse property tree JSON string: {}", e.what());
    return std::unexpected<std::string>(e.what());
  }

  StringArena new_pool;
  new_pool.reserve(json_string.size());
  PropertyTree new_tree;
  convertPtreeToPropertyTree(temp_ptree, new_tree, new_pool);

  // Transactional commit: replace existing state only after full conversion succeeds.
  property_tree_.clear();
  string_pool_ = std::move(new_pool);
  property_tree_ = std::move(new_tree);
  property_tree_.rebindParentPointers(nullptr);

  return true;
}

void PropertyStore::convertPtreeToPropertyTree(const boost::property_tree::ptree& src,
                                               Common::PropertyTree& dest, StringArena& pool) {
  // The array detection: non-empty and all keys are empty strings
  bool is_array = !src.empty() && std::all_of(src.begin(), src.end(), [](const auto& pair) {
    return pair.first.empty();
  });

  if (is_array) {
    for (const auto& [_, child_tree] : src) {
      if (child_tree.empty()) {
        // Leaf node - convert the value
        dest.push_back(std::make_pair("", Common::PropertyTree(&dest)));
        Common::PropertyTree* new_tree = static_cast<Common::PropertyTree*>(&dest.back().second);
        new_tree->put("", convertValue(child_tree.data(), &dest, pool));
      } else {
        // Branch node - recursively convert children
        dest.push_back(std::make_pair("", Common::PropertyTree(&dest)));
        Common::PropertyTree* new_tree = static_cast<Common::PropertyTree*>(&dest.back().second);
        convertPtreeToPropertyTree(child_tree, *new_tree, pool);
      }
    }
  } else {
    for (const auto& [key, child_tree] : src) {
      if (child_tree.empty()) {
        // Leaf node - convert the value
        dest.put(key, convertValue(child_tree.data(), &dest, pool));
      } else {
        // Branch node - recursively convert children
        Common::PropertyTree* new_tree =
            static_cast<Common::PropertyTree*>(&dest.put_child(key, Common::PropertyTree(&dest)));
        convertPtreeToPropertyTree(child_tree, *new_tree, pool);
      }
    }
  }
}

Common::PropertyTreeValue PropertyStore::convertValue(const std::string& value,
                                                      Common::PropertyTree* parent,
                                                      StringArena& pool) {
  if (value.empty()) {
    return {std::monostate{}, parent};
  }

  // Try to parse as boolean or null
  if (value == "true") {
    return {int64_t{1}, parent};
  } else if (value == "false") {
    return {int64_t{0}, parent};
  } else if (value == "null") {
    return {std::monostate{}, parent};
  }

  // Try to parse as number (integer or floating point)
  bool has_dot = false;
  bool is_valid_number = true;
  size_t digit_count = 0;
  for (size_t i = 0; i < value.size() && is_valid_number; ++i) {
    const unsigned char c = static_cast<unsigned char>(value[i]);
    if (c == '.') {
      if (has_dot || i == 0 || (i == 1 && value[0] == '-') || i == value.size() - 1) {
        is_valid_number = false;
      } else {
        has_dot = true;
      }
    } else if (c == '-') {
      if (i != 0 || value.size() == 1) {
        is_valid_number = false;
      }
    } else if (std::isdigit(c)) {
      ++digit_count;
    } else {
      is_valid_number = false;
    }
  }

  if (is_valid_number && digit_count > 0) {
    if (has_dot) {
      // Parse as floating point and convert to fixed-point integer (multiply by 100)
      double double_value = 0.0;
      const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(),
                                             double_value);
      constexpr double kMaxSafeScaledSource = 9.0e16; // * 100 stays well within int64_t range
      if (ec == std::errc{} && ptr == value.data() + value.size() && std::isfinite(double_value) &&
          std::abs(double_value) <= kMaxSafeScaledSource) {
        return {static_cast<int64_t>(std::round(double_value * 100.0)), parent};
      }
    } else {
      // Parse as integer
      int64_t int_value = 0;
      const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), int_value);
      if (ec == std::errc{} && ptr == value.data() + value.size()) {
        return {int_value, parent};
      }
    }
  }

  return {pool.append(value), parent};
}

} // namespace Common
} // namespace Wge
