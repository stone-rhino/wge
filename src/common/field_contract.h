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

#include <algorithm>
#include <charconv>
#include <cstddef>
#include <cstdint>
#include <functional>
#include <limits>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Wge {
namespace Common {

/**
 * Positive-security field types and domain classifications for contract-first inline WAF routing.
 */
enum class FieldType : uint8_t {
  // Unconstrained field: enforce length/required only, then inspect normally with CRS.
  Any = 0,
  // Strict signed base-10 64-bit integer with optional [min_int, max_int] bounds.
  Int64,
  // Strict unsigned base-10 64-bit integer with optional [min_uint, max_uint] bounds.
  UInt64,
  // Exact 36-byte RFC 4122 UUID (xxxxxxxx-xxxx-xxxx-xxxx-xxxxxxxxxxxx).
  Uuid,
  // RFC-safe bounded email (<= 254 bytes, injection-safe local & DNS domain syntax).
  Email,
  // Strict ISO-8601 date (YYYY-MM-DD) or timestamp (YYYY-MM-DD[T ]HH:MM:SS(.frac)?(Z|[+-]HH:MM)?).
  Iso8601DateTime,
  // Strict ASCII alphanumeric [A-Za-z0-9]+.
  AsciiAlnum,
  // Exact match against a small allowed value set (sorted binary search).
  Enum,
  // Strict ASCII hexadecimal [0-9A-Fa-f]+.
  Hex,
  // Strict dotted-quad IPv4 (no leading-zero octal octets, prevents SSRF bypasses).
  Ipv4,
  // Domain label: natural-language prose (comments, descriptions) -> skip noisy SQLi/RCE CRS.
  FreeText,
  // Domain label: LLM messages[].content / source code -> skip SQLi/RCE CRS, route to AI/DLP.
  CodeOrPrompt,
};

/**
 * Inline-proxy routing verdict produced by FieldContract / EndpointContract validation.
 */
enum class ContractVerdict : uint8_t {
  // Strict positive-security type matched within bounds: safe to bypass CRS regexes.
  FastAllow = 0,
  // FreeText / CodeOrPrompt domain matched within bounds: skip noisy SQLi/RCE CRS rules and
  // route directly to DLP / AI prompt guardrails.
  SkipInjectionRules,
  // Schema, type, range, length, required, or unknown-field violation: block immediately.
  BlockViolation,
  // No strict contract matched (FieldType::Any or allowed unknown field): run normal WAF rules.
  InspectNormal,
};

/**
 * Specific schema violation cause when verdict == ContractVerdict::BlockViolation.
 */
enum class ViolationReason : uint8_t {
  None = 0,
  MissingRequired,
  UnknownField,
  TooShort,
  TooLong,
  TypeMismatch,
  RangeViolation,
  EnumMismatch,
};

/**
 * Zero-allocation validation outcome for a single field or full endpoint payload.
 */
struct FieldValidationResult {
  ContractVerdict verdict{ContractVerdict::InspectNormal};
  ViolationReason reason{ViolationReason::None};
  std::string_view field_name;

  [[nodiscard]] constexpr bool isBlocked() const noexcept {
    return verdict == ContractVerdict::BlockViolation;
  }
  [[nodiscard]] constexpr bool isFastAllow() const noexcept {
    return verdict == ContractVerdict::FastAllow;
  }
  [[nodiscard]] constexpr bool shouldSkipInjectionRules() const noexcept {
    return verdict == ContractVerdict::FastAllow ||
           verdict == ContractVerdict::SkipInjectionRules;
  }
};

namespace detail {

[[nodiscard]] constexpr bool isAsciiDigit(char c) noexcept { return c >= '0' && c <= '9'; }

[[nodiscard]] constexpr bool isAsciiAlpha(char c) noexcept {
  return (c >= 'a' && c <= 'z') || (c >= 'A' && c <= 'Z');
}

[[nodiscard]] constexpr bool isAsciiAlnum(char c) noexcept {
  return isAsciiAlpha(c) || isAsciiDigit(c);
}

[[nodiscard]] constexpr bool isAsciiHex(char c) noexcept {
  return isAsciiDigit(c) || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
}

[[nodiscard]] constexpr bool isLeapYear(int year) noexcept {
  return (year % 4 == 0 && year % 100 != 0) || (year % 400 == 0);
}

[[nodiscard]] constexpr int daysInMonth(int year, int month) noexcept {
  switch (month) {
  case 1:
  case 3:
  case 5:
  case 7:
  case 8:
  case 10:
  case 12:
    return 31;
  case 4:
  case 6:
  case 9:
  case 11:
    return 30;
  case 2:
    return isLeapYear(year) ? 29 : 28;
  default:
    return 0;
  }
}

[[nodiscard]] inline bool parseFixedDigits(std::string_view sv, size_t offset, size_t count,
                                           int& out) noexcept {
  if (offset + count > sv.size()) {
    return false;
  }
  int value = 0;
  for (size_t i = 0; i < count; ++i) {
    const char c = sv[offset + i];
    if (!isAsciiDigit(c)) {
      return false;
    }
    value = value * 10 + (c - '0');
  }
  out = value;
  return true;
}

[[nodiscard]] inline bool isValidUuid(std::string_view v) noexcept {
  if (v.size() != 36) {
    return false;
  }
  for (size_t i = 0; i < 36; ++i) {
    if (i == 8 || i == 13 || i == 18 || i == 23) {
      if (v[i] != '-') {
        return false;
      }
    } else if (!isAsciiHex(v[i])) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline bool isValidEmail(std::string_view v) noexcept {
  // RFC 5321 maximum path length is 254 octets; injection-safe positive-security subset.
  if (v.size() < 5 || v.size() > 254) {
    return false;
  }
  const size_t at = v.find('@');
  if (at == std::string_view::npos || at == 0 || at > 64 ||
      v.find('@', at + 1) != std::string_view::npos) {
    return false;
  }

  const std::string_view local = v.substr(0, at);
  const std::string_view domain = v.substr(at + 1);
  if (domain.size() < 3 || domain.size() > 253) {
    return false;
  }

  // Local part: [A-Za-z0-9._%+-], no leading/trailing dot, no consecutive dots.
  if (local.front() == '.' || local.back() == '.') {
    return false;
  }
  bool prev_dot = false;
  for (char c : local) {
    if (c == '.') {
      if (prev_dot) {
        return false;
      }
      prev_dot = true;
    } else {
      prev_dot = false;
      if (!isAsciiAlnum(c) && c != '_' && c != '%' && c != '+' && c != '-') {
        return false;
      }
    }
  }

  // Domain part: >= 2 dot-separated DNS labels, each 1..63 bytes of [A-Za-z0-9-],
  // no leading/trailing '-', and TLD >= 2 ASCII alpha chars.
  if (domain.front() == '.' || domain.back() == '.') {
    return false;
  }

  size_t label_count = 0;
  size_t pos = 0;
  std::string_view last_label;
  while (pos < domain.size()) {
    const size_t dot = domain.find('.', pos);
    const std::string_view label =
        (dot == std::string_view::npos) ? domain.substr(pos) : domain.substr(pos, dot - pos);
    if (label.empty() || label.size() > 63 || label.front() == '-' || label.back() == '-') {
      return false;
    }
    for (char c : label) {
      if (!isAsciiAlnum(c) && c != '-') {
        return false;
      }
    }
    ++label_count;
    last_label = label;
    if (dot == std::string_view::npos) {
      break;
    }
    pos = dot + 1;
  }

  if (label_count < 2 || last_label.size() < 2) {
    return false;
  }
  for (char c : last_label) {
    if (!isAsciiAlpha(c)) {
      return false;
    }
  }
  return true;
}

[[nodiscard]] inline bool isValidIso8601DateTime(std::string_view v) noexcept {
  if (v.size() < 10) {
    return false;
  }
  if (v[4] != '-' || v[7] != '-') {
    return false;
  }

  int year = 0;
  int month = 0;
  int day = 0;
  if (!parseFixedDigits(v, 0, 4, year) || !parseFixedDigits(v, 5, 2, month) ||
      !parseFixedDigits(v, 8, 2, day)) {
    return false;
  }
  if (month < 1 || month > 12 || day < 1 || day > daysInMonth(year, month)) {
    return false;
  }

  if (v.size() == 10) {
    return true;
  }

  if (v.size() < 19) {
    return false;
  }
  if (v[10] != 'T' && v[10] != 't' && v[10] != ' ') {
    return false;
  }
  if (v[13] != ':' || v[16] != ':') {
    return false;
  }

  int hour = 0;
  int minute = 0;
  int second = 0;
  if (!parseFixedDigits(v, 11, 2, hour) || !parseFixedDigits(v, 14, 2, minute) ||
      !parseFixedDigits(v, 17, 2, second)) {
    return false;
  }
  if (hour > 23 || minute > 59 || second > 59) {
    return false;
  }

  size_t pos = 19;
  if (pos < v.size() && v[pos] == '.') {
    ++pos;
    size_t frac_digits = 0;
    while (pos < v.size() && isAsciiDigit(v[pos])) {
      ++pos;
      ++frac_digits;
    }
    if (frac_digits == 0 || frac_digits > 9) {
      return false;
    }
  }

  if (pos == v.size()) {
    return true;
  }

  if (v[pos] == 'Z' || v[pos] == 'z') {
    return pos + 1 == v.size();
  }

  if (v[pos] == '+' || v[pos] == '-') {
    if (pos + 6 != v.size() || v[pos + 3] != ':') {
      return false;
    }
    int tz_hour = 0;
    int tz_min = 0;
    if (!parseFixedDigits(v, pos + 1, 2, tz_hour) || !parseFixedDigits(v, pos + 4, 2, tz_min)) {
      return false;
    }
    return tz_hour <= 23 && tz_min <= 59;
  }

  return false;
}

[[nodiscard]] inline bool isValidIpv4(std::string_view v) noexcept {
  if (v.size() < 7 || v.size() > 15) {
    return false;
  }

  size_t pos = 0;
  for (int octet = 0; octet < 4; ++octet) {
    if (pos >= v.size()) {
      return false;
    }
    const size_t start = pos;
    int val = 0;
    while (pos < v.size() && isAsciiDigit(v[pos])) {
      val = val * 10 + (v[pos] - '0');
      ++pos;
      if (pos - start > 3) {
        return false;
      }
    }
    const size_t digits = pos - start;
    if (digits == 0 || val > 255) {
      return false;
    }
    // Reject leading zeros (e.g. "010.0.0.1") to prevent octal IP SSRF parser differentials.
    if (digits > 1 && v[start] == '0') {
      return false;
    }

    if (octet < 3) {
      if (pos >= v.size() || v[pos] != '.') {
        return false;
      }
      ++pos;
    }
  }
  return pos == v.size();
}

} // namespace detail

/**
 * Positive-security schema contract for a single named input field.
 */
struct FieldContract {
  std::string name;
  FieldType type{FieldType::Any};
  size_t min_len{0};
  size_t max_len{0}; // 0 = no explicit max_len override
  bool required{false};
  int64_t min_int{std::numeric_limits<int64_t>::min()};
  int64_t max_int{std::numeric_limits<int64_t>::max()};
  uint64_t min_uint{0};
  uint64_t max_uint{std::numeric_limits<uint64_t>::max()};
  std::vector<std::string> enum_values;
  bool enum_sorted{false};

  /**
   * Sort and deduplicate `enum_values` once at configuration time to enable O(log N) zero-alloc
   * lookups on the request hot path.
   */
  void prepare() {
    if (type == FieldType::Enum && !enum_values.empty()) {
      std::sort(enum_values.begin(), enum_values.end());
      enum_values.erase(std::unique(enum_values.begin(), enum_values.end()), enum_values.end());
      enum_sorted = true;
    }
  }

  /**
   * Validate a field value against this contract with zero heap allocations.
   */
  [[nodiscard]] FieldValidationResult validate(std::string_view value) const noexcept {
    if (value.size() < min_len) {
      return {ContractVerdict::BlockViolation, ViolationReason::TooShort, name};
    }
    if (max_len > 0 && value.size() > max_len) {
      return {ContractVerdict::BlockViolation, ViolationReason::TooLong, name};
    }

    switch (type) {
    case FieldType::Any:
      return {ContractVerdict::InspectNormal, ViolationReason::None, name};

    case FieldType::FreeText:
    case FieldType::CodeOrPrompt:
      return {ContractVerdict::SkipInjectionRules, ViolationReason::None, name};

    case FieldType::Int64: {
      if (value.empty()) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      size_t start = 0;
      if (value[0] == '-') {
        if (value.size() == 1) {
          return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
        }
        start = 1;
      }
      for (size_t i = start; i < value.size(); ++i) {
        if (!detail::isAsciiDigit(value[i])) {
          return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
        }
      }
      int64_t parsed = 0;
      const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec == std::errc::result_out_of_range) {
        return {ContractVerdict::BlockViolation, ViolationReason::RangeViolation, name};
      }
      if (ec != std::errc{} || ptr != value.data() + value.size()) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      if (parsed < min_int || parsed > max_int) {
        return {ContractVerdict::BlockViolation, ViolationReason::RangeViolation, name};
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};
    }

    case FieldType::UInt64: {
      if (value.empty()) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      for (char c : value) {
        if (!detail::isAsciiDigit(c)) {
          return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
        }
      }
      uint64_t parsed = 0;
      const auto [ptr, ec] = std::from_chars(value.data(), value.data() + value.size(), parsed);
      if (ec == std::errc::result_out_of_range) {
        return {ContractVerdict::BlockViolation, ViolationReason::RangeViolation, name};
      }
      if (ec != std::errc{} || ptr != value.data() + value.size()) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      if (parsed < min_uint || parsed > max_uint) {
        return {ContractVerdict::BlockViolation, ViolationReason::RangeViolation, name};
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};
    }

    case FieldType::Uuid:
      if (!detail::isValidUuid(value)) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};

    case FieldType::Email:
      if (!detail::isValidEmail(value)) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};

    case FieldType::Iso8601DateTime:
      if (!detail::isValidIso8601DateTime(value)) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};

    case FieldType::AsciiAlnum:
      if (value.empty()) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      for (char c : value) {
        if (!detail::isAsciiAlnum(c)) {
          return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
        }
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};

    case FieldType::Hex:
      if (value.empty()) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      for (char c : value) {
        if (!detail::isAsciiHex(c)) {
          return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
        }
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};

    case FieldType::Ipv4:
      if (!detail::isValidIpv4(value)) {
        return {ContractVerdict::BlockViolation, ViolationReason::TypeMismatch, name};
      }
      return {ContractVerdict::FastAllow, ViolationReason::None, name};

    case FieldType::Enum: {
      if (enum_values.empty()) {
        return {ContractVerdict::BlockViolation, ViolationReason::EnumMismatch, name};
      }
      if (enum_sorted) {
        auto it = std::lower_bound(
            enum_values.begin(), enum_values.end(), value,
            [](const std::string& elem, std::string_view target) {
              return std::string_view(elem) < target;
            });
        if (it != enum_values.end() && std::string_view(*it) == value) {
          return {ContractVerdict::FastAllow, ViolationReason::None, name};
        }
      } else {
        for (const auto& elem : enum_values) {
          if (std::string_view(elem) == value) {
            return {ContractVerdict::FastAllow, ViolationReason::None, name};
          }
        }
      }
      return {ContractVerdict::BlockViolation, ViolationReason::EnumMismatch, name};
    }
    }

    return {ContractVerdict::InspectNormal, ViolationReason::None, name};
  }
};

/**
 * Endpoint-level positive-security contract grouping FieldContracts with unknown-field policy and
 * required-field enforcement. Thread-safe for concurrent reads once configured.
 */
class EndpointContract final {
public:
  explicit EndpointContract(bool allow_unknown_fields = true, std::string endpoint_name = "")
      : endpoint_name_(std::move(endpoint_name)), allow_unknown_fields_(allow_unknown_fields) {}

  void setAllowUnknownFields(bool allow) noexcept { allow_unknown_fields_ = allow; }
  [[nodiscard]] bool allowUnknownFields() const noexcept { return allow_unknown_fields_; }
  [[nodiscard]] const std::string& name() const noexcept { return endpoint_name_; }
  [[nodiscard]] size_t fieldCount() const noexcept { return fields_.size(); }
  [[nodiscard]] size_t requiredFieldCount() const noexcept { return required_fields_.size(); }

  /**
   * Register (or replace) a FieldContract on this endpoint. Prepares sorted enum tables.
   */
  void addField(FieldContract contract) {
    contract.prepare();
    const std::string key = contract.name;
    auto existing = fields_.find(key);
    if (existing != fields_.end()) {
      const bool was_required = existing->second.contract.required;
      const size_t old_req_idx = existing->second.required_index;
      existing->second.contract = std::move(contract);
      if (!was_required && existing->second.contract.required) {
        existing->second.required_index = required_fields_.size();
        required_fields_.push_back(existing->first);
      } else if (was_required && !existing->second.contract.required) {
        // Remove from required_fields_ and fix swapped entry's index.
        if (old_req_idx < required_fields_.size()) {
          const size_t last = required_fields_.size() - 1;
          if (old_req_idx != last) {
            required_fields_[old_req_idx] = std::move(required_fields_[last]);
            auto moved_it = fields_.find(required_fields_[old_req_idx]);
            if (moved_it != fields_.end()) {
              moved_it->second.required_index = old_req_idx;
            }
          }
          required_fields_.pop_back();
        }
        existing->second.required_index = kNotRequired;
      }
      return;
    }

    size_t req_idx = kNotRequired;
    if (contract.required) {
      req_idx = required_fields_.size();
      required_fields_.push_back(key);
    }
    fields_.emplace(key, Entry{std::move(contract), req_idx});
  }

  [[nodiscard]] const FieldContract* findField(std::string_view field_name) const noexcept {
    auto it = fields_.find(field_name);
    return (it != fields_.end()) ? &it->second.contract : nullptr;
  }

  /**
   * Validate a single `(field_name, value)` pair with zero heap allocations.
   */
  [[nodiscard]] FieldValidationResult validateField(std::string_view field_name,
                                                    std::string_view value) const noexcept {
    auto it = fields_.find(field_name);
    if (it == fields_.end()) {
      if (!allow_unknown_fields_) {
        return {ContractVerdict::BlockViolation, ViolationReason::UnknownField, field_name};
      }
      return {ContractVerdict::InspectNormal, ViolationReason::None, field_name};
    }
    return it->second.contract.validate(value);
  }

  /**
   * Validate a range of `(name, value)` pairs (any pair-like range supporting structured bindings
   * `const auto& [name, value]`). Enforces all FieldContracts, unknown-field policy, and required
   * fields. Zero heap allocations for endpoints with <= 64 required fields.
   */
  template <typename FieldRange>
  [[nodiscard]] FieldValidationResult validateAll(const FieldRange& fields) const {
    const size_t req_count = required_fields_.size();
    uint64_t seen_mask = 0;
    std::vector<uint8_t> seen_large;
    if (req_count > 64) {
      seen_large.assign(req_count, 0);
    }

    bool saw_inspect_normal = false;
    bool saw_skip_injection = false;

    for (const auto& [raw_name, raw_value] : fields) {
      const std::string_view fname(raw_name);
      const std::string_view fval(raw_value);
      auto it = fields_.find(fname);
      if (it == fields_.end()) {
        if (!allow_unknown_fields_) {
          return {ContractVerdict::BlockViolation, ViolationReason::UnknownField, fname};
        }
        saw_inspect_normal = true;
        continue;
      }

      const Entry& entry = it->second;
      if (entry.required_index != kNotRequired) {
        if (req_count <= 64) {
          seen_mask |= (uint64_t{1} << entry.required_index);
        } else {
          seen_large[entry.required_index] = 1;
        }
      }

      const FieldValidationResult res = entry.contract.validate(fval);
      if (res.isBlocked()) {
        return res;
      }
      if (res.verdict == ContractVerdict::InspectNormal) {
        saw_inspect_normal = true;
      } else if (res.verdict == ContractVerdict::SkipInjectionRules) {
        saw_skip_injection = true;
      }
    }

    // Verify all required fields were supplied.
    if (req_count > 0) {
      if (req_count <= 64) {
        const uint64_t full_mask =
            (req_count == 64) ? ~uint64_t{0} : ((uint64_t{1} << req_count) - 1);
        if (seen_mask != full_mask) {
          for (size_t i = 0; i < req_count; ++i) {
            if ((seen_mask & (uint64_t{1} << i)) == 0) {
              return {ContractVerdict::BlockViolation, ViolationReason::MissingRequired,
                      required_fields_[i]};
            }
          }
        }
      } else {
        for (size_t i = 0; i < req_count; ++i) {
          if (!seen_large[i]) {
            return {ContractVerdict::BlockViolation, ViolationReason::MissingRequired,
                    required_fields_[i]};
          }
        }
      }
    }

    if (saw_inspect_normal) {
      return {ContractVerdict::InspectNormal, ViolationReason::None, {}};
    }
    if (saw_skip_injection) {
      return {ContractVerdict::SkipInjectionRules, ViolationReason::None, {}};
    }
    return {ContractVerdict::FastAllow, ViolationReason::None, {}};
  }

private:
  struct TransparentStringHash {
    using is_transparent = void;
    size_t operator()(std::string_view sv) const noexcept {
      return std::hash<std::string_view>{}(sv);
    }
  };

  struct Entry {
    FieldContract contract;
    size_t required_index{kNotRequired};
  };

  static constexpr size_t kNotRequired = std::numeric_limits<size_t>::max();

  std::string endpoint_name_;
  bool allow_unknown_fields_{true};
  std::unordered_map<std::string, Entry, TransparentStringHash, std::equal_to<>> fields_;
  std::vector<std::string> required_fields_;
};

} // namespace Common
} // namespace Wge
