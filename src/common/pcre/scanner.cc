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
#include "scanner.h"

#ifndef PCRE2_STATIC
#define PCRE2_STATIC
#endif

#ifndef PCRE2_CODE_UNIT_WIDTH
#define PCRE2_CODE_UNIT_WIDTH 8
#else
#error PCRE2_CODE_UNIT_WIDTH was defined!
#endif

#include <assert.h>
#include <pcre2.h>

#include "../log.h"

namespace Wge {
namespace Common {
namespace Pcre {
ScratchPool Scanner::scratch_pool_;
thread_local Scratch* Scanner::per_thread_scratch_ = scratch_pool_.getScratch();

Scanner::Scanner(const std::string& pattern, bool case_less, bool captrue)
    : Scanner(std::string_view(pattern), case_less, captrue) {}

Scanner::Scanner(const std::string_view pattern, bool case_less, bool captrue)
    : pattern_(std::make_unique<Pattern>(pattern, case_less, captrue)) {
  if (pattern_ && pattern_->db()) {
    prefilter_ = RegexPrefilter::compile(pattern, case_less);
  }
}

Scanner::Scanner(const PatternList* pattern_list) : pattern_list_(pattern_list) {}

Scanner::~Scanner() {
  void* ctx = match_context_.load(std::memory_order_relaxed);
  if (ctx) {
    pcre2_match_context_free(static_cast<pcre2_match_context*>(ctx));
  }
}

const Pattern* Scanner::getPattern(uint64_t id) {
  assert(pattern_list_);
  if (!pattern_list_)
    [[unlikely]] { return nullptr; }

  return pattern_list_->get(id);
}

void Scanner::match(std::string_view subject,
                    std::vector<std::pair<size_t, size_t>>& result) const {
  assert(pattern_);
  if (!pattern_ || !pattern_->db())
    [[unlikely]] { return; }

  match(pattern_.get(), subject, result);
}

void Scanner::match(uint64_t id, std::string_view subject,
                    std::vector<std::pair<size_t, size_t>>& result) const {
  assert(pattern_list_);
  if (!pattern_list_)
    [[unlikely]] { return; }

  auto pattern = pattern_list_->get(id);
  if (pattern)
    [[likely]] { match(pattern, subject, result); }
}

void Scanner::match(const Pattern* pattern, std::string_view subject,
                    std::vector<std::pair<size_t, size_t>>& result) const {
  assert(pattern);
  if (!pattern || !pattern->db())
    [[unlikely]] { return; }

  auto* match_ctx =
      static_cast<pcre2_match_context*>(match_context_.load(std::memory_order_acquire));
  int rc = pcre2_match(static_cast<const pcre2_code_8*>(pattern->db()),
                       reinterpret_cast<const unsigned char*>(subject.data()), subject.length(), 0,
                       0, static_cast<pcre2_match_data_8*>(per_thread_scratch_->handle()),
                       match_ctx);
  if (rc < 0)
    [[likely]] {
      switch (rc) {
      case PCRE2_ERROR_NOMATCH:
        WGE_LOG_TRACE("pcre no match: {}", subject);
        break;
      case PCRE2_ERROR_MATCHLIMIT:
        WGE_LOG_TRACE("pcre match limit: {}", subject);
        break;
      default:
        break;
      }
      return;
    }

  if (rc == 0)
    [[unlikely]] {
      WGE_LOG_ERROR("ovector was not big enough for captured substring: {}", subject);
      return;
    }

  auto ovector = pcre2_get_ovector_pointer(
      reinterpret_cast<pcre2_match_data_8*>(per_thread_scratch_->handle()));
  for (int i = 0; i < rc; i++) {
    if (ovector[i * 2] != PCRE2_UNSET && ovector[i * 2 + 1] != PCRE2_UNSET) {
      result.emplace_back(ovector[i * 2], ovector[i * 2 + 1]);
    } else {
      result.emplace_back(0, 0);
    }
  }
}

bool Scanner::match(const Pattern* pattern, std::string_view subject) const {
  assert(pattern);
  if (!pattern || !pattern->db())
    [[unlikely]] { return false; }

  auto* match_ctx =
      static_cast<pcre2_match_context*>(match_context_.load(std::memory_order_acquire));
  int rc = pcre2_match(static_cast<const pcre2_code_8*>(pattern->db()),
                       reinterpret_cast<const unsigned char*>(subject.data()), subject.length(), 0,
                       0, static_cast<pcre2_match_data_8*>(per_thread_scratch_->handle()),
                       match_ctx);
  if (rc < 0)
    [[likely]] {
      switch (rc) {
      case PCRE2_ERROR_NOMATCH:
        WGE_LOG_TRACE("pcre no match: {}", subject);
        break;
      case PCRE2_ERROR_MATCHLIMIT:
        WGE_LOG_TRACE("pcre match limit: {}", subject);
        break;
      default:
        break;
      }
      return false;
    }

  if (rc == 0)
    [[unlikely]] {
      WGE_LOG_ERROR("ovector was not big enough for captured substring: {}", subject);
      return false;
    }

  return rc > 0;
}

bool Scanner::match(std::string_view subject) const { return match(pattern_.get(), subject); }

void Scanner::matchGlobal(std::string_view subject,
                          std::vector<std::pair<size_t, size_t>>& result) const {
  assert(pattern_);
  if (!pattern_ || !pattern_->db())
    [[unlikely]] { return; }

  return matchGlobal(pattern_.get(), subject, result);
}

void Scanner::matchGlobal(uint64_t id, std::string_view subject,
                          std::vector<std::pair<size_t, size_t>>& result) const {
  assert(pattern_list_);
  if (!pattern_list_)
    [[unlikely]] { return; }

  auto pattern = pattern_list_->get(id);
  if (pattern)
    [[likely]] { return matchGlobal(pattern, subject, result); }
}

void Scanner::matchGlobal(const Pattern* pattern, std::string_view subject,
                          std::vector<std::pair<size_t, size_t>>& result) const {
  assert(pattern);
  if (!pattern || !pattern->db())
    [[unlikely]] { return; }

  auto* match_ctx =
      static_cast<pcre2_match_context*>(match_context_.load(std::memory_order_acquire));
  int rc = 0;
  size_t start_offset = 0;
  while (start_offset <= subject.length()) {
    rc = pcre2_match(reinterpret_cast<const pcre2_code_8*>(pattern->db()),
                     reinterpret_cast<const unsigned char*>(subject.data()), subject.length(),
                     start_offset, 0,
                     reinterpret_cast<pcre2_match_data_8*>(per_thread_scratch_->handle()),
                     match_ctx);
    if (rc <= 0) {
      break;
    }

    auto ovector = pcre2_get_ovector_pointer(
        reinterpret_cast<pcre2_match_data_8*>(per_thread_scratch_->handle()));
    if (ovector[0] != PCRE2_UNSET && ovector[1] != PCRE2_UNSET) {
      result.emplace_back(ovector[0], ovector[1]);
      start_offset = (ovector[1] > ovector[0]) ? ovector[1] : (ovector[1] + 1);
    } else {
      break;
    }
  }
}

void Scanner::setMatchLimit(size_t match_limit) {
  if (match_context_.load(std::memory_order_acquire) != nullptr)
    [[likely]] { return; }

  std::lock_guard<std::mutex> locker(match_context_mutex_);
  if (match_context_.load(std::memory_order_relaxed) == nullptr) {
    pcre2_match_context* ctx = pcre2_match_context_create(nullptr);
    pcre2_set_match_limit(ctx, match_limit);
    match_context_.store(ctx, std::memory_order_release);
  }
}
} // namespace Pcre
} // namespace Common
} // namespace Wge