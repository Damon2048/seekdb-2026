#include "../src/minivectordb/storage.hpp"
#include <algorithm>
#include <cassert>
#include <filesystem>
#include <iostream>
#include <map>
#include <random>
#include <string>
#include <sys/resource.h>
#include <unistd.h>

namespace {
std::string key(size_t index) {
  auto digits = std::to_string(index);
  return "r/" + std::string(8 - digits.size(), '0') + digits + std::string(112, char('a' + index % 26));
}
void verify(mvdb::Storage& storage, const std::map<std::string, std::string>& expected) {
  auto it = expected.begin();
  storage.scan("r/", [&](const auto& actual_key, const auto& actual_value) {
    assert(it != expected.end());
    assert(actual_key == it->first && actual_value == it->second);
    ++it;
  });
  assert(it == expected.end());
  for (const auto& [name, value] : expected) {
    auto actual = storage.get(name);
    assert(actual && *actual == value);
  }
}
}
int main(int argc, char** argv) {
  char directory[] = "/tmp/mvdb-storage-unit-XXXXXX";
  assert(::mkdtemp(directory));
  std::filesystem::path path(directory);
  if (argc == 2 && std::string(argv[1]) == "--stress") {
    // The database payload alone exceeds the entire address-space budget.
    // No reference map or expected full dataset lives in the tested process.
    rlimit limit{48 * 1024 * 1024, 48 * 1024 * 1024};
    assert(::setrlimit(RLIMIT_AS, &limit) == 0);
    constexpr size_t count = 25000;
    {
      mvdb::Storage storage(path, 65536);
      storage.begin(); storage.savepoint();
      for (size_t i = 0; i < count; ++i) storage.put(key(i), std::string(4096, char(i % 251)));
      storage.commit();
      storage.begin(); auto point = storage.savepoint();
      storage.scan("r/", [&](const auto& name, const auto&) { storage.put(name, std::string(4096, 'z')); });
      storage.rollback_to(point); storage.commit();
      for (size_t i = 0; i < count; ++i) assert(storage.get(key(i)) == std::string(4096, char(i % 251)));
      storage.close();
    }
    {
      mvdb::Storage storage(path, 65536);
      size_t seen = 0;
      storage.scan("r/", [&](const auto& name, const auto& value) {
        assert(name == key(seen) && value == std::string(4096, char(seen % 251))); ++seen;
      });
      assert(seen == count); storage.close();
    }
    std::filesystem::remove_all(path);
    std::cout << "PASS storage stress: 25000 x 4096-byte payloads, one large transaction, rollback, restart; 64 KiB cache / 48 MiB RLIMIT_AS\n";
    return 0;
  }
  std::map<std::string, std::string> expected;
  {
    // A count-balanced split can overflow when key widths are skewed. Seven
    // 512-byte keys plus seventeen short keys fit one leaf; the eighth long
    // key must split by encoded bytes rather than the median key count.
    mvdb::Storage storage(path / "variable-width", 65536);
    storage.begin(); storage.savepoint();
    for (size_t i = 0; i < 7; ++i) storage.put("a" + std::to_string(i) + std::string(510, 'x'), "long");
    for (size_t i = 0; i < 17; ++i) storage.put("z" + std::string(i < 10 ? "0" : "") + std::to_string(i), "short");
    storage.put("a7" + std::string(510, 'x'), "long");
    storage.commit();
    for (size_t i = 0; i < 8; ++i) assert(storage.get("a" + std::to_string(i) + std::string(510, 'x')) == "long");
    storage.close();
  }
  {
    mvdb::Storage storage(path, 65536);
    storage.begin();
    storage.savepoint();
    std::vector<size_t> order(3000);
    for (size_t i = 0; i < order.size(); ++i) order[i] = i;
    std::shuffle(order.begin(), order.end(), std::mt19937(20261111));
    for (auto i : order) {
      // Exercise empty values, binary bytes, and values spanning several pages.
      auto value = std::string(i % 17 == 0 ? 10000 : i % 7 * 227, char(i % 256));
      storage.put(key(i), value);
      expected.emplace(key(i), std::move(value));
    }
    storage.put("s/catalog", "schema");
    verify(storage, expected);
    auto point = storage.savepoint();
    for (size_t i = 0; i < 100; ++i) storage.erase(key(i));
    for (size_t i = 100; i < 200; ++i) storage.put(key(i), std::string(9000, 'x'));
    for (size_t i = 3000; i < 3200; ++i) storage.put(key(i), "new");
    storage.rollback_to(point);
    verify(storage, expected);
    assert(!storage.get(key(3100)));
    storage.commit();
    storage.close();
  }
  {
    mvdb::Storage storage(path, 65536);
    verify(storage, expected);
    storage.begin();
    storage.savepoint();
    storage.put(key(1), "successful statement");
    expected[key(1)] = "successful statement";
    auto point = storage.savepoint();
    storage.erase(key(1));
    storage.put(key(4000), "failed statement");
    storage.rollback_to(point);
    verify(storage, expected);
    storage.savepoint();
    storage.scan("r/", [&](const auto& name, const auto&) {
      if (name < key(1000)) storage.erase(name);
      else storage.put(name, "updated during scan");
    });
    for (auto it = expected.begin(); it != expected.end();) {
      if (it->first < key(1000)) it = expected.erase(it);
      else { it->second = "updated during scan"; ++it; }
    }
    storage.commit();
    verify(storage, expected);
    storage.begin();
    storage.savepoint();
    storage.scan("r/", [&](const auto& name, const auto&) { storage.erase(name); });
    storage.rollback();
    verify(storage, expected);
    storage.close();
  }
  {
    mvdb::Storage storage(path, 65536);
    verify(storage, expected);
    assert(storage.get("s/catalog") == "schema");
    storage.close();
  }
  std::filesystem::remove_all(path);
  std::cout << "PASS storage: multi-level B+tree, overflow, savepoints, scan mutations, restart\n";
}
