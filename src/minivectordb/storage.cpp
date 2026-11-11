#include "storage.hpp"

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstring>
#include <fcntl.h>
#include <iostream>
#include <list>
#include <limits>
#include <signal.h>
#include <sys/file.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

namespace mvdb {
namespace {
constexpr size_t page_size = 4096;
constexpr size_t blob_header = 16;
constexpr size_t node_header = 24;
constexpr uint64_t format_magic = 0x314244564d504147ULL;
constexpr uint32_t wal_magic = 0x3157564d;
using Page = std::array<unsigned char, page_size>;

[[noreturn]] void io_error(const char* operation) {
  throw Error("io_error", std::string(operation) + ": " + std::strerror(errno));
}
void require(bool condition, const char* message) {
  if (!condition) throw Error("storage_error", message);
}
uint64_t offset_of(uint64_t page) {
  require(page <= uint64_t(std::numeric_limits<off_t>::max()) / page_size,
          "database file offset exceeds supported range");
  return page * page_size;
}
size_t read_at(int fd, void* bytes, size_t size, uint64_t offset) {
  auto* out = static_cast<unsigned char*>(bytes);
  size_t done = 0;
  while (done < size) {
    auto n = ::pread(fd, out + done, size - done, static_cast<off_t>(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n < 0) io_error("pread");
    if (n == 0) break;
    done += size_t(n);
  }
  return done;
}
void write_at(int fd, const void* bytes, size_t size, uint64_t offset) {
  const auto* in = static_cast<const unsigned char*>(bytes);
  size_t done = 0;
  while (done < size) {
    auto n = ::pwrite(fd, in + done, size - done, static_cast<off_t>(offset + done));
    if (n < 0 && errno == EINTR) continue;
    if (n <= 0) io_error("pwrite");
    done += size_t(n);
  }
}
void sync_file(int fd) {
  int result;
  do result = ::fdatasync(fd); while (result < 0 && errno == EINTR);
  if (result < 0) io_error("fdatasync");
}
void truncate_file(int fd, uint64_t length) {
  int result;
  do result = ::ftruncate(fd, static_cast<off_t>(length)); while (result < 0 && errno == EINTR);
  if (result < 0) io_error("ftruncate");
}
uint64_t file_length(int fd) {
  struct stat stat{};
  if (::fstat(fd, &stat) < 0) io_error("fstat");
  require(stat.st_size >= 0, "negative file length");
  return uint64_t(stat.st_size);
}
void directory_sync(const std::filesystem::path& path) {
  int fd = ::open(path.c_str(), O_RDONLY | O_DIRECTORY | O_CLOEXEC);
  if (fd < 0) io_error("open directory");
  int result;
  do result = ::fsync(fd); while (result < 0 && errno == EINTR);
  int saved = errno;
  ::close(fd);
  if (result < 0) { errno = saved; io_error("directory fsync"); }
}
int open_file(const std::filesystem::path& path) {
  int fd = ::open(path.c_str(), O_RDWR | O_CREAT | O_CLOEXEC, 0600);
  if (fd < 0) io_error("open database file");
  return fd;
}
template<class T> T load(const unsigned char* data, size_t at) {
  T value{};
  std::memcpy(&value, data + at, sizeof(value));
  return value;
}
template<class T> void store(unsigned char* data, size_t at, T value) {
  std::memcpy(data + at, &value, sizeof(value));
}
uint32_t crc32(uint32_t crc, const void* bytes, size_t size) {
  // IEEE CRC32; the table is immutable and independent of persisted state.
  static const auto table = [] {
    std::array<uint32_t, 256> values{};
    for (uint32_t i = 0; i < values.size(); ++i) {
      uint32_t value = i;
      for (int bit = 0; bit < 8; ++bit) value = (value >> 1) ^ (0xedb88320U & (0U - (value & 1U)));
      values[i] = value;
    }
    return values;
  }();
  crc = ~crc;
  const auto* input = static_cast<const unsigned char*>(bytes);
  for (size_t i = 0; i < size; ++i) crc = table[(crc ^ input[i]) & 255] ^ (crc >> 8);
  return ~crc;
}
void fault(const char* name) {
  static bool fired = false;
  const char* point = std::getenv("MVDB_FAULT_POINT");
  if (!fired && point && std::strcmp(point, name) == 0) {
    fired = true;
    std::cerr << "FAULT " << name << std::endl;
    ::raise(SIGSTOP);
  }
}
struct Pointer {
  uint64_t page = 0;
  uint32_t offset = 0, length = 0;
};
struct Node {
  bool leaf = true;
  uint64_t next = 0;
  std::vector<std::string> keys;
  std::vector<Pointer> values;
  std::vector<uint64_t> children;
};
size_t node_bytes(const Node& node) {
  size_t size = node_header + (node.leaf ? 0 : sizeof(uint64_t));
  for (const auto& key : node.keys) size += 2 + key.size() + (node.leaf ? 16 : 8);
  return size;
}
Page encode_node(const Node& node) {
  require(node.keys.size() <= UINT16_MAX && node_bytes(node) <= page_size, "B+tree node overflow");
  require(node.leaf ? node.values.size() == node.keys.size() : node.children.size() == node.keys.size() + 1,
          "invalid B+tree node shape");
  Page bytes{};
  bytes[0] = node.leaf ? 1 : 2;
  store<uint16_t>(bytes.data(), 2, uint16_t(node.keys.size()));
  store<uint64_t>(bytes.data(), 8, node.next);
  size_t at = node_header;
  if (!node.leaf) { store<uint64_t>(bytes.data(), at, node.children[0]); at += 8; }
  for (size_t i = 0; i < node.keys.size(); ++i) {
    store<uint16_t>(bytes.data(), at, uint16_t(node.keys[i].size())); at += 2;
    std::memcpy(bytes.data() + at, node.keys[i].data(), node.keys[i].size()); at += node.keys[i].size();
    if (node.leaf) {
      store<uint64_t>(bytes.data(), at, node.values[i].page);
      store<uint32_t>(bytes.data(), at + 8, node.values[i].offset);
      store<uint32_t>(bytes.data(), at + 12, node.values[i].length);
      at += 16;
    } else { store<uint64_t>(bytes.data(), at, node.children[i + 1]); at += 8; }
  }
  return bytes;
}
Node decode_node(const Page& bytes) {
  require(bytes[0] == 1 || bytes[0] == 2, "invalid B+tree page type");
  Node node;
  node.leaf = bytes[0] == 1;
  node.next = load<uint64_t>(bytes.data(), 8);
  size_t count = load<uint16_t>(bytes.data(), 2), at = node_header;
  require(count <= page_size / 10, "invalid B+tree key count");
  if (!node.leaf) { node.children.push_back(load<uint64_t>(bytes.data(), at)); at += 8; }
  for (size_t i = 0; i < count; ++i) {
    require(at + 2 <= page_size, "truncated B+tree key");
    size_t length = load<uint16_t>(bytes.data(), at); at += 2;
    require(length <= 512 && at + length + (node.leaf ? 16 : 8) <= page_size, "invalid B+tree key length");
    node.keys.emplace_back(reinterpret_cast<const char*>(bytes.data() + at), length); at += length;
    if (i) require(node.keys[i - 1] < node.keys[i], "unordered B+tree keys");
    if (node.leaf) {
      node.values.push_back({load<uint64_t>(bytes.data(), at), load<uint32_t>(bytes.data(), at + 8), load<uint32_t>(bytes.data(), at + 12)});
      at += 16;
    } else { node.children.push_back(load<uint64_t>(bytes.data(), at)); at += 8; }
  }
  return node;
}
}

struct Storage::Impl {
  std::filesystem::path path;
  int lock_fd = -1, data_fd = -1, wal_fd = -1, stage_fd = -1, meta_fd = -1, undo_fd = -1;
  bool active = false, closed = false, failed = false;
  uint64_t undo_end = 0, wal_end = 0, statement = 1;
  size_t cache_limit;
  struct Frame {
    Page bytes{};
    bool dirty = false;
    uint64_t stamp = 0;
    std::list<uint64_t>::iterator position;
  };
  struct Meta { uint64_t present = 0, stamp = 0; };
  static_assert(sizeof(Meta) == 16);
  std::list<uint64_t> recency;
  std::unordered_map<uint64_t, Frame> cache;

  explicit Impl(const std::filesystem::path& directory, size_t bytes)
      : path(directory), cache_limit(std::max<size_t>(4, bytes / (page_size + 160))) {
    try {
      std::filesystem::create_directories(path);
      lock_fd = open_file(path / "database.lock");
      if (::flock(lock_fd, LOCK_EX | LOCK_NB) < 0) throw Error("database_busy", "data directory is already open");
      initialize();
      data_fd = open_file(path / "store.pages");
      wal_fd = open_file(path / "store.wal");
      stage_fd = open_file(path / "transaction.pages");
      meta_fd = open_file(path / "transaction.meta");
      undo_fd = open_file(path / "transaction.undo");
      directory_sync(path);
      recover();
      reset_stage();
      auto super = get_page(0).bytes;
      require(load<uint64_t>(super.data(), 0) == format_magic, "unrecognized database format");
      require(load<uint64_t>(super.data(), 8) >= 1 && load<uint64_t>(super.data(), 16) >= 2,
              "invalid database root");
    } catch (...) { descriptors_close(); throw; }
  }
  ~Impl() { descriptors_close(); }
  void descriptors_close() noexcept {
    for (int* fd : {&undo_fd, &meta_fd, &stage_fd, &wal_fd, &data_fd, &lock_fd}) {
      if (*fd >= 0) { ::close(*fd); *fd = -1; }
    }
  }
  void check() const { require(!closed && !failed, "database storage is closed after an I/O failure"); }
  void initialize() {
    if (std::filesystem::exists(path / "store.pages")) return;
    int fd = open_file(path / "store.pages.initializing");
    try {
      truncate_file(fd, 0);
      Page header{};
      store<uint64_t>(header.data(), 0, format_magic);
      store<uint64_t>(header.data(), 8, 1);
      store<uint64_t>(header.data(), 16, 2);
      write_at(fd, header.data(), page_size, 0);
      auto root = encode_node(Node{});
      write_at(fd, root.data(), page_size, page_size);
      sync_file(fd);
      ::close(fd); fd = -1;
      std::filesystem::rename(path / "store.pages.initializing", path / "store.pages");
      directory_sync(path);
    } catch (...) { if (fd >= 0) ::close(fd); throw; }
  }
  Meta meta(uint64_t id) {
    Meta result{};
    auto count = read_at(meta_fd, &result, sizeof(result), id * sizeof(result));
    require(count == 0 || count == sizeof(result), "truncated transaction directory");
    return result;
  }
  void stage(uint64_t id, const Page& page, uint64_t stamp) {
    write_at(stage_fd, page.data(), page_size, offset_of(id));
    Meta entry{1, stamp};
    write_at(meta_fd, &entry, sizeof(entry), id * sizeof(entry));
  }
  void flush_cache() {
    for (auto& [id, frame] : cache) if (frame.dirty) {
      stage(id, frame.bytes, frame.stamp);
      frame.dirty = false;
    }
  }
  void clear_cache() { cache.clear(); recency.clear(); }
  Frame& get_page(uint64_t id) {
    auto found = cache.find(id);
    if (found != cache.end()) {
      recency.splice(recency.begin(), recency, found->second.position);
      return found->second;
    }
    if (cache.size() >= cache_limit) {
      auto victim = recency.back();
      auto it = cache.find(victim);
      if (it->second.dirty) stage(victim, it->second.bytes, it->second.stamp);
      cache.erase(it); recency.pop_back();
    }
    Frame frame;
    Meta entry = active ? meta(id) : Meta{};
    if (entry.present) {
      require(read_at(stage_fd, frame.bytes.data(), page_size, offset_of(id)) == page_size, "missing staged page");
      frame.stamp = entry.stamp;
    } else {
      auto count = read_at(data_fd, frame.bytes.data(), page_size, offset_of(id));
      require(count == 0 || count == page_size, "truncated data page");
    }
    recency.push_front(id); frame.position = recency.begin();
    return cache.emplace(id, std::move(frame)).first->second;
  }
  Page page(uint64_t id) { return get_page(id).bytes; }
  void write_page(uint64_t id, const Page& bytes) {
    check(); require(active, "write requires a transaction");
    auto& frame = get_page(id);
    if (frame.bytes == bytes) return;
    if (frame.stamp != statement) {
      write_at(undo_fd, &id, sizeof(id), undo_end);
      write_at(undo_fd, frame.bytes.data(), page_size, undo_end + sizeof(id));
      undo_end += sizeof(id) + page_size;
      frame.stamp = statement;
    }
    frame.bytes = bytes; frame.dirty = true;
  }
  uint64_t allocate(const Page& bytes) {
    auto super = page(0);
    uint64_t id = load<uint64_t>(super.data(), 16);
    offset_of(id + 1);
    store<uint64_t>(super.data(), 16, id + 1);
    write_page(0, super); write_page(id, bytes);
    return id;
  }
  uint64_t root() { return load<uint64_t>(page(0).data(), 8); }
  void set_root(uint64_t id) {
    auto super = page(0); store<uint64_t>(super.data(), 8, id); write_page(0, super);
  }
  Pointer append_value(const std::string& value) {
    require(value.size() <= UINT32_MAX, "value exceeds supported length");
    if (value.empty()) return {UINT64_MAX, 0, 0};
    auto super = page(0);
    uint64_t tail = load<uint64_t>(super.data(), 24);
    uint32_t used = load<uint32_t>(super.data(), 32);
    Pointer result{}; result.length = uint32_t(value.size());
    size_t consumed = 0;
    while (consumed < value.size()) {
      if (!tail || used == page_size) {
        Page fresh{}; fresh[0] = 3;
        uint64_t next = allocate(fresh);
        if (tail) {
          auto old = page(tail); store<uint64_t>(old.data(), 8, next); write_page(tail, old);
        }
        tail = next; used = blob_header;
      }
      require(used >= blob_header && used < page_size, "invalid blob tail");
      if (!result.page) { result.page = tail; result.offset = used; }
      auto bytes = page(tail);
      size_t count = std::min(value.size() - consumed, page_size - used);
      std::memcpy(bytes.data() + used, value.data() + consumed, count);
      write_page(tail, bytes); used += uint32_t(count); consumed += count;
    }
    // allocate() also updates page zero, so reload it instead of overwriting
    // the new allocation high-water mark with the older local image.
    super = page(0);
    store<uint64_t>(super.data(), 24, tail);
    store<uint32_t>(super.data(), 32, used);
    write_page(0, super);
    return result;
  }
  std::string read_value(const Pointer& pointer) {
    require(pointer.page != 0, "reading deleted value");
    std::string value; value.resize(pointer.length);
    uint64_t id = pointer.page; size_t at = pointer.offset, done = 0;
    while (done < value.size()) {
      require(id && id != UINT64_MAX && at >= blob_header && at < page_size, "invalid blob pointer");
      auto bytes = page(id); require(bytes[0] == 3, "invalid blob page");
      size_t count = std::min(value.size() - done, page_size - at);
      std::memcpy(value.data() + done, bytes.data() + at, count);
      done += count; id = load<uint64_t>(bytes.data(), 8); at = blob_header;
    }
    return value;
  }
  Pointer replace_value(const Pointer& pointer, const std::string& value) {
    require(value.size() <= pointer.length, "replacement exceeds existing value extent");
    uint64_t id = pointer.page; size_t at = pointer.offset, done = 0;
    while (done < value.size()) {
      require(id && id != UINT64_MAX && at >= blob_header && at < page_size, "invalid replacement pointer");
      auto bytes = page(id); require(bytes[0] == 3, "invalid replacement page");
      size_t count = std::min(value.size() - done, page_size - at);
      std::memcpy(bytes.data() + at, value.data() + done, count);
      uint64_t next = load<uint64_t>(bytes.data(), 8);
      write_page(id, bytes); done += count; id = next; at = blob_header;
    }
    return {pointer.page, pointer.offset, uint32_t(value.size())};
  }
  uint64_t leaf_for(const std::string& key) {
    uint64_t id = root();
    for (unsigned depth = 0; depth < 64; ++depth) {
      auto node = decode_node(page(id));
      if (node.leaf) return id;
      size_t child = size_t(std::upper_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
      id = node.children[child]; require(id != 0, "null B+tree child");
    }
    throw Error("storage_error", "B+tree depth exceeds supported range");
  }
  struct Split { std::string key; uint64_t right; };
  std::optional<Split> insert(uint64_t id, const std::string& key, const Pointer& value, unsigned depth = 0) {
    require(depth < 64, "B+tree depth exceeds supported range");
    auto node = decode_node(page(id));
    if (node.leaf) {
      size_t position = size_t(std::lower_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
      if (position < node.keys.size() && node.keys[position] == key) node.values[position] = value;
      else {
        node.keys.insert(node.keys.begin() + position, key);
        node.values.insert(node.values.begin() + position, value);
      }
    } else {
      size_t child = size_t(std::upper_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
      if (auto split = insert(node.children[child], key, value, depth + 1)) {
        node.keys.insert(node.keys.begin() + child, split->key);
        node.children.insert(node.children.begin() + child + 1, split->right);
      }
    }
    if (node_bytes(node) <= page_size) { write_page(id, encode_node(node)); return {}; }
    // Keys have variable widths. Splitting at the median key count can put
    // nearly all encoded bytes on one side, leaving that side oversized.
    std::vector<size_t> prefix(node.keys.size() + 1, 0);
    for (size_t i = 0; i < node.keys.size(); ++i)
      prefix[i + 1] = prefix[i] + 2 + node.keys[i].size() + (node.leaf ? 16 : 8);
    size_t mid = 0, best = std::numeric_limits<size_t>::max();
    for (size_t i = 1; i < node.keys.size(); ++i) {
      size_t left = node_header + (node.leaf ? 0 : 8) + prefix[i];
      size_t right = node_header + (node.leaf ? 0 : 8) + prefix.back() - prefix[i + (node.leaf ? 0 : 1)];
      if (left <= page_size && right <= page_size && std::max(left, right) < best) {
        mid = i; best = std::max(left, right);
      }
    }
    require(mid != 0, "cannot split B+tree node");
    Node right; right.leaf = node.leaf;
    std::string separator = node.keys[mid];
    if (node.leaf) {
      right.next = node.next;
      right.keys.assign(node.keys.begin() + mid, node.keys.end());
      right.values.assign(node.values.begin() + mid, node.values.end());
      node.keys.resize(mid); node.values.resize(mid);
      uint64_t new_id = allocate(encode_node(right));
      node.next = new_id; write_page(id, encode_node(node));
      return Split{std::move(separator), new_id};
    }
    right.keys.assign(node.keys.begin() + mid + 1, node.keys.end());
    right.children.assign(node.children.begin() + mid + 1, node.children.end());
    node.keys.resize(mid); node.children.resize(mid + 1);
    uint64_t new_id = allocate(encode_node(right)); write_page(id, encode_node(node));
    return Split{std::move(separator), new_id};
  }
  template<class Callback> void staged_pages(uint64_t pages, Callback callback) {
    constexpr size_t entries = 1024;
    std::array<Meta, entries> directory{};
    for (uint64_t first = 0; first < pages; first += entries) {
      directory.fill(Meta{});
      size_t count = size_t(std::min<uint64_t>(entries, pages - first));
      auto bytes = read_at(meta_fd, directory.data(), count * sizeof(Meta), first * sizeof(Meta));
      require(bytes % sizeof(Meta) == 0, "invalid staged page directory");
      for (size_t i = 0; i < count; ++i) if (directory[i].present) {
        Page image{};
        require(read_at(stage_fd, image.data(), page_size, offset_of(first + i)) == page_size, "missing commit page");
        callback(first + i, image);
      }
    }
  }
  void reset_stage() {
    clear_cache();
    truncate_file(stage_fd, 0); truncate_file(meta_fd, 0); truncate_file(undo_fd, 0);
    undo_end = 0; statement = 1;
  }
  void append_wal(uint32_t type, uint64_t id, const void* payload, uint32_t length) {
    std::array<unsigned char, 24> header{};
    store<uint32_t>(header.data(), 0, wal_magic);
    store<uint32_t>(header.data(), 4, type);
    store<uint64_t>(header.data(), 8, id);
    store<uint32_t>(header.data(), 16, length);
    auto checksum = crc32(0, header.data(), 20); checksum = crc32(checksum, payload, length);
    store<uint32_t>(header.data(), 20, checksum);
    write_at(wal_fd, header.data(), header.size(), wal_end); wal_end += header.size();
    if (length) { write_at(wal_fd, payload, length, wal_end); wal_end += length; }
  }
  struct Record {
    uint32_t type = 0;
    uint64_t id = 0, end = 0;
    Page payload{};
    uint32_t length = 0;
  };
  std::optional<Record> wal_record(uint64_t position, uint64_t length) {
    if (position > length || length - position < 24) return {};
    std::array<unsigned char, 24> header{};
    if (read_at(wal_fd, header.data(), header.size(), position) != header.size()) return {};
    Record record;
    if (load<uint32_t>(header.data(), 0) != wal_magic) return {};
    record.type = load<uint32_t>(header.data(), 4);
    record.id = load<uint64_t>(header.data(), 8);
    record.length = load<uint32_t>(header.data(), 16);
    if (record.length > page_size || record.length > length - position - 24) return {};
    if (read_at(wal_fd, record.payload.data(), record.length, position + 24) != record.length) return {};
    auto checksum = crc32(0, header.data(), 20); checksum = crc32(checksum, record.payload.data(), record.length);
    if (checksum != load<uint32_t>(header.data(), 20)) return {};
    record.end = position + 24 + record.length;
    return record;
  }
  void recover() {
    uint64_t length = file_length(wal_fd), position = 0, start = 0, count = 0;
    uint32_t checksum = 0;
    bool begun = false;
    while (auto record = wal_record(position, length)) {
      if (record->type == 1 && record->length == 0 && !begun) {
        begun = true; start = record->end; count = 0; checksum = 0;
      } else if (record->type == 2 && record->length == page_size && begun) {
        checksum = crc32(checksum, &record->id, sizeof(record->id));
        checksum = crc32(checksum, record->payload.data(), page_size); ++count;
      } else if (record->type == 3 && record->length == 12 && begun &&
                 load<uint64_t>(record->payload.data(), 0) == count &&
                 load<uint32_t>(record->payload.data(), 8) == checksum) {
        uint64_t replay = start;
        while (replay < position) {
          auto page_record = wal_record(replay, length);
          require(page_record && page_record->type == 2 && page_record->length == page_size, "invalid committed WAL");
          write_at(data_fd, page_record->payload.data(), page_size, offset_of(page_record->id));
          fault("during_recovery");
          replay = page_record->end;
        }
        begun = false;
      } else break;
      position = record->end;
    }
    // Do not discard recovery authority until every committed page is safely
    // reflected in the data file. A SIGKILL before this boundary is replayable.
    if (length) {
      sync_file(data_fd);
      truncate_file(wal_fd, 0); sync_file(wal_fd);
    }
    wal_end = 0;
  }
  void begin() {
    check(); require(!active, "transaction already active"); reset_stage(); active = true;
  }
  uint64_t savepoint() {
    check(); require(active, "savepoint requires a transaction");
    require(statement != UINT64_MAX, "too many statements in transaction"); ++statement;
    return undo_end;
  }
  void rollback_to(uint64_t point) {
    check(); require(active && point <= undo_end && point % (page_size + 8) == 0, "invalid savepoint");
    try {
      flush_cache(); clear_cache();
      while (undo_end > point) {
        uint64_t offset = undo_end - page_size - 8, id = 0;
        Page before{};
        require(read_at(undo_fd, &id, 8, offset) == 8 && read_at(undo_fd, before.data(), page_size, offset + 8) == page_size,
                "missing transaction undo image");
        stage(id, before, 0); undo_end = offset;
      }
      truncate_file(undo_fd, undo_end); ++statement;
    } catch (...) { failed = true; throw; }
  }
  void rollback() {
    check(); require(active, "no active transaction");
    active = false;
    try { reset_stage(); } catch (...) { failed = true; throw; }
  }
  void commit() {
    check(); require(active, "no active transaction");
    try {
      auto super = page(0); uint64_t pages = load<uint64_t>(super.data(), 16);
      flush_cache();
      uint64_t count = 0; uint32_t checksum = 0;
      append_wal(1, 0, nullptr, 0);
      staged_pages(pages, [&](uint64_t id, const Page& bytes) {
        append_wal(2, id, bytes.data(), page_size);
        checksum = crc32(checksum, &id, sizeof(id)); checksum = crc32(checksum, bytes.data(), page_size); ++count;
      });
      std::array<unsigned char, 12> commit{};
      store<uint64_t>(commit.data(), 0, count); store<uint32_t>(commit.data(), 8, checksum);
      append_wal(3, 0, commit.data(), commit.size()); sync_file(wal_fd);
      fault("after_wal_sync");
      staged_pages(pages, [&](uint64_t id, const Page& bytes) {
        write_at(data_fd, bytes.data(), page_size, offset_of(id)); fault("during_apply");
      });
      active = false; reset_stage();
      if (wal_end >= 32 * 1024 * 1024) checkpoint();
    } catch (...) { failed = true; throw; }
  }
  void checkpoint() {
    check(); require(!active, "checkpoint inside transaction");
    try {
      sync_file(data_fd);
      fault("before_checkpoint_reset");
      truncate_file(wal_fd, 0); sync_file(wal_fd); wal_end = 0;
    } catch (...) { failed = true; throw; }
  }
  void close() {
    if (closed) return;
    if (!failed) {
      if (active) rollback();
      checkpoint();
    }
    closed = true; descriptors_close();
  }
};

Storage::Storage(const std::filesystem::path& path, size_t bytes) : impl(std::make_unique<Impl>(path, bytes)) {}
Storage::~Storage() { try { close(); } catch (...) {} }
std::optional<std::string> Storage::get(const std::string& key) {
  impl->check();
  auto node = decode_node(impl->page(impl->leaf_for(key)));
  size_t position = size_t(std::lower_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
  if (position == node.keys.size() || node.keys[position] != key || node.values[position].page == 0) return {};
  return impl->read_value(node.values[position]);
}
void Storage::put(const std::string& key, const std::string& value) {
  impl->check(); require(impl->active, "write requires a transaction");
  require(!key.empty() && key.size() <= 512, "key length must be 1..512 bytes");
  require(value.size() <= UINT32_MAX, "value exceeds supported length");
  uint64_t leaf = impl->leaf_for(key);
  auto node = decode_node(impl->page(leaf));
  size_t position = size_t(std::lower_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
  const bool existing = position < node.keys.size() && node.keys[position] == key;
  Pointer pointer;
  if (existing && node.values[position].page && value.size() <= node.values[position].length)
    pointer = impl->replace_value(node.values[position], value);
  else pointer = impl->append_value(value);
  if (existing) {
    node.values[position] = pointer;
    impl->write_page(leaf, encode_node(node));
    return;
  }
  uint64_t root = impl->root();
  if (auto split = impl->insert(root, key, pointer)) {
    Node new_root; new_root.leaf = false;
    new_root.keys.push_back(split->key); new_root.children = {root, split->right};
    impl->set_root(impl->allocate(encode_node(new_root)));
  }
}
void Storage::erase(const std::string& key) {
  impl->check(); require(impl->active, "erase requires a transaction");
  uint64_t leaf = impl->leaf_for(key); auto node = decode_node(impl->page(leaf));
  size_t position = size_t(std::lower_bound(node.keys.begin(), node.keys.end(), key) - node.keys.begin());
  if (position < node.keys.size() && node.keys[position] == key && node.values[position].page) {
    node.values[position] = {}; impl->write_page(leaf, encode_node(node));
  }
}
void Storage::scan(const std::string& prefix, const std::function<void(const std::string&, const std::string&)>& callback) {
  impl->check(); uint64_t leaf = impl->leaf_for(prefix);
  while (leaf) {
    auto node = decode_node(impl->page(leaf)); require(node.leaf, "invalid leaf chain");
    auto first = std::lower_bound(node.keys.begin(), node.keys.end(), prefix);
    for (size_t i = size_t(first - node.keys.begin()); i < node.keys.size(); ++i) {
      if (node.keys[i].compare(0, prefix.size(), prefix) != 0) return;
      if (node.values[i].page) callback(node.keys[i], impl->read_value(node.values[i]));
    }
    leaf = node.next;
  }
}
void Storage::begin() { impl->begin(); }
bool Storage::in_transaction() const { return impl->active; }
uint64_t Storage::savepoint() const { return impl->savepoint(); }
void Storage::rollback_to(uint64_t point) { impl->rollback_to(point); }
void Storage::rollback() { impl->rollback(); }
void Storage::commit() { impl->commit(); }
void Storage::checkpoint() { impl->checkpoint(); }
void Storage::close() { impl->close(); }
const std::filesystem::path& Storage::directory() const { return impl->path; }
}
