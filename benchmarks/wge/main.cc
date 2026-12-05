#include <algorithm>
#include <array>
#include <chrono>
#include <cstdint>
#include <getopt.h>
#include <iomanip>
#include <iostream>
#include <limits>
#include <map>
#include <mutex>
#include <set>
#include <thread>
#include <vector>

#include <unistd.h>
#include <wge/common/duration.h>
#include <wge/engine.h>
#include <wge/transaction_pool.h>

#include "../test_data/test_data.h"

uint32_t test_count = 0;
std::mutex mutex;

#ifndef NDEBUG
#define DEBUG
#endif

#ifdef DEBUG
std::map<size_t, std::set<size_t>> white_request_hit_rules;
std::map<size_t, std::set<size_t>> black_request_hit_rules;

void recordRuleHit(size_t request_id, int request_type, const std::vector<size_t>& rule_ids) {
  if (!rule_ids.empty()) {
    if (request_type == 0) {
      for (auto& rule_id : rule_ids) {
        assert(white_request_hit_rules[request_id].find(rule_id) ==
               white_request_hit_rules[request_id].end());
        white_request_hit_rules[request_id].insert(rule_id);
      }
    } else {
      for (auto& rule_id : rule_ids) {
        assert(black_request_hit_rules[request_id].find(rule_id) ==
               black_request_hit_rules[request_id].end());
        black_request_hit_rules[request_id].insert(rule_id);
      }
    }
  }
}
#endif

#ifdef DEBUG
void processTransaction(Wge::Transaction& t, const HttpInfo& http_info, size_t request_id,
                        int request_type) {
#else
void processTransaction(Wge::Transaction& t, const HttpInfo& http_info) {
#endif
  Wge::HeaderFind request_header_find = [&](const std::string& key) {
    std::vector<std::string_view> result;
    auto range = http_info.request_headers_.equal_range(key);
    for (auto iter = range.first; iter != range.second; ++iter) {
      result.emplace_back(iter->second.data(), iter->second.length());
    }

    return result;
  };

  Wge::HeaderTraversal request_header_traversal = [&](Wge::HeaderTraversalCallback callback) {
    for (auto& [key, value] : http_info.request_headers_) {
      if (!callback(key, value)) {
        break;
      }
    }
  };

  Wge::HeaderFind response_header_find = [&](const std::string& key) {
    std::vector<std::string_view> result;
    auto range = http_info.response_headers_.equal_range(key);
    for (auto iter = range.first; iter != range.second; ++iter) {
      result.emplace_back(iter->second.data(), iter->second.length());
    }

    return result;
  };

  Wge::HeaderTraversal response_header_traversal = [&](Wge::HeaderTraversalCallback callback) {
    for (auto& [key, value] : http_info.response_headers_) {
      if (!callback(key, value)) {
        break;
      }
    }
  };

  t.processConnection("192.168.1.100", 20000, "192.168.1.200", 80);
  t.processUri(http_info.request_uri_, http_info.request_method_, http_info.request_version_);
#ifdef DEBUG
  std::vector<size_t> rule_ids;
  t.processRequestHeaders(
      request_header_find, request_header_traversal, http_info.request_headers_.size(),
      [](const Wge::Rule& rule, void* user_data) {
        std::vector<size_t>& rule_ids = *static_cast<std::vector<size_t>*>(user_data);
        rule_ids.emplace_back(rule.id());
      },
      &rule_ids);

  recordRuleHit(request_id, request_type, rule_ids);
#else
  t.processRequestHeaders(request_header_find, request_header_traversal,
                          http_info.request_headers_.size());
#endif

#ifdef DEBUG
  rule_ids.clear();
  t.processRequestBody(
      http_info.request_body_,
      [](const Wge::Rule& rule, void* user_data) {
        std::vector<size_t>& rule_ids = *static_cast<std::vector<size_t>*>(user_data);
        rule_ids.emplace_back(rule.id());
      },
      &rule_ids);

  recordRuleHit(request_id, request_type, rule_ids);
#else
  t.processRequestBody(http_info.request_body_);
#endif

#ifdef DEBUG
  rule_ids.clear();
  t.processResponseHeaders(
      http_info.response_status_code_, http_info.response_protocol_, response_header_find,
      response_header_traversal, http_info.response_headers_.size(),
      [](const Wge::Rule& rule, void* user_data) {
        std::vector<size_t>& rule_ids = *static_cast<std::vector<size_t>*>(user_data);
        rule_ids.emplace_back(rule.id());
      },
      &rule_ids);

  recordRuleHit(request_id, request_type, rule_ids);
#else
  t.processResponseHeaders(http_info.response_status_code_, http_info.response_protocol_,
                           response_header_find, response_header_traversal,
                           http_info.response_headers_.size());
#endif

#ifdef DEBUG
  rule_ids.clear();
  t.processResponseBody(
      http_info.response_body_,
      [](const Wge::Rule& rule, void* user_data) {
        std::vector<size_t>& rule_ids = *static_cast<std::vector<size_t>*>(user_data);
        rule_ids.emplace_back(rule.id());
      },
      &rule_ids);

  recordRuleHit(request_id, request_type, rule_ids);
#else
  t.processResponseBody(http_info.response_body_);
#endif
}

#ifdef DEBUG
void process(Wge::Engine& engine, Wge::LocalTransactionPool* pool, const HttpInfo& http_info,
             size_t request_id, int request_type) {
  if (pool) {
    auto t = pool->acquire();
    processTransaction(*t, http_info, request_id, request_type);
  } else {
    auto t = engine.makeTransaction();
    processTransaction(*t, http_info, request_id, request_type);
  }
}
#else
void process(Wge::Engine& engine, Wge::LocalTransactionPool* pool, const HttpInfo& http_info) {
  if (pool) {
    auto t = pool->acquire();
    processTransaction(*t, http_info);
  } else {
    auto t = engine.makeTransaction();
    processTransaction(*t, http_info);
  }
}
#endif

void thread_func(Wge::Engine& engine, uint32_t max_test_count, const TestData& test_data_white,
                 const TestData& test_data_black, bool use_pool,
                 std::vector<uint32_t>* latencies_ns) {
  Wge::LocalTransactionPool local_pool(engine, 4);
  Wge::LocalTransactionPool* pool_ptr = use_pool ? &local_pool : nullptr;

  while (true) {
    auto& white_data = test_data_white.getHttpInfos();
    auto& black_data = test_data_black.getHttpInfos();

#ifdef DEBUG
    for (size_t i = 0; i < white_data.size(); ++i) {
      process(engine, pool_ptr, white_data[i], i, 0);
    }
    for (size_t i = 0; i < black_data.size(); ++i) {
      process(engine, pool_ptr, black_data[i], i, 1);
    }
#else
    if (latencies_ns != nullptr) {
      auto prev = std::chrono::steady_clock::now();
      for (auto& http_info : white_data) {
        process(engine, pool_ptr, http_info);
        const auto now = std::chrono::steady_clock::now();
        const auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - prev).count();
        latencies_ns->push_back(
            static_cast<uint32_t>(std::min<int64_t>(ns, std::numeric_limits<uint32_t>::max())));
        prev = now;
      }
      for (auto& http_info : black_data) {
        process(engine, pool_ptr, http_info);
        const auto now = std::chrono::steady_clock::now();
        const auto ns =
            std::chrono::duration_cast<std::chrono::nanoseconds>(now - prev).count();
        latencies_ns->push_back(
            static_cast<uint32_t>(std::min<int64_t>(ns, std::numeric_limits<uint32_t>::max())));
        prev = now;
      }
    } else {
      for (auto& http_info : white_data) {
        process(engine, pool_ptr, http_info);
      }
      for (auto& http_info : black_data) {
        process(engine, pool_ptr, http_info);
      }
    }
#endif

    std::lock_guard<std::mutex> lock(mutex);
    test_count += white_data.size() + black_data.size();
    if (test_count >= max_test_count) {
      break;
    }
  }
}

void usage(void);
int main(int argc, char* argv[]) {
  // Thread count, default is the number of CPU cores
  uint32_t concurrency = std::thread::hardware_concurrency();
  // The maximum requests number of tests, default 100000
  uint32_t max_test_count = 100000;
  bool use_pool = false;

#ifdef DEBUG
  concurrency = 1;
  max_test_count = 1;
#endif

  // Parse command line arguments
  static const struct option long_options[] = {
      {"pool", no_argument, nullptr, 'p'},
      {"help", no_argument, nullptr, 'h'},
      {nullptr, 0, nullptr, 0},
  };
  int opt;
  while ((opt = getopt_long(argc, argv, "c:n:ph", long_options, nullptr)) != -1) {
    switch (opt) {
    case 'c':
      try {
        concurrency = std::stoi(optarg);
      } catch (...) {
        std::cout << "Invalid concurrency value" << std::endl;
        usage();
        return 1;
      }
      break;
    case 'n':
      try {
        max_test_count = std::stoi(optarg);
      } catch (...) {
        std::cout << "Invalid test count value" << std::endl;
        usage();
        return 1;
      }
      break;
    case 'p':
      use_pool = true;
      break;
    case 'h':
    default:
      usage();
      return 0;
    }
  }

  // Load Test data
  TestData test_data_white(TestData::Type::White);
  if (test_data_white.getHttpInfos().empty()) {
    std::cout << "Load white test data error" << std::endl;
    return 1;
  }

  TestData test_data_black(TestData::Type::Black);
  if (test_data_black.getHttpInfos().empty()) {
    std::cout << "Load black test data error" << std::endl;
    return 1;
  }

  // Load rules
  Wge::Engine engine(spdlog::level::off);
  std::expected<bool, std::string> result;
  std::vector<std::string> rule_files = {
      "test/test_data/engin-setup.conf",
      "test/test_data/crs-setup.conf",
      "test/test_data/coreruleset/rules/REQUEST-901-INITIALIZATION.conf",
      "test/test_data/coreruleset/rules/REQUEST-905-COMMON-EXCEPTIONS.conf",
      "test/test_data/coreruleset/rules/REQUEST-911-METHOD-ENFORCEMENT.conf",
      "test/test_data/coreruleset/rules/REQUEST-913-SCANNER-DETECTION.conf",
      "test/test_data/coreruleset/rules/REQUEST-920-PROTOCOL-ENFORCEMENT.conf",
      "test/test_data/coreruleset/rules/REQUEST-921-PROTOCOL-ATTACK.conf",
      "test/test_data/coreruleset/rules/REQUEST-922-MULTIPART-ATTACK.conf",
      "test/test_data/coreruleset/rules/REQUEST-930-APPLICATION-ATTACK-LFI.conf",
      "test/test_data/coreruleset/rules/REQUEST-931-APPLICATION-ATTACK-RFI.conf",
      "test/test_data/coreruleset/rules/REQUEST-932-APPLICATION-ATTACK-RCE.conf",
      "test/test_data/coreruleset/rules/REQUEST-933-APPLICATION-ATTACK-PHP.conf",
      "test/test_data/coreruleset/rules/REQUEST-934-APPLICATION-ATTACK-GENERIC.conf",
      "test/test_data/coreruleset/rules/REQUEST-941-APPLICATION-ATTACK-XSS.conf",
      "test/test_data/coreruleset/rules/REQUEST-942-APPLICATION-ATTACK-SQLI.conf",
      "test/test_data/coreruleset/rules/"
      "REQUEST-943-APPLICATION-ATTACK-SESSION-FIXATION.conf",
      "test/test_data/coreruleset/rules/REQUEST-944-APPLICATION-ATTACK-JAVA.conf",
      "test/test_data/coreruleset/rules/REQUEST-949-BLOCKING-EVALUATION.conf",
      "test/test_data/coreruleset/rules/RESPONSE-950-DATA-LEAKAGES.conf",
      "test/test_data/coreruleset/rules/RESPONSE-951-DATA-LEAKAGES-SQL.conf",
      "test/test_data/coreruleset/rules/RESPONSE-952-DATA-LEAKAGES-JAVA.conf",
      "test/test_data/coreruleset/rules/RESPONSE-953-DATA-LEAKAGES-PHP.conf",
      "test/test_data/coreruleset/rules/RESPONSE-954-DATA-LEAKAGES-IIS.conf",
      "test/test_data/coreruleset/rules/RESPONSE-955-WEB-SHELLS.conf",
      "test/test_data/coreruleset/rules/RESPONSE-959-BLOCKING-EVALUATION.conf",
      "test/test_data/coreruleset/rules/RESPONSE-980-CORRELATION.conf",
  };

  // Set the blocking_paranoia_level
  result = engine.load(
      R"(SecAction "id:205, phase:1,nolog,pass,t:none,setvar:tx.blocking_paranoia_level=4")");
  if (!result.has_value()) {
    std::cout << "Set blocking_paranoia_level error: " << result.error() << std::endl;
    return 1;
  }

  for (auto& rule_file : rule_files) {
    result = engine.loadFromFile(rule_file);
    if (!result.has_value()) {
      std::cout << "Load rules error: " << result.error() << std::endl;
      return 1;
    }
  }

  engine.init();

#ifndef DEBUG
  // CPU warmup
  std::vector<std::thread> warmup_threads;
  for (uint32_t i = 0; i < concurrency; ++i) {
    warmup_threads.emplace_back(thread_func, std::ref(engine), 1000, std::ref(test_data_white),
                                std::ref(test_data_black), use_pool, nullptr);
  }
  for (auto& thread : warmup_threads) {
    thread.join();
  }
  test_count = 0;
#endif

  // Pre-reserve per-thread latency buffers outside the timed window.
  std::vector<std::vector<uint32_t>> thread_latencies(concurrency);
  const size_t est_per_thread =
      (concurrency > 0 ? (static_cast<size_t>(max_test_count) / concurrency) : max_test_count) +
      256;
  for (auto& v : thread_latencies) {
    v.reserve(est_per_thread);
  }

  // Start benchmark
  std::vector<std::thread> threads;
  Wge::Common::Duration duration;
  for (uint32_t i = 0; i < concurrency; ++i) {
    threads.emplace_back(thread_func, std::ref(engine), max_test_count, std::ref(test_data_white),
                         std::ref(test_data_black), use_pool, &thread_latencies[i]);
  }

  // Wait for all threads to finish
  for (auto& thread : threads) {
    thread.join();
  }

// Print benchmark result
#ifndef DEBUG
  duration.stop();
  std::cout << "Test count: " << test_count << std::endl;
  std::cout << "Total time: " << duration.milliseconds() << "ms" << std::endl;
  std::cout << std::fixed << std::setprecision(3)
            << "QPS:" << 1000.0 * test_count / duration.milliseconds() << std::endl;
  std::cout << "Mode: " << (use_pool ? "pooled" : "fresh") << std::endl;

  std::vector<uint32_t> all_latencies;
  size_t total_samples = 0;
  for (const auto& v : thread_latencies) {
    total_samples += v.size();
  }
  all_latencies.reserve(total_samples);
  for (const auto& v : thread_latencies) {
    all_latencies.insert(all_latencies.end(), v.begin(), v.end());
  }
  if (!all_latencies.empty()) {
    auto percentileUs = [&](double p) {
      size_t idx = static_cast<size_t>(p * static_cast<double>(all_latencies.size() - 1));
      std::nth_element(all_latencies.begin(),
                       all_latencies.begin() + static_cast<std::ptrdiff_t>(idx),
                       all_latencies.end());
      return static_cast<double>(all_latencies[idx]) / 1000.0;
    };
    const double p99 = percentileUs(0.99);
    const double p95 = percentileUs(0.95);
    const double p50 = percentileUs(0.50);
    std::cout << std::fixed << std::setprecision(2) << "Latency (us): P50=" << p50
              << " P95=" << p95 << " P99=" << p99 << std::endl;
  }
#else
  // In debug mode, print the hit rules for each request
  for (const auto& [request_id, hit_rules] : white_request_hit_rules) {
    std::cout << "White: " << request_id << std::endl;
    for (const auto& rule_id : hit_rules) {
      std::cout << rule_id << std::endl;
    }
  }

  for (const auto& [request_id, hit_rules] : black_request_hit_rules) {
    std::cout << "Black: " << request_id << std::endl;
    for (const auto& rule_id : hit_rules) {
      std::cout << rule_id << std::endl;
    }
  }
#endif

  return 0;
}

void usage() {
  std::cout << R"(USAGE: modsecurity_benchmark [-c concurrency] [-n test count] [-p|--pool]
       -c concurrency
               thread count, default is the number of CPU cores
       -n test count
               the maximum requests number of tests, default 100000
       -p, --pool
               reuse per-thread Transaction instances via LocalTransactionPool

)" << std::endl;
}
