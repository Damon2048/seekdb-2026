#pragma once
#include "types.hpp"
#include <filesystem>
#include <memory>

namespace mvdb {
// Self-contained disk KV engine. Keys and values are binary strings. All writes
// occur inside one transaction; savepoints survive earlier successful statements.
class Storage {
 public:
  explicit Storage(const std::filesystem::path& directory, size_t cache_bytes = 4 * 1024 * 1024);
  ~Storage();
  Storage(const Storage&) = delete;
  Storage& operator=(const Storage&) = delete;
  std::optional<std::string> get(const std::string& key);
  void put(const std::string& key, const std::string& value);
  void erase(const std::string& key);
  // Lexicographic prefix scan, one record at a time. Callback may update/erase
  // existing keys (but must not insert new keys) without invalidating traversal.
  void scan(const std::string& prefix, const std::function<void(const std::string&, const std::string&)>& callback);
  void begin();
  bool in_transaction() const;
  uint64_t savepoint() const;
  void rollback_to(uint64_t savepoint);
  void rollback();
  void commit();
  void checkpoint();
  void close();
  const std::filesystem::path& directory() const;
 private:
  struct Impl;
  std::unique_ptr<Impl> impl;
};
}
