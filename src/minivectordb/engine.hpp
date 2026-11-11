#pragma once
#include "storage.hpp"
#include <array>

namespace mvdb {
struct Result {
  int64_t affected_rows = 0;
  std::vector<std::string> columns;
  // Invoked immediately by the protocol adapter, before the next statement.
  // Results may stream from bounded external sorting files.
  std::function<void(const std::function<void(const Row&)>&)> each;
};
class Engine {
 public:
  explicit Engine(const std::filesystem::path& directory, size_t cache_bytes = 4 * 1024 * 1024);
  ~Engine();
  Result execute(const std::string& sql, const std::string& search_mode = "exact");
  void close();
 private:
  Storage storage;
  struct ReadCache;
  std::unique_ptr<ReadCache> read_cache;
  // A bounded negative cache avoids rescanning oversized tables on each query.
  std::array<uint64_t, 256> rejected_schemas{};
  size_t rejected_count = 0;
  bool reject_all_caching = false;
  bool search_cache_enabled = true;
  bool cache_trace = false;
  void invalidate_cache();
  Result execute_statement(const Statement& statement, const std::string& search_mode);
};
}
