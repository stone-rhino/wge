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

#include <atomic>
#include <mutex>
#include <string_view>

#include <hs/hs.h>

namespace Wge {
namespace Common {
namespace Hyperscan {
/**
 * Scratch space for use by Hyperscan.
 * Only one scratch space is required per thread, even when using multiple databases.
 */
class Scratch {
public:
  Scratch() = default;
  ~Scratch() { free(); }

  /**
   * Copy constructor.
   * In a scenario where a database is created by main thread and data will be scanned by multiple
   * worker threads, the copy constructor is used to create a new scratch space for each worker
   * thread(rather than forcing us to pass all the databases through addBlock/addStream multiple
   * times).
   */
  Scratch(const Scratch& scratch) {
    {
      std::lock_guard<std::mutex> locker(scratch.block_scratch_mutex_);
      if (scratch.block_scratch_) {
        ::hs_clone_scratch(scratch.block_scratch_, &block_scratch_);
      }
      block_version_.store(scratch.block_version_.load(std::memory_order_relaxed),
                           std::memory_order_relaxed);
    }
    {
      std::lock_guard<std::mutex> locker(scratch.stream_scratch_mutex_);
      if (scratch.stream_scratch_) {
        ::hs_clone_scratch(scratch.stream_scratch_, &stream_scratch_);
      }
      stream_version_.store(scratch.stream_version_.load(std::memory_order_relaxed),
                            std::memory_order_relaxed);
    }
  }

public:
  /**
   * Add scratch space for the given databases.
   * If we uses multiple databases, only a single scratch space is needed: in this case, call this
   * function for each database.
   * @param block_db: block mode database
   */
  void addBlock(const hs_database_t* block_db) {
    std::lock_guard<std::mutex> locker(block_scratch_mutex_);
    ::hs_alloc_scratch(block_db, &block_scratch_);
    block_version_.fetch_add(1, std::memory_order_release);
  }

  /**
   * Add scratch space for the given databases.
   * If we uses multiple databases, only a single scratch space is needed: in this case, call this
   * function for each database.
   * @param stream_db: stream mode database
   */
  void addStream(const hs_database_t* stream_db) {
    std::lock_guard<std::mutex> locker(stream_scratch_mutex_);
    ::hs_alloc_scratch(stream_db, &stream_scratch_);
    stream_version_.fetch_add(1, std::memory_order_release);
  }

  uint64_t blockVersion() const { return block_version_.load(std::memory_order_acquire); }
  uint64_t streamVersion() const { return stream_version_.load(std::memory_order_acquire); }
  uint64_t localBlockVersion() const { return block_version_.load(std::memory_order_relaxed); }
  uint64_t localStreamVersion() const { return stream_version_.load(std::memory_order_relaxed); }

  /**
   * Re-clone block scratch space from the main scratch when new databases have been compiled.
   */
  void syncBlockFrom(const Scratch& main_scratch) {
    hs_scratch_t* new_scratch = nullptr;
    uint64_t new_version = 0;
    {
      std::lock_guard<std::mutex> locker(main_scratch.block_scratch_mutex_);
      new_version = main_scratch.block_version_.load(std::memory_order_relaxed);
      if (main_scratch.block_scratch_) {
        ::hs_clone_scratch(main_scratch.block_scratch_, &new_scratch);
      }
    }
    if (block_scratch_) {
      ::hs_free_scratch(block_scratch_);
    }
    block_scratch_ = new_scratch;
    block_version_.store(new_version, std::memory_order_relaxed);
  }

  /**
   * Re-clone stream scratch space from the main scratch when new databases have been compiled.
   */
  void syncStreamFrom(const Scratch& main_scratch) {
    hs_scratch_t* new_scratch = nullptr;
    uint64_t new_version = 0;
    {
      std::lock_guard<std::mutex> locker(main_scratch.stream_scratch_mutex_);
      new_version = main_scratch.stream_version_.load(std::memory_order_relaxed);
      if (main_scratch.stream_scratch_) {
        ::hs_clone_scratch(main_scratch.stream_scratch_, &new_scratch);
      }
    }
    if (stream_scratch_) {
      ::hs_free_scratch(stream_scratch_);
    }
    stream_scratch_ = new_scratch;
    stream_version_.store(new_version, std::memory_order_relaxed);
  }

  /**
   * Free the scratch space.
   */
  void free() {
    {
      std::lock_guard<std::mutex> locker(block_scratch_mutex_);
      if (block_scratch_) {
        ::hs_free_scratch(block_scratch_);
        block_scratch_ = nullptr;
      }
    }
    {
      std::lock_guard<std::mutex> locker(stream_scratch_mutex_);
      if (stream_scratch_) {
        ::hs_free_scratch(stream_scratch_);
        stream_scratch_ = nullptr;
      }
    }
  }

public:
  /**
   * Callback function for hyperscan match
   * @param id the pattern id
   * @param from the start offset of the match
   * @param to the end offset of the match
   * @param flags the flags
   * @param user_data the user data
   * @return 0 to continue, non-zero to stop
   */
  using MatchCallback = int (*)(uint64_t id, unsigned long long from, unsigned long long to,
                                unsigned int flags, void* user_data);
  using PcreRemoveDuplicateCallbak = bool (*)(uint64_t id, unsigned long long to, void* user_data);

public:
  hs_scratch_t* block_scratch_{nullptr};
  hs_scratch_t* stream_scratch_{nullptr};
  hs_stream_t* stream_id_{nullptr};
  std::string_view curr_match_data_;

  MatchCallback match_cb_{nullptr};
  void* match_cb_user_data_{nullptr};
  PcreRemoveDuplicateCallbak pcre_remove_duplicate_cb_{nullptr};
  void* pcre_remove_duplicate_cb_user_data_{nullptr};

private:
  mutable std::mutex block_scratch_mutex_;
  mutable std::mutex stream_scratch_mutex_;
  std::atomic<uint64_t> block_version_{0};
  std::atomic<uint64_t> stream_version_{0};
};
} // namespace Hyperscan
} // namespace Common
} // namespace Wge