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
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace Wge {
namespace Common {

/**
 * Half-open byte span [start, end) describing a sensitive region to redact.
 */
struct RedactionSpan {
  size_t start{0};
  size_t end{0};
  std::string category{"REDACTED"};
  int priority{0};
  std::string replacement;

  [[nodiscard]] size_t length() const noexcept { return end > start ? (end - start) : 0; }
};

/**
 * Output of a redaction pass, including merged non-overlapping spans and optional reversible
 * placeholder-to-original token map for AI/LLM egress & ingress DLP pipelines.
 */
struct RedactionResult {
  std::string output;
  std::vector<RedactionSpan> merged_spans;
  std::unordered_map<std::string, std::string> token_to_original;
  size_t bytes_redacted{0};

  /**
   * Restore any reversible placeholder tokens appearing in `text` back to their original values
   * in a single non-recursive pass.
   */
  [[nodiscard]] std::string restore(std::string_view text) const;
};

/**
 * Deterministic byte-span redaction and masking engine.
 *
 * Capabilities:
 * - Deterministic overlap merging with priority resolution and input-bounds clamping.
 * - Static mask replacement (per-span custom replacement or default mask).
 * - Fixed-character length-preserving masking (both copy and zero-allocation in-place).
 * - Reversible placeholder tokenization (e.g. `[PII_1]`, `[EMAIL_1]`) with literal-text collision
 *   avoidance, optional deduplication of identical secrets, and single-pass non-recursive restore.
 */
class RedactionPlan final {
public:
  RedactionPlan() = default;

  void addSpan(size_t start, size_t end, std::string category = "REDACTED", int priority = 0,
               std::string replacement = "") {
    spans_.push_back(
        RedactionSpan{start, end, std::move(category), priority, std::move(replacement)});
  }

  void addSpan(RedactionSpan span) { spans_.push_back(std::move(span)); }

  void reserve(size_t count) { spans_.reserve(count); }
  void clear() noexcept { spans_.clear(); }
  [[nodiscard]] bool empty() const noexcept { return spans_.empty(); }
  [[nodiscard]] size_t rawSpanCount() const noexcept { return spans_.size(); }

  /**
   * Clamp all spans to [0, input_size], drop empty spans, sort deterministically, and merge
   * strictly overlapping intervals (adjacent spans [a, b) and [b, c) remain separate).
   */
  [[nodiscard]] std::vector<RedactionSpan> mergeSpans(size_t input_size) const {
    std::vector<RedactionSpan> normalized;
    normalized.reserve(spans_.size());
    for (const auto& s : spans_) {
      const size_t clamped_start = std::min(s.start, input_size);
      const size_t clamped_end = std::min(s.end, input_size);
      if (clamped_start < clamped_end) {
        normalized.push_back(
            RedactionSpan{clamped_start, clamped_end, s.category, s.priority, s.replacement});
      }
    }

    if (normalized.size() <= 1) {
      return normalized;
    }

    std::sort(normalized.begin(), normalized.end(),
              [](const RedactionSpan& a, const RedactionSpan& b) {
                if (a.start != b.start) {
                  return a.start < b.start;
                }
                if (a.priority != b.priority) {
                  return a.priority > b.priority;
                }
                if (a.end != b.end) {
                  return a.end > b.end;
                }
                if (a.category != b.category) {
                  return a.category < b.category;
                }
                return a.replacement < b.replacement;
              });

    std::vector<RedactionSpan> merged;
    merged.reserve(normalized.size());
    merged.push_back(std::move(normalized[0]));

    for (size_t i = 1; i < normalized.size(); ++i) {
      auto& current = merged.back();
      auto& next = normalized[i];
      if (next.start < current.end) {
        if (next.end > current.end) {
          current.end = next.end;
        }
        if (next.priority > current.priority) {
          current.priority = next.priority;
          current.category = std::move(next.category);
          current.replacement = std::move(next.replacement);
        }
      } else {
        merged.push_back(std::move(next));
      }
    }

    return merged;
  }

  /**
   * Replace each merged span with its custom `span.replacement` (if non-empty) or `default_mask`.
   */
  [[nodiscard]] RedactionResult applyStatic(std::string_view input,
                                            std::string_view default_mask = "[REDACTED]") const {
    RedactionResult result;
    result.merged_spans = mergeSpans(input.size());
    if (result.merged_spans.empty()) {
      result.output.assign(input);
      return result;
    }

    result.output.reserve(input.size());
    size_t cursor = 0;
    for (const auto& span : result.merged_spans) {
      result.output.append(input.data() + cursor, span.start - cursor);
      if (!span.replacement.empty()) {
        result.output.append(span.replacement);
      } else {
        result.output.append(default_mask);
      }
      result.bytes_redacted += (span.end - span.start);
      cursor = span.end;
    }
    result.output.append(input.data() + cursor, input.size() - cursor);
    return result;
  }

  /**
   * Replace every byte inside merged spans with `mask_char`, preserving exact byte length.
   */
  [[nodiscard]] RedactionResult applyMaskChar(std::string_view input, char mask_char = '*') const {
    RedactionResult result;
    result.merged_spans = mergeSpans(input.size());
    result.output.assign(input);
    for (const auto& span : result.merged_spans) {
      const size_t len = span.end - span.start;
      std::memset(result.output.data() + span.start, static_cast<unsigned char>(mask_char), len);
      result.bytes_redacted += len;
    }
    return result;
  }

  /**
   * Zero-allocation in-place masking of `buffer` using `mask_char`.
   * @return Number of bytes masked.
   */
  size_t applyInPlace(std::string& buffer, char mask_char = '*') const {
    auto merged = mergeSpans(buffer.size());
    size_t total = 0;
    for (const auto& span : merged) {
      const size_t len = span.end - span.start;
      std::memset(buffer.data() + span.start, static_cast<unsigned char>(mask_char), len);
      total += len;
    }
    return total;
  }

  /**
   * Replace each merged span with a deterministic reversible placeholder token `[<CATEGORY>_<N>]`
   * and populate `result.token_to_original` for round-trip restoration.
   *
   * If `deduplicate_values` is true, identical secrets within the same category share the same
   * placeholder token so downstream LLMs/services preserve entity coreference.
   */
  [[nodiscard]] RedactionResult applyReversible(std::string_view input,
                                                bool deduplicate_values = true) const {
    RedactionResult result;
    result.merged_spans = mergeSpans(input.size());
    if (result.merged_spans.empty()) {
      result.output.assign(input);
      return result;
    }

    result.output.reserve(input.size());
    std::unordered_map<std::string, uint64_t> category_counters;
    std::unordered_map<std::string, std::string> dedup_map;

    size_t cursor = 0;
    for (const auto& span : result.merged_spans) {
      result.output.append(input.data() + cursor, span.start - cursor);

      const std::string_view original = input.substr(span.start, span.end - span.start);
      const std::string category = span.category.empty() ? std::string("REDACTED") : span.category;

      std::string token;
      if (deduplicate_values) {
        std::string dedup_key;
        dedup_key.reserve(category.size() + 1 + original.size());
        dedup_key.append(category);
        dedup_key.push_back('\0');
        dedup_key.append(original);

        auto it = dedup_map.find(dedup_key);
        if (it != dedup_map.end()) {
          token = it->second;
        } else {
          token = allocateUniqueToken(category, input, category_counters, result.token_to_original);
          result.token_to_original.emplace(token, std::string(original));
          dedup_map.emplace(std::move(dedup_key), token);
        }
      } else {
        token = allocateUniqueToken(category, input, category_counters, result.token_to_original);
        result.token_to_original.emplace(token, std::string(original));
      }

      result.output.append(token);
      result.bytes_redacted += original.size();
      cursor = span.end;
    }

    result.output.append(input.data() + cursor, input.size() - cursor);
    return result;
  }

  /**
   * Restore placeholder tokens in `redacted` using `token_to_original` in a single left-to-right
   * non-recursive pass (restored text is never re-scanned).
   */
  [[nodiscard]] static std::string
  restore(std::string_view redacted,
          const std::unordered_map<std::string, std::string>& token_to_original) {
    if (redacted.empty() || token_to_original.empty()) {
      return std::string(redacted);
    }

    bool all_bracketed = true;
    size_t max_token_len = 0;
    std::unordered_map<std::string_view, std::string_view> lookup;
    lookup.reserve(token_to_original.size());
    for (const auto& [token, orig] : token_to_original) {
      if (token.empty()) {
        continue;
      }
      if (token.size() < 2 || token.front() != '[' || token.back() != ']' ||
          token.find(']', 1) != token.size() - 1) {
        all_bracketed = false;
      }
      max_token_len = std::max(max_token_len, token.size());
      lookup.emplace(std::string_view(token), std::string_view(orig));
    }

    if (lookup.empty()) {
      return std::string(redacted);
    }

    std::string out;
    out.reserve(redacted.size());

    if (all_bracketed) {
      size_t pos = 0;
      while (pos < redacted.size()) {
        const size_t open = redacted.find('[', pos);
        if (open == std::string_view::npos) {
          out.append(redacted.data() + pos, redacted.size() - pos);
          break;
        }
        out.append(redacted.data() + pos, open - pos);

        const size_t search_limit = std::min(redacted.size(), open + max_token_len);
        const std::string_view window = redacted.substr(open, search_limit - open);
        const size_t close_rel = window.find(']');
        if (close_rel != std::string_view::npos) {
          const std::string_view candidate = window.substr(0, close_rel + 1);
          auto it = lookup.find(candidate);
          if (it != lookup.end()) {
            out.append(it->second);
            pos = open + candidate.size();
            continue;
          }
        }

        out.push_back('[');
        pos = open + 1;
      }
      return out;
    }

    // General fallback for non-bracketed custom token formats: single-pass longest-match scan.
    size_t pos = 0;
    while (pos < redacted.size()) {
      const size_t max_len = std::min(max_token_len, redacted.size() - pos);
      bool matched = false;
      for (size_t len = max_len; len >= 1; --len) {
        auto it = lookup.find(redacted.substr(pos, len));
        if (it != lookup.end()) {
          out.append(it->second);
          pos += len;
          matched = true;
          break;
        }
      }
      if (!matched) {
        out.push_back(redacted[pos]);
        ++pos;
      }
    }
    return out;
  }

private:
  static std::string
  allocateUniqueToken(const std::string& category, std::string_view original_input,
                      std::unordered_map<std::string, uint64_t>& category_counters,
                      const std::unordered_map<std::string, std::string>& existing_tokens) {
    uint64_t& counter = category_counters[category];
    while (true) {
      ++counter;
      std::string candidate;
      candidate.reserve(category.size() + 24);
      candidate.push_back('[');
      candidate.append(category);
      candidate.push_back('_');
      candidate.append(std::to_string(counter));
      candidate.push_back(']');

      if (existing_tokens.find(candidate) == existing_tokens.end() &&
          original_input.find(candidate) == std::string_view::npos) {
        return candidate;
      }
    }
  }

private:
  std::vector<RedactionSpan> spans_;
};

inline std::string RedactionResult::restore(std::string_view text) const {
  return RedactionPlan::restore(text, token_to_original);
}

} // namespace Common
} // namespace Wge
