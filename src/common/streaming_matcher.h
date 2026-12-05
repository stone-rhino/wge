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
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <hs/hs.h>

namespace Wge {
namespace Common {

/**
 * Pattern specification for Hyperscan HS_MODE_STREAM compilation.
 */
struct StreamingPattern {
  uint32_t id{0};
  std::string expression;
  bool literal{false};
  bool caseless{false};
  bool som_leftmost{false};
  bool single_match{false};
  bool dotall{false};
};

/**
 * Match event delivered by StreamingMatcher::Stream across chunked/SSE input streams.
 * Offsets `from` (when som_leftmost is enabled) and `to` are cumulative byte offsets from the start
 * of the stream.
 */
struct StreamMatch {
  uint32_t id{0};
  uint64_t from{0};
  uint64_t to{0};
  unsigned int flags{0};
};

/**
 * Configuration bounds for StreamingMatcher.
 */
struct StreamingMatcherConfig {
  // Maximum number of cloned hs_scratch_t instances retained in the thread-safe scratch pool.
  size_t max_cached_scratches{64};
  // Default maximum cumulative bytes scanned per Stream (0 = unlimited).
  uint64_t max_stream_bytes{0};
  // Hyperscan SOM horizon mode used when any pattern enables `som_leftmost`.
  unsigned int som_horizon_mode{HS_MODE_SOM_HORIZON_MEDIUM};
};

/**
 * Thread-safe, RAII C++23 wrapper over Hyperscan HS_MODE_STREAM for chunked HTTP body and AI/SSE
 * streaming inspection & DLP scanning.
 *
 * Production Envoy safety properties:
 * - Zero thread_local variables (100% safe for libwge.so dlclose() unload).
 * - Bounded scratch pool: worker threads borrow an exclusive hs_scratch_t* only for the duration of
 *   scan()/close()/reset(), so thousands of idle concurrent streams consume only fixed hs_stream_t
 *   state without per-stream scratch overhead or TSan data races.
 * - RAII Stream holds a shared_ptr<const StreamingMatcher> so active streams stay valid across
 *   control-plane ruleset hot-reloads and automatically close their hs_stream_t* on destruction.
 */
class StreamingMatcher final : public std::enable_shared_from_this<StreamingMatcher> {
private:
  struct PrivateTag {};

  struct CallbackContext {
    const std::function<bool(const StreamMatch&)>* callback{nullptr};
    std::exception_ptr exception;
  };

  class ScratchGuard final {
  public:
    explicit ScratchGuard(const StreamingMatcher& matcher)
        : matcher_(matcher), scratch_(matcher.acquireScratch()) {}

    ~ScratchGuard() {
      if (scratch_) {
        matcher_.releaseScratch(scratch_);
      }
    }

    ScratchGuard(const ScratchGuard&) = delete;
    ScratchGuard& operator=(const ScratchGuard&) = delete;

    [[nodiscard]] hs_scratch_t* get() const noexcept { return scratch_; }
    [[nodiscard]] explicit operator bool() const noexcept { return scratch_ != nullptr; }

  private:
    const StreamingMatcher& matcher_;
    hs_scratch_t* scratch_{nullptr};
  };

public:
  /**
   * Callback invoked on each Hyperscan stream match.
   * Return true to continue scanning, or false to stop scanning immediately.
   */
  using MatchCallback = std::function<bool(const StreamMatch&)>;

  /**
   * Move-only RAII handle representing a single open Hyperscan stream.
   */
  class Stream final {
  public:
    Stream() = default;

    Stream(std::shared_ptr<const StreamingMatcher> matcher, hs_stream_t* stream,
           uint64_t max_bytes) noexcept
        : matcher_(std::move(matcher)), stream_(stream), max_bytes_(max_bytes) {}

    ~Stream() { closeSilently(); }

    Stream(const Stream&) = delete;
    Stream& operator=(const Stream&) = delete;

    Stream(Stream&& other) noexcept
        : matcher_(std::move(other.matcher_)), stream_(std::exchange(other.stream_, nullptr)),
          bytes_scanned_(std::exchange(other.bytes_scanned_, 0)),
          max_bytes_(std::exchange(other.max_bytes_, 0)),
          byte_limit_exceeded_(std::exchange(other.byte_limit_exceeded_, false)),
          terminated_(std::exchange(other.terminated_, false)) {}

    Stream& operator=(Stream&& other) noexcept {
      if (this != &other) {
        closeSilently();
        matcher_ = std::move(other.matcher_);
        stream_ = std::exchange(other.stream_, nullptr);
        bytes_scanned_ = std::exchange(other.bytes_scanned_, 0);
        max_bytes_ = std::exchange(other.max_bytes_, 0);
        byte_limit_exceeded_ = std::exchange(other.byte_limit_exceeded_, false);
        terminated_ = std::exchange(other.terminated_, false);
      }
      return *this;
    }

    /**
     * Feed a data chunk into the Hyperscan stream.
     * @param chunk Byte slice to scan
     * @param cb Optional match callback (return false from callback to terminate scanning early)
     * @return Number of bytes actually scanned from `chunk`, or an error string
     */
    std::expected<size_t, std::string> scan(std::string_view chunk,
                                            const MatchCallback& cb = nullptr) {
      if (!stream_ || !matcher_) {
        return std::unexpected<std::string>("StreamingMatcher::Stream is closed");
      }
      if (terminated_ || chunk.empty()) {
        return size_t{0};
      }

      std::string_view slice = chunk;
      if (max_bytes_ > 0) {
        if (bytes_scanned_ >= max_bytes_) {
          byte_limit_exceeded_ = true;
          return size_t{0};
        }
        const uint64_t remaining = max_bytes_ - bytes_scanned_;
        if (slice.size() > remaining) {
          slice = slice.substr(0, static_cast<size_t>(remaining));
          byte_limit_exceeded_ = true;
        }
      }

      ScratchGuard guard(*matcher_);
      if (!guard) {
        return std::unexpected<std::string>("Failed to clone Hyperscan scratch space");
      }

      CallbackContext ctx{cb ? &cb : nullptr, nullptr};
      match_event_handler handler = cb ? &StreamingMatcher::onHsMatch : nullptr;
      void* handler_ctx = cb ? static_cast<void*>(&ctx) : nullptr;

      constexpr size_t kMaxSliceLen = static_cast<size_t>(1u) << 30; // 1 GiB (< UINT_MAX)
      size_t scanned = 0;
      while (scanned < slice.size()) {
        const size_t piece_len = std::min(slice.size() - scanned, kMaxSliceLen);
        const hs_error_t err =
            ::hs_scan_stream(stream_, slice.data() + scanned, static_cast<unsigned int>(piece_len),
                             0, guard.get(), handler, handler_ctx);
        scanned += piece_len;
        bytes_scanned_ += piece_len;

        if (ctx.exception) {
          terminated_ = true;
          std::rethrow_exception(ctx.exception);
        }

        if (err == HS_SCAN_TERMINATED) {
          terminated_ = true;
          break;
        }
        if (err != HS_SUCCESS) {
          return std::unexpected<std::string>("hs_scan_stream failed with error code " +
                                              std::to_string(err));
        }
      }

      return scanned;
    }

    /**
     * Convenience wrapper that scans `chunk` and appends all matches to `out`.
     */
    std::expected<size_t, std::string> scanCollect(std::string_view chunk,
                                                   std::vector<StreamMatch>& out) {
      return scan(chunk, [&out](const StreamMatch& m) {
        out.push_back(m);
        return true;
      });
    }

    /**
     * Close the stream and flush any end-of-data (EOD) matches via `cb`. Idempotent.
     */
    std::expected<void, std::string> close(const MatchCallback& cb = nullptr) {
      if (!stream_) {
        return {};
      }

      hs_stream_t* raw = std::exchange(stream_, nullptr);
      if (!matcher_ || !cb || terminated_) {
        ::hs_close_stream(raw, nullptr, nullptr, nullptr);
        return {};
      }

      ScratchGuard guard(*matcher_);
      if (!guard) {
        ::hs_close_stream(raw, nullptr, nullptr, nullptr);
        return std::unexpected<std::string>("Failed to clone Hyperscan scratch space on close");
      }

      CallbackContext ctx{&cb, nullptr};
      const hs_error_t err = ::hs_close_stream(raw, guard.get(), &StreamingMatcher::onHsMatch, &ctx);
      if (ctx.exception) {
        std::rethrow_exception(ctx.exception);
      }
      if (err != HS_SUCCESS && err != HS_SCAN_TERMINATED) {
        return std::unexpected<std::string>("hs_close_stream failed with error code " +
                                            std::to_string(err));
      }
      return {};
    }

    /**
     * Convenience wrapper that closes the stream and appends any EOD matches to `out`.
     */
    std::expected<void, std::string> closeCollect(std::vector<StreamMatch>& out) {
      return close([&out](const StreamMatch& m) {
        out.push_back(m);
        return true;
      });
    }

    /**
     * Reset an open stream to its initial state without reallocating `hs_stream_t`, delivering any
     * EOD matches from the previous logical message first.
     */
    std::expected<void, std::string> reset(const MatchCallback& cb = nullptr) {
      if (!stream_ || !matcher_) {
        return std::unexpected<std::string>("StreamingMatcher::Stream is closed");
      }

      ScratchGuard guard(*matcher_);
      if (!guard) {
        return std::unexpected<std::string>("Failed to clone Hyperscan scratch space on reset");
      }

      CallbackContext ctx{cb ? &cb : nullptr, nullptr};
      match_event_handler handler = cb ? &StreamingMatcher::onHsMatch : nullptr;
      void* handler_ctx = cb ? static_cast<void*>(&ctx) : nullptr;

      const hs_error_t err = ::hs_reset_stream(stream_, 0, guard.get(), handler, handler_ctx);
      bytes_scanned_ = 0;
      byte_limit_exceeded_ = false;
      terminated_ = false;

      if (ctx.exception) {
        std::rethrow_exception(ctx.exception);
      }
      if (err != HS_SUCCESS && err != HS_SCAN_TERMINATED) {
        return std::unexpected<std::string>("hs_reset_stream failed with error code " +
                                            std::to_string(err));
      }
      return {};
    }

    [[nodiscard]] bool isOpen() const noexcept { return stream_ != nullptr; }
    [[nodiscard]] uint64_t bytesScanned() const noexcept { return bytes_scanned_; }
    [[nodiscard]] bool byteLimitExceeded() const noexcept { return byte_limit_exceeded_; }
    [[nodiscard]] bool isTerminated() const noexcept { return terminated_; }

  private:
    void closeSilently() noexcept {
      if (stream_) {
        hs_stream_t* raw = std::exchange(stream_, nullptr);
        ::hs_close_stream(raw, nullptr, nullptr, nullptr);
      }
    }

  private:
    std::shared_ptr<const StreamingMatcher> matcher_;
    hs_stream_t* stream_{nullptr};
    uint64_t bytes_scanned_{0};
    uint64_t max_bytes_{0};
    bool byte_limit_exceeded_{false};
    bool terminated_{false};
  };

public:
  StreamingMatcher(PrivateTag, hs_database_t* db, hs_scratch_t* prototype_scratch,
                   size_t stream_state_size, size_t pattern_count,
                   StreamingMatcherConfig config) noexcept
      : db_(db), prototype_scratch_(prototype_scratch), stream_state_size_(stream_state_size),
        pattern_count_(pattern_count), config_(config) {}

  ~StreamingMatcher() {
    {
      std::lock_guard<std::mutex> lock(scratch_pool_mutex_);
      for (hs_scratch_t* s : free_scratches_) {
        if (s) {
          ::hs_free_scratch(s);
        }
      }
      free_scratches_.clear();
    }
    if (prototype_scratch_) {
      ::hs_free_scratch(prototype_scratch_);
      prototype_scratch_ = nullptr;
    }
    if (db_) {
      ::hs_free_database(db_);
      db_ = nullptr;
    }
  }

  StreamingMatcher(const StreamingMatcher&) = delete;
  StreamingMatcher& operator=(const StreamingMatcher&) = delete;
  StreamingMatcher(StreamingMatcher&&) = delete;
  StreamingMatcher& operator=(StreamingMatcher&&) = delete;

  /**
   * Compile a set of patterns into an immutable Hyperscan HS_MODE_STREAM database.
   */
  static std::expected<std::shared_ptr<StreamingMatcher>, std::string>
  compile(const std::vector<StreamingPattern>& patterns, StreamingMatcherConfig config = {}) {
    if (patterns.empty()) {
      return std::unexpected<std::string>("StreamingMatcher requires at least one pattern");
    }

    const bool all_literal = std::all_of(patterns.begin(), patterns.end(),
                                         [](const StreamingPattern& p) { return p.literal; });
    const bool any_som = std::any_of(patterns.begin(), patterns.end(),
                                     [](const StreamingPattern& p) { return p.som_leftmost; });

    unsigned int mode = HS_MODE_STREAM;
    if (any_som) {
      unsigned int som_mode = config.som_horizon_mode;
      if (som_mode != HS_MODE_SOM_HORIZON_SMALL && som_mode != HS_MODE_SOM_HORIZON_MEDIUM &&
          som_mode != HS_MODE_SOM_HORIZON_LARGE) {
        som_mode = HS_MODE_SOM_HORIZON_MEDIUM;
      }
      mode |= som_mode;
    }

    std::vector<std::string> storage;
    storage.reserve(patterns.size());
    std::vector<const char*> expr_ptrs;
    std::vector<unsigned int> flags;
    std::vector<unsigned int> ids;
    std::vector<size_t> lens;
    expr_ptrs.reserve(patterns.size());
    flags.reserve(patterns.size());
    ids.reserve(patterns.size());
    lens.reserve(patterns.size());

    for (const auto& p : patterns) {
      if (all_literal) {
        storage.push_back(p.expression);
      } else {
        storage.push_back(p.literal ? escapeRegexLiteral(p.expression) : p.expression);
      }
      expr_ptrs.push_back(storage.back().c_str());
      lens.push_back(storage.back().size());
      ids.push_back(p.id);

      unsigned int f = 0;
      if (p.caseless) {
        f |= HS_FLAG_CASELESS;
      }
      if (p.som_leftmost) {
        f |= HS_FLAG_SOM_LEFTMOST;
      }
      if (p.single_match) {
        f |= HS_FLAG_SINGLEMATCH;
      }
      if (!all_literal && p.dotall) {
        f |= HS_FLAG_DOTALL;
      }
      flags.push_back(f);
    }

    hs_database_t* db = nullptr;
    hs_compile_error_t* compile_err = nullptr;
    hs_error_t err = HS_SUCCESS;

    if (all_literal) {
      err = ::hs_compile_lit_multi(expr_ptrs.data(), flags.data(), ids.data(), lens.data(),
                                   static_cast<unsigned int>(patterns.size()), mode, nullptr, &db,
                                   &compile_err);
    } else {
      err = ::hs_compile_multi(expr_ptrs.data(), flags.data(), ids.data(),
                               static_cast<unsigned int>(patterns.size()), mode, nullptr, &db,
                               &compile_err);
    }

    if (err != HS_SUCCESS || !db) {
      std::string msg = "Hyperscan stream compile failed";
      if (compile_err) {
        msg += ": ";
        if (compile_err->message) {
          msg += compile_err->message;
        }
        msg += " (expression index " + std::to_string(compile_err->expression) + ")";
        ::hs_free_compile_error(compile_err);
      } else {
        msg += " (error code " + std::to_string(err) + ")";
      }
      if (db) {
        ::hs_free_database(db);
      }
      return std::unexpected<std::string>(std::move(msg));
    }

    hs_scratch_t* proto_scratch = nullptr;
    err = ::hs_alloc_scratch(db, &proto_scratch);
    if (err != HS_SUCCESS || !proto_scratch) {
      ::hs_free_database(db);
      return std::unexpected<std::string>("hs_alloc_scratch failed with error code " +
                                          std::to_string(err));
    }

    size_t stream_size = 0;
    if (::hs_stream_size(db, &stream_size) != HS_SUCCESS) {
      stream_size = 0;
    }

    return std::make_shared<StreamingMatcher>(PrivateTag{}, db, proto_scratch, stream_size,
                                              patterns.size(), config);
  }

  /**
   * Open a new RAII Hyperscan stream.
   * @param max_bytes_override Optional per-stream byte limit; 0 uses matcher's config default.
   */
  [[nodiscard]] std::expected<Stream, std::string> openStream(uint64_t max_bytes_override = 0) const {
    hs_stream_t* raw_stream = nullptr;
    const hs_error_t err = ::hs_open_stream(db_, 0, &raw_stream);
    if (err != HS_SUCCESS || !raw_stream) {
      return std::unexpected<std::string>("hs_open_stream failed with error code " +
                                          std::to_string(err));
    }
    const uint64_t limit = max_bytes_override > 0 ? max_bytes_override : config_.max_stream_bytes;
    return Stream(shared_from_this(), raw_stream, limit);
  }

  [[nodiscard]] size_t streamStateSize() const noexcept { return stream_state_size_; }
  [[nodiscard]] size_t patternCount() const noexcept { return pattern_count_; }
  [[nodiscard]] size_t cachedScratchCount() const {
    std::lock_guard<std::mutex> lock(scratch_pool_mutex_);
    return free_scratches_.size();
  }

private:
  static std::string escapeRegexLiteral(std::string_view lit) {
    std::string escaped;
    escaped.reserve(lit.size() * 2);
    for (char c : lit) {
      switch (c) {
      case '\\':
      case '.':
      case '^':
      case '$':
      case '|':
      case '(':
      case ')':
      case '[':
      case ']':
      case '{':
      case '}':
      case '*':
      case '+':
      case '?':
        escaped.push_back('\\');
        escaped.push_back(c);
        break;
      case '\0':
        escaped.append("\\x00");
        break;
      default:
        escaped.push_back(c);
        break;
      }
    }
    return escaped;
  }

  static int onHsMatch(unsigned int id, unsigned long long from, unsigned long long to,
                       unsigned int flags, void* context) {
    auto* ctx = static_cast<CallbackContext*>(context);
    if (!ctx || !ctx->callback) {
      return 0;
    }
    try {
      const bool cont = (*ctx->callback)(StreamMatch{static_cast<uint32_t>(id),
                                                     static_cast<uint64_t>(from),
                                                     static_cast<uint64_t>(to), flags});
      return cont ? 0 : 1;
    } catch (...) {
      ctx->exception = std::current_exception();
      return 1;
    }
  }

  hs_scratch_t* acquireScratch() const {
    std::lock_guard<std::mutex> lock(scratch_pool_mutex_);
    if (!free_scratches_.empty()) {
      hs_scratch_t* s = free_scratches_.back();
      free_scratches_.pop_back();
      return s;
    }
    hs_scratch_t* cloned = nullptr;
    if (::hs_clone_scratch(prototype_scratch_, &cloned) != HS_SUCCESS) {
      return nullptr;
    }
    return cloned;
  }

  void releaseScratch(hs_scratch_t* s) const noexcept {
    if (!s) {
      return;
    }
    try {
      std::lock_guard<std::mutex> lock(scratch_pool_mutex_);
      if (free_scratches_.size() < config_.max_cached_scratches) {
        free_scratches_.push_back(s);
        return;
      }
    } catch (...) {
    }
    ::hs_free_scratch(s);
  }

private:
  hs_database_t* db_{nullptr};
  hs_scratch_t* prototype_scratch_{nullptr};
  size_t stream_state_size_{0};
  size_t pattern_count_{0};
  StreamingMatcherConfig config_;

  mutable std::mutex scratch_pool_mutex_;
  mutable std::vector<hs_scratch_t*> free_scratches_;
};

} // namespace Common
} // namespace Wge
