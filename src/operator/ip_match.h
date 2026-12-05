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

#include <array>
#include <optional>

#include <arpa/inet.h>

#include "operator_base.h"

namespace Wge {
namespace Operator {
/**
 * Performs a fast ipv4 or ipv6 match of REMOTE_ADDR variable data. Can handle the following
 * formats:
 * Full IPv4 Address - 192.168.1.100
 * Network Block/CIDR Address - 192.168.1.0/24
 * Full IPv6 Address - 2001:db8:85a3:8d3:1319:8a2e:370:7348
 * Network Block/CIDR Address - 2001:db8:85a3:8d3:1319:8a2e:370:0/24
 */
class IpMatch final : public OperatorBase {
  DECLARE_OPERATOR_NAME(ipMatch);

public:
  IpMatch(std::string&& literal_value, bool is_not, std::string_view curr_rule_file_path)
      : OperatorBase(std::move(literal_value), is_not) {
    auto pos = literal_value_.find('/');
    if (pos == std::string::npos) {
      if (literal_value_.find(':') == std::string::npos) {
        valid_ip_ = ::inet_pton(AF_INET, literal_value_.c_str(), &ipv4_) == 1;
      } else {
        ipv6_.emplace();
        valid_ip_ = ::inet_pton(AF_INET6, literal_value_.c_str(), ipv6_->data()) == 1;
      }
    } else {
      int raw_mask = ::atoi(literal_value_.substr(pos + 1).c_str());
      uint32_t clamped_mask = raw_mask < 0 ? 0u : static_cast<uint32_t>(raw_mask);
      if (literal_value_.find(':') == std::string::npos) {
        valid_ip_ = ::inet_pton(AF_INET, literal_value_.substr(0, pos).c_str(), &ipv4_) == 1;
        mask_ = clamped_mask > 32 ? 32 : clamped_mask;
      } else {
        ipv6_.emplace();
        valid_ip_ =
            ::inet_pton(AF_INET6, literal_value_.substr(0, pos).c_str(), ipv6_->data()) == 1;
        mask_ = clamped_mask > 128 ? 128 : clamped_mask;
      }
    }
  }

  IpMatch(std::unique_ptr<Macro::MacroBase>&& macro, bool is_not,
          std::string_view curr_rule_file_path)
      : OperatorBase(std::move(macro), is_not) {
    // Not supported macro expansion
    UNREACHABLE();
  }

public:
  void evaluate(Transaction& t, const Common::Variant& operand, Results& results) const override {
    performComparison<std::string_view, std::string_view>(
        t, operand, literal_value_, results,
        [](Transaction& t, std::string_view left_operand, std::string_view right_operand,
           Results& results, void* user_data) {
          const IpMatch* obj = reinterpret_cast<const IpMatch*>(user_data);

          // Match the IP address
          // FIXME(zhouyu 2025-03-10): To avoid call inet_pton every time, may be we can add a
          // std::array<uint32_t, 4> type that store the ip address into the Common::Variant and
          // initialize it when Transaction::processConnection is called. But this will decrease the
          // maintainability of the code. I don't think it is worth it.
          if (!obj->mask_.has_value()) {
            results.emplace_back(left_operand == right_operand);
          } else {
            if (!obj->valid_ip_) {
              results.emplace_back(false);
              return;
            }

            // Copy the operand to a null-terminated string for inet_pton
            std::string ip(left_operand.data(), left_operand.size());

            if (!obj->ipv6_.has_value()) {
              uint32_t ip_value = 0;
              if (::inet_pton(AF_INET, ip.c_str(), &ip_value) != 1) {
                results.emplace_back(false);
                return;
              }
              results.emplace_back(applyMask4(ip_value, obj->mask_.value()) ==
                                   applyMask4(obj->ipv4_, obj->mask_.value()));
            } else {
              std::array<uint32_t, 4> ip_value{};
              if (::inet_pton(AF_INET6, ip.c_str(), ip_value.data()) != 1) {
                results.emplace_back(false);
                return;
              }
              results.emplace_back(applyMask6(ip_value, obj->mask_.value()) ==
                                   applyMask6(obj->ipv6_.value(), obj->mask_.value()));
            }
          }
        },
        const_cast<IpMatch*>(this));
  }

private:
  static uint32_t applyMask4(uint32_t ip, uint32_t mask) {
    if (mask == 0) {
      return 0;
    }
    return ip & htonl(0xFFFFFFFFu << (32 - mask));
  }

  static std::array<uint32_t, 4> applyMask6(const std::array<uint32_t, 4>& ip, uint32_t mask) {
    std::array<uint32_t, 4> masked_ip = ip;
    uint32_t full_blocks = (128 - mask) / 32;
    uint32_t remaining_bits = (128 - mask) % 32;

    for (size_t i = 0; i < 4; ++i) {
      if (i < full_blocks) {
        // Full mask
        masked_ip[i] &= 0xFFFFFFFFu;
      } else if (i == full_blocks) {
        // Partial mask
        if (remaining_bits == 0) {
          masked_ip[i] = 0;
        } else {
          masked_ip[i] &= htonl(0xFFFFFFFFu << (32 - remaining_bits));
        }
      } else {
        // No mask
        masked_ip[i] = 0;
      }
    }

    return masked_ip;
  };

private:
  uint32_t ipv4_{0};
  std::optional<std::array<uint32_t, 4>> ipv6_;
  std::optional<uint32_t> mask_;
  bool valid_ip_{false};
};
} // namespace Operator
} // namespace Wge