/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include "sql/engine/basic/file_sql/file_scan_utils.h"

#include <dirent.h>
#include <fcntl.h>
#include <fnmatch.h>
#include <locale.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <charconv>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <limits>
#include <map>
#include <stdexcept>

#include "common/json_type/ob_json_base.h"
#include "common/json_type/ob_json_tree.h"

namespace oceanbase
{
namespace sql
{
namespace file_sql
{
using namespace common;
namespace
{
struct Failure : std::runtime_error {
  int code;
  Failure(int c, const std::string &s) : std::runtime_error(s), code(c)
  {
  }
};
void require(bool condition, const std::string &message, int code = OB_INVALID_DATA)
{
  if (!condition) {
    throw Failure(code, message);
  }
}
template <class F>
int protect(std::string &error, F &&f)
{
  try {
    f();
    return OB_SUCCESS;
  } catch (const Failure &e) {
    error = e.what();
    return e.code;
  } catch (const std::bad_alloc &) {
    error.clear();
    return OB_ALLOCATE_MEMORY_FAILED;
  } catch (const std::exception &e) {
    error = e.what();
    return OB_INVALID_DATA;
  }
}
struct Fd {
  int value = -1;
  Fd() = default;
  explicit Fd(int v) : value(v)
  {
  }
  ~Fd()
  {
    if (value >= 0) {
      ::close(value);
    }
  }
  Fd(const Fd &) = delete;
  Fd &operator=(const Fd &) = delete;
  Fd(Fd &&o) noexcept : value(o.value)
  {
    o.value = -1;
  }
  Fd &operator=(Fd &&o) noexcept
  {
    if (value >= 0) {
      ::close(value);
    }
    value = o.value;
    o.value = -1;
    return *this;
  }
};
void valid_path(const std::string &path)
{
  require(!path.empty() && path.size() < 4096 && path.find('\0') == std::string::npos,
          "invalid local file path", OB_INVALID_ARGUMENT);
}
std::string canonical(const std::string &path)
{
  valid_path(path);
  std::array<char, 4096> buffer{};
  if (::realpath(path.c_str(), buffer.data()) == nullptr) {
    const int code = errno == ENOENT ? OB_FILE_NOT_EXIST : OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS;
    throw Failure(code, "cannot resolve local path: " + path);
  }
  return buffer.data();
}
std::string root_path(const std::string &root)
{
  require(!root.empty() && root != "NULL" && root != "null",
          "secure_file_priv does not permit file SQL", OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
  auto value = canonical(root);
  struct stat st {
  };
  require(::stat(value.c_str(), &st) == 0 && S_ISDIR(st.st_mode),
          "secure_file_priv must name a directory", OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
  return value;
}
std::string relative(const std::string &path, const std::string &root)
{
  require(path.size() > root.size() && path.compare(0, root.size(), root) == 0 &&
              (root == "/" || path[root.size()] == '/'),
          "path escapes secure_file_priv: " + path, OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
  return path.substr(root == "/" ? 1 : root.size() + 1);
}
Fd walk(const std::string &root, const std::string &rel, bool directory)
{
  Fd current(::open("/", O_RDONLY | O_CLOEXEC | O_DIRECTORY));
  require(current.value >= 0, "cannot open filesystem root", OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
  // Open every component of the canonical security root as well. An
  // absolute open with O_NOFOLLOW only protects its final component.
  std::string path = root.substr(1);
  if (!rel.empty()) {
    if (!path.empty()) {
      path += '/';
    }
    path += rel;
  }
  size_t pos = 0;
  while (pos < path.size()) {
    auto end = path.find('/', pos);
    bool last = end == std::string::npos;
    auto part = path.substr(pos, last ? path.size() - pos : end - pos);
    require(!part.empty() && part != "." && part != "..", "invalid secure path component",
            OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
    int flags = O_CLOEXEC | O_NOFOLLOW;
    if (!last) {
      flags |= O_PATH | O_DIRECTORY;
    } else {
      flags |= O_RDONLY | O_NONBLOCK;
      if (directory) {
        flags |= O_DIRECTORY;
      }
    }
    Fd next(::openat(current.value, part.c_str(), flags));
    if (next.value < 0) {
      const int code = errno == ENOENT ? OB_FILE_NOT_EXIST : OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS;
      throw Failure(code, "cannot securely open path component: " + part);
    }
    current = std::move(next);
    if (last) {
      break;
    }
    pos = end + 1;
  }
  return current;
}
Identity identity(int fd)
{
  struct stat st {
  };
  require(::fstat(fd, &st) == 0 && S_ISREG(st.st_mode), "input must be a regular local file",
          OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
  require(st.st_size >= 0 && static_cast<uint64_t>(st.st_size) <= (uint64_t(1) << 40),
          "file exceeds 1 TiB resource limit");
  return {static_cast<uint64_t>(st.st_dev),
          static_cast<uint64_t>(st.st_ino),
          static_cast<uint64_t>(st.st_size),
          st.st_mtim.tv_sec,
          st.st_mtim.tv_nsec,
          st.st_ctim.tv_sec,
          st.st_ctim.tv_nsec};
}
std::string lexical_path(const std::string &path)
{
  valid_path(path);
  std::string absolute = path;
  if (absolute.front() != '/') {
    std::array<char, 4096> cwd{};
    require(::getcwd(cwd.data(), cwd.size()) != nullptr, "cannot resolve working directory");
    absolute = std::string(cwd.data()) + "/" + absolute;
  }
  std::vector<std::string> parts;
  size_t pos = 1;
  while (pos <= absolute.size()) {
    auto end = absolute.find('/', pos);
    auto part = absolute.substr(pos, end == std::string::npos ? absolute.size() - pos : end - pos);
    if (part == "..") { if (!parts.empty()) { parts.pop_back(); } }
    else if (!part.empty() && part != ".") { parts.push_back(part); }
    if (end == std::string::npos) { break; }
    pos = end + 1;
  }
  std::string result;
  for (const auto &part : parts) { result += "/" + part; }
  return result.empty() ? "/" : result;
}
Fd input(const std::string &path, const std::string &root, std::string &resolved)
{
  auto secure = root_path(root);
  auto candidate = lexical_path(path);
  relative(candidate, secure); // Reject out-of-bound paths before probing the filesystem.
  resolved = canonical(candidate);
  return walk(secure, relative(resolved, secure), false);
}
void check(int fd, const ScanSpec &spec)
{
  require(identity(fd) == spec.identity, "input file changed during file SQL: " + spec.path);
  struct stat st {
  };
  require(::lstat(spec.path.c_str(), &st) == 0 && S_ISREG(st.st_mode) &&
              static_cast<uint64_t>(st.st_dev) == spec.identity.device &&
              static_cast<uint64_t>(st.st_ino) == spec.identity.inode,
          "input file was replaced during file SQL: " + spec.path);
}
void read_at(int fd, uint64_t offset, void *buffer, size_t size)
{
  size_t done = 0;
  while (done < size) {
    ssize_t n = ::pread(fd, static_cast<char *>(buffer) + done, size - done, offset + done);
    if (n < 0 && errno == EINTR) {
      continue;
    }
    require(n > 0, "truncated or unreadable input file");
    done += n;
  }
}
uint64_t little(const char *p, size_t size)
{
  uint64_t x = 0;
  for (size_t i = 0; i < size; ++i) {
    x |= uint64_t(static_cast<unsigned char>(p[i])) << (i * 8);
  }
  return x;
}
bool utf8(const std::string &s)
{
  size_t i = 0;
  while (i < s.size()) {
    uint32_t c = static_cast<unsigned char>(s[i++]);
    if (c < 128) {
      continue;
    }
    unsigned n = c >= 0xc2 && c <= 0xdf   ? 1
                 : c >= 0xe0 && c <= 0xef ? 2
                 : c >= 0xf0 && c <= 0xf4 ? 3
                                          : 0;
    if (!n || i + n > s.size()) {
      return false;
    }
    uint32_t value = c & ((1u << (6 - n)) - 1);
    for (unsigned j = 0; j < n; ++j) {
      c = static_cast<unsigned char>(s[i++]);
      if ((c & 0xc0) != 0x80) {
        return false;
      }
      value = (value << 6) | (c & 63);
    }
    if ((n == 1 && value < 0x80) || (n == 2 && value < 0x800) || (n == 3 && value < 0x10000) ||
        value > 0x10ffff || (value >= 0xd800 && value <= 0xdfff)) {
      return false;
    }
  }
  return true;
}
bool integer(const std::string &s, int64_t &v)
{
  if (s.empty()) {
    return false;
  }
  auto b = s.data(), e = b + s.size();
  if (*b == '+') {
    ++b;
    if (b == e || *b < '0' || *b > '9') {
      return false;
    }
  }
  if (b == e) {
    return false;
  }
  auto r = std::from_chars(b, e, v);
  return r.ec == std::errc() && r.ptr == e;
}
bool number(const std::string &s, double &v)
{
  if (s.find_first_not_of("0123456789+-.eE") != std::string::npos) {
    return false;
  }
  if (s.empty() || s.size() > 128 || s.front() == ' ' || s.back() == ' ') {
    return false;
  }
  struct Locale {
    locale_t value = newlocale(LC_NUMERIC_MASK, "C", nullptr);
    ~Locale()
    {
      if (value) {
        freelocale(value);
      }
    }
  };
  static const Locale locale;
  if (!locale.value) {
    return false;
  }
  char *end = nullptr;
  errno = 0;
  v = strtod_l(s.c_str(), &end, locale.value);
  // strtod can set ERANGE for a representable subnormal. Preserve those values,
  // but do not silently turn a nonzero, out-of-range literal into zero.
  return end == s.c_str() + s.size() && std::isfinite(v) &&
         (errno != ERANGE || v != 0.0);
}
int64_t civil_days(int y, unsigned m, unsigned d)
{
  y -= m <= 2;
  const int era = (y >= 0 ? y : y - 399) / 400;
  const unsigned yo = unsigned(y - era * 400);
  const unsigned doy = (153 * (m > 2 ? m - 3 : m + 9) + 2) / 5 + d - 1;
  return int64_t(era) * 146097 + int64_t(yo * 365 + yo / 4 - yo / 100 + doy) - 719468;
}
bool date_value(const std::string &s, int64_t &us, bool &with_time)
{
  with_time = s.size() > 10;
  if (s.size() != 10 && (s.size() < 19 || s.size() > 26)) {
    return false;
  }
  auto digits = [&](size_t p, size_t n, int &out) {
    out = 0;
    for (size_t i = p; i < p + n; ++i) {
      if (s[i] < '0' || s[i] > '9') {
        return false;
      }
      out = out * 10 + s[i] - '0';
    }
    return true;
  };
  int y, m, d, h = 0, mi = 0, se = 0;
  if (s[4] != '-' || s[7] != '-' || !digits(0, 4, y) || !digits(5, 2, m) || !digits(8, 2, d) ||
      y < 1 || m < 1 || m > 12 || d < 1) {
    return false;
  }
  const int md[] = {31, 28, 31, 30, 31, 30, 31, 31, 30, 31, 30, 31};
  int days = md[m - 1] + (m == 2 && y % 4 == 0 && (y % 100 != 0 || y % 400 == 0));
  if (d > days) {
    return false;
  }
  int64_t fraction = 0;
  if (with_time) {
    if ((s[10] != ' ' && s[10] != 'T') || s[13] != ':' || s[16] != ':' || !digits(11, 2, h) ||
        !digits(14, 2, mi) || !digits(17, 2, se) || h > 23 || mi > 59 || se > 59) {
      return false;
    }
    if (s.size() > 19) {
      if (s[19] != '.' || s.size() == 20) {
        return false;
      }
      for (size_t i = 20; i < 26; ++i) {
        fraction *= 10;
        if (i < s.size()) {
          if (s[i] < '0' || s[i] > '9') {
            return false;
          }
          fraction += s[i] - '0';
        }
      }
    }
  }
  us = ((civil_days(y, m, d) * 24 + h) * 60 + mi) * 60000000 + se * 1000000 + fraction;
  return true;
}
std::string lower(std::string s)
{
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') {
      c += 'a' - 'A';
    }
  }
  return s;
}
constexpr size_t MAX_COLUMN_NAME_BYTES = 256;

void validate_column_name(const std::string &name)
{
  require(!name.empty() && name.size() <= MAX_COLUMN_NAME_BYTES && utf8(name) &&
              name.find('\0') == std::string::npos,
          "invalid file column name");
}

void validate_columns(const std::vector<Column> &cols)
{
  require(!cols.empty() && cols.size() <= MAX_COLUMNS,
          "file SQL column count must be between 1 and 1024");
  std::map<std::string, bool> names;
  for (const auto &c : cols) {
    validate_column_name(c.name);
    require(names.emplace(lower(c.name), true).second, "duplicate file column name: " + c.name);
  }
}

void deduplicate_csv_header(std::vector<Cell> &header)
{
  // Reserve every original name before assigning suffixes, including names
  // that appear later in the header. Zero marks a first occurrence.
  std::map<std::string, size_t> names;
  for (const auto &cell : header) {
    validate_column_name(cell.text);
    names.try_emplace(lower(cell.text), 0);
  }
  for (auto &cell : header) {
    auto &next_suffix = names.at(lower(cell.text));
    if (next_suffix == 0) {
      next_suffix = 2;
    } else {
      std::string candidate;
      do {
        const std::string suffix = "__" + std::to_string(next_suffix++);
        size_t prefix = std::min(cell.text.size(), MAX_COLUMN_NAME_BYTES - suffix.size());
        while (prefix < cell.text.size() &&
               (static_cast<unsigned char>(cell.text[prefix]) & 0xc0) == 0x80) {
          --prefix;
        }
        candidate = cell.text.substr(0, prefix) + suffix;
      } while (!names.try_emplace(lower(candidate), 1).second);
      cell.text = std::move(candidate);
    }
  }
}

struct BinaryWriter {
  std::string data = "SEEKFILE1";
  void num(uint64_t n)
  {
    for (int i = 0; i < 8; ++i) {
      data.push_back(char(n >> (i * 8)));
    }
  }
  void str(const std::string &s)
  {
    num(s.size());
    data.append(s);
  }
};
struct BinaryReader {
  const char *p;
  size_t n, pos = 9;
  BinaryReader(const char *v, size_t z) : p(v), n(z)
  {
    require(n >= 9 && std::memcmp(p, "SEEKFILE1", 9) == 0, "invalid file scan descriptor");
  }
  uint64_t num()
  {
    require(n - pos >= 8, "truncated file scan descriptor");
    auto v = little(p + pos, 8);
    pos += 8;
    return v;
  }
  std::string str()
  {
    auto size = num();
    require(size <= MAX_RECORD && size <= n - pos, "invalid file scan descriptor length");
    std::string value(p + pos, size);
    pos += size;
    return value;
  }
};
void validate_options(const Options &o)
{
  require(o.delimiter && o.delimiter != '\n' && o.delimiter != '\r' &&
              static_cast<unsigned char>(o.delimiter) < 128 && o.delimiter != o.quote,
          "invalid CSV delimiter");
  require(
      (!o.quote || static_cast<unsigned char>(o.quote) < 128) && o.quote != '\n' && o.quote != '\r',
      "invalid CSV quote");
  require(static_cast<unsigned char>(o.escape) < 128 && o.escape != '\n' && o.escape != '\r',
          "invalid CSV escape");
  require(o.null_text.size() <= 1024 && utf8(o.null_text) &&
              o.null_text.find_first_of(std::string(1, o.delimiter) + "\r\n" +
                                        (o.quote ? std::string(1, o.quote) : std::string())) ==
                  std::string::npos,
          "invalid CSV null text");
}
}  // namespace

bool Options::operator==(const Options &o) const
{
  return header == o.header && delimiter == o.delimiter && quote == o.quote && escape == o.escape &&
         null_text == o.null_text;
}
bool Identity::operator==(const Identity &o) const
{
  return device == o.device && inode == o.inode && size == o.size && mtime_sec == o.mtime_sec &&
         mtime_ns == o.mtime_ns && ctime_sec == o.ctime_sec && ctime_ns == o.ctime_ns;
}
std::string ScanSpec::encode() const
{
  BinaryWriter w;
  w.num(uint8_t(format));
  w.str(path);
  w.num(identity.device);
  w.num(identity.inode);
  w.num(identity.size);
  w.num(identity.mtime_sec);
  w.num(identity.mtime_ns);
  w.num(identity.ctime_sec);
  w.num(identity.ctime_ns);
  w.num(options.header);
  w.num(uint8_t(options.delimiter));
  w.num(uint8_t(options.quote));
  w.num(uint8_t(options.escape));
  w.str(options.null_text);
  w.num(rows);
  w.num(columns.size());
  for (const auto &c : columns) {
    w.str(c.name);
    w.num(uint8_t(c.kind));
    w.num(c.length);
    w.num(c.nullable);
    w.num(c.scale);
  }
  return w.data;
}
int ScanSpec::decode(const char *data, size_t size, ScanSpec &s, std::string &error)
{
  return protect(error, [&] {
    BinaryReader r(data, size);
    auto f = r.num();
    require(f <= uint8_t(Format::COPY), "invalid file format");
    s.format = Format(f);
    s.path = r.str();
    s.identity.device = r.num();
    s.identity.inode = r.num();
    s.identity.size = r.num();
    s.identity.mtime_sec = r.num();
    s.identity.mtime_ns = r.num();
    s.identity.ctime_sec = r.num();
    s.identity.ctime_ns = r.num();
    s.options.header = r.num();
    s.options.delimiter = r.num();
    s.options.quote = r.num();
    s.options.escape = r.num();
    s.options.null_text = r.str();
    s.rows = r.num();
    auto n = r.num();
    require(n > 0 && n <= MAX_COLUMNS, "invalid scan column count");
    s.columns.clear();
    for (size_t i = 0; i < n; ++i) {
      Column c;
      c.name = r.str();
      auto k = r.num();
      require(k <= uint8_t(Kind::DATETIME), "invalid scan column type");
      c.kind = Kind(k);
      c.length = r.num();
      c.nullable = r.num() != 0;
      const auto scale = r.num();
      require(scale <= 6, "invalid file column scale");
      c.scale = scale;
      s.columns.push_back(c);
    }
    require(r.pos == r.n, "trailing file scan descriptor bytes");
    validate_options(s.options);
    validate_columns(s.columns);
  });
}
Kind classify(const std::string &s)
{
  if (lower(s) == "true" || lower(s) == "false") {
    return Kind::BOOLEAN;
  }
  int64_t i = 0;
  if (integer(s, i)) {
    return Kind::BIGINT;
  }
  // An out-of-range integer remains exact text instead of silently rounding to DOUBLE.
  bool integral = !s.empty();
  for (size_t p = 0; p < s.size(); ++p) {
    integral &= (s[p] >= '0' && s[p] <= '9') || (p == 0 && (s[p] == '-' || s[p] == '+'));
  }
  double d;
  if (!integral && number(s, d)) {
    return Kind::DOUBLE;
  }
  bool time = false;
  if (date_value(s, i, time)) {
    return time ? Kind::DATETIME : Kind::DATE;
  }
  return Kind::VARCHAR;
}
Kind widen(Kind a, Kind b)
{
  if (a == Kind::NIL) {
    return b;
  }
  if (b == Kind::NIL || a == b) {
    return a;
  }
  if ((a == Kind::DATE && b == Kind::DATETIME) || (a == Kind::DATETIME && b == Kind::DATE)) {
    return Kind::DATETIME;
  }
  auto numeric = [](Kind k) {
    return k == Kind::BIGINT || k == Kind::BOOLEAN || k == Kind::DOUBLE;
  };
  if (numeric(a) && numeric(b)) {
    return a == Kind::DOUBLE || b == Kind::DOUBLE ? Kind::DOUBLE : Kind::BIGINT;
  }
  return Kind::VARCHAR;
}
ObObjType object_type(Kind k)
{
  switch (k) {
    case Kind::NIL:
      return ObNullType;
    case Kind::BIGINT:
      return ObIntType;
    case Kind::DOUBLE:
      return ObDoubleType;
    case Kind::BOOLEAN:
      return ObTinyIntType;
    case Kind::DATE:
      return ObDateType;
    case Kind::DATETIME:
      return ObDateTimeType;
    default:
      return ObVarcharType;
  }
}
const char *type_name(Kind k)
{
  switch (k) {
    case Kind::NIL:
      return "NULL";
    case Kind::BIGINT:
      return "BIGINT";
    case Kind::DOUBLE:
      return "DOUBLE";
    case Kind::BOOLEAN:
      return "BOOLEAN";
    case Kind::DATE:
      return "DATE";
    case Kind::DATETIME:
      return "DATETIME";
    default:
      return "VARCHAR";
  }
}
int to_object(const Cell &c, Kind k, ObObj &o, std::string &error)
{
  return protect(error, [&] {
    if (c.is_null) {
      o.set_null();
      return;
    }
    int64_t i = 0;
    double d = 0;
    bool tm = false;
    switch (k) {
      case Kind::NIL:
        require(false, "non-NULL value in inferred NULL column");
        break;
      case Kind::BOOLEAN:
        require(lower(c.text) == "true" || lower(c.text) == "false", "invalid BOOLEAN field");
        o.set_tinyint(lower(c.text) == "true");
        break;
      case Kind::BIGINT:
        if (lower(c.text) == "true" || lower(c.text) == "false") {
          i = lower(c.text) == "true";
        } else {
          require(integer(c.text, i), "invalid BIGINT field");
        }
        o.set_int(i);
        break;
      case Kind::DOUBLE:
        if (lower(c.text) == "true" || lower(c.text) == "false") {
          d = lower(c.text) == "true";
        } else {
          require(number(c.text, d), "invalid DOUBLE field");
        }
        o.set_double(d);
        break;
      case Kind::DATE:
      case Kind::DATETIME:
        require(date_value(c.text, i, tm), "invalid date/datetime field");
        if (k == Kind::DATE) {
          o.set_date(i / 86400000000LL);
        } else {
          o.set_datetime(i);
        }
        break;
      default:
        o.set_varchar(ObString(c.text.size(), c.text.data()));
        o.set_collation_type(CS_TYPE_UTF8MB4_BIN);
        break;
    }
  });
}

// Parquet implementation is kept in the same SQL module and decodes storage pages only.
#include "sql/engine/basic/file_sql/parquet_reader.inc"

struct FileReader::Impl {
  ScanSpec spec;
  std::function<int()> cancel;
  Fd fd;
  std::string error, root;
  std::vector<size_t> projection;
  std::vector<std::string> files;
  uint64_t offset = 0, line = 1, row_number = 0, record_line = 1;
  size_t file_index = 0;
  std::array<char, 65536> buffer{};
  size_t begin = 0, end = 0;
  bool first = true;
  std::unique_ptr<ParquetReader> parquet;
  int get()
  {
    if (begin == end) {
      if (cancel) { int ret = cancel(); require(ret == OB_SUCCESS, "file SQL inference interrupted", ret); }
      ssize_t n;
      do {
        n = ::pread(fd.value, buffer.data(), buffer.size(), offset);
      } while (n < 0 && errno == EINTR);
      require(n >= 0, "file read failed");
      if (n == 0) {
        return EOF;
      }
      offset += n;
      begin = 0;
      end = n;
    }
    int c = static_cast<unsigned char>(buffer[begin++]);
    if (c == '\n') {
      ++line;
    }
    return c;
  }
  int peek()
  {
    int c = get();
    if (c != EOF) {
      --begin;
      if (c == '\n') {
        --line;
      }
    }
    return c;
  }
  void bom()
  {
    if (first) {
      first = false;
      char bytes[3];
      ssize_t n;
      do {
        n = ::pread(fd.value, bytes, 3, 0);
      } while (n < 0 && errno == EINTR);
      require(n >= 0, "cannot read UTF-8 prefix");
      if (n == 3 && std::memcmp(bytes, "\xef\xbb\xbf", 3) == 0) {
        get();
        get();
        get();
      }
    }
  }
  bool csv(std::vector<Cell> &cells)
  {
    record_line = line;
    bom();
    if (peek() == EOF) {
      return false;
    }
    cells.clear();
    const uint64_t start = offset - (end - begin);
    const auto consume = [&]() {
      const int c = get();
      if (offset - (end - begin) - start > MAX_RECORD) {
        throw Failure(OB_INVALID_DATA, "CSV record exceeds 8 MiB");
      }
      return c;
    };
    bool more = true;
    while (more) {
      Cell c;
      c.is_null = false;
      bool quoted = spec.options.quote && peek() == spec.options.quote;
      bool closed = false;
      if (quoted) {
        consume();
      }
      for (;;) {
        int v = consume();
        if (quoted && !closed) {
          require(v != EOF, "unterminated quoted CSV field");
          if (v == spec.options.escape && spec.options.escape != spec.options.quote &&
              spec.options.escape) {
            int next = consume();
            require(next != EOF, "unterminated CSV escape");
            if (next == spec.options.quote || next == spec.options.escape) {
              v = next;
            } else {
              c.text.push_back(char(v));
              v = next;
            }
          } else if (v == spec.options.quote) {
            if (peek() == spec.options.quote && spec.options.escape == spec.options.quote) {
              consume();
              v = spec.options.quote;
            } else {
              closed = true;
              continue;
            }
          }
        } else {
          if (v == spec.options.delimiter) {
            break;
          }
          if (v == '\n' || v == '\r' || v == EOF) {
            if (v == '\r' && peek() == '\n') {
              consume();
            }
            more = false;
            break;
          }
          require(!closed, "unexpected byte after closing CSV quote");
          require(!spec.options.quote || v != spec.options.quote,
                  "quote inside unquoted CSV field");
        }
        c.text.push_back(char(v));
        require(c.text.size() <= MAX_FIELD, "CSV field exceeds 1 MiB");
      }
      require(utf8(c.text), "CSV field is not valid UTF-8");
      c.is_null = !quoted && c.text == spec.options.null_text;
      cells.push_back(std::move(c));
      require(cells.size() <= MAX_COLUMNS, "too many CSV columns");
    }
    return true;
  }
  bool json(std::vector<std::pair<std::string, Cell>> &fields)
  {
    record_line = line;
    bom();
    std::string text;
    while (true) {
      int c = get();
      if (c == EOF && text.empty()) {
        return false;
      }
      if (c == '\n' || c == EOF) {
        if (text.find_first_not_of(" \t\r") == std::string::npos) {
          if (c == EOF) {
            return false;
          }
          record_line = line;
          text.clear();
          continue;
        }
        break;
      }
      text.push_back(char(c));
      require(text.size() <= MAX_RECORD, "JSONL record exceeds 8 MiB");
    }
    require(utf8(text), "JSONL record is not valid UTF-8");
    ObArenaAllocator allocator("FileSqlJson");
    ObIJsonBase *base = nullptr;
    require(ObJsonBaseFactory::get_json_base(&allocator, ObString(text.size(), text.data()),
                                             ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE,
                                             base) == OB_SUCCESS &&
                base && base->json_type() == ObJsonNodeType::J_OBJECT,
            "JSONL records must be flat objects");
    auto *object = static_cast<ObJsonObject *>(base);
    fields.clear();
    require(object->element_count() <= MAX_COLUMNS, "too many JSONL fields");
    for (uint64_t i = 0; i < object->element_count(); ++i) {
      ObString key;
      require(object->get_key(i, key) == OB_SUCCESS, "invalid JSON field name");
      auto *v = object->get_value(i);
      Cell cell;
      cell.is_null = v->json_type() == ObJsonNodeType::J_NULL;
      require(
          v->json_type() != ObJsonNodeType::J_OBJECT && v->json_type() != ObJsonNodeType::J_ARRAY,
          "nested JSON objects and arrays are not supported");
      if (!cell.is_null) {
        if (v->json_type() == ObJsonNodeType::J_STRING) {
          auto value = static_cast<ObJsonString *>(v)->value();
          cell.text.assign(value.ptr(), value.length());
        } else {
          ObJsonBuffer out(&allocator);
          require(v->print(out, false) == OB_SUCCESS, "cannot parse JSON scalar");
          cell.text.assign(out.ptr(), out.length());
        }
      }
      cell.inferred_kind = classify(cell.text);
      if (v->json_type() == ObJsonNodeType::J_STRING && cell.inferred_kind != Kind::DATE &&
          cell.inferred_kind != Kind::DATETIME) {
        cell.inferred_kind = Kind::VARCHAR;
      }
      require(cell.text.size() <= MAX_FIELD, "JSONL field exceeds 1 MiB");
      fields.emplace_back(std::string(key.ptr(), key.length()), std::move(cell));
    }
    return true;
  }
  bool raw(std::vector<Cell> &cells)
  {
    if (spec.format == Format::CSV) {
      bool ok = csv(cells);
      if (ok) {
        require(cells.size() == spec.columns.size(), "CSV field count differs from schema");
      }
      return ok;
    }
    if (spec.format == Format::JSONL) {
      std::vector<std::pair<std::string, Cell>> fields;
      if (!json(fields)) {
        return false;
      }
      cells.assign(spec.columns.size(), Cell{});
      for (auto &field : fields) {
        bool found = false;
        for (size_t i = 0; i < spec.columns.size(); ++i) {
          if (spec.columns[i].name == field.first) {
            cells[i] = std::move(field.second);
            found = true;
            break;
          }
        }
        require(found, "JSONL schema changed after inference");
      }
      return true;
    }
    if (spec.format == Format::PARQUET) {
      return parquet->next(cells, projection);
    }
    if (file_index >= files.size()) {
      return false;
    }
    cells.assign(1, Cell{files[file_index++], false});
    return true;
  }
  void reset()
  {
    offset = 0;
    line = 1;
    row_number = 0;
    begin = end = 0;
    first = true;
    file_index = 0;
    if (spec.format == Format::CSV && spec.options.header) {
      std::vector<Cell> header;
      require(csv(header), "missing CSV header");
      require(header.size() == spec.columns.size(), "CSV header changed");
      deduplicate_csv_header(header);
      for (size_t i = 0; i < header.size(); ++i) {
        require(header[i].text == spec.columns[i].name, "CSV header changed");
      }
    }
    if (parquet) {
      parquet->reset();
    }
  }
};
FileReader::FileReader() : impl_(new Impl)
{
}
FileReader::~FileReader() = default;
const std::string &FileReader::error() const
{
  return impl_->error;
}
int FileReader::open(const ScanSpec &s, const std::string &root,
                     const std::vector<size_t> &projection)
{
  auto &p = *impl_;
  return protect(p.error, [&] {
    p.spec = s;
    p.root = root;
    p.projection = projection;
    for (auto i : projection) {
      require(i < s.columns.size(), "invalid projection");
    }
    if (s.format == Format::GLOB) {
      int ret = discover(s.path, root, p.files, p.error);
      require(ret == OB_SUCCESS, p.error, ret);
    } else {
      std::string path;
      p.fd = input(s.path, root, path);
      check(p.fd.value, s);
      if (s.format == Format::PARQUET) {
        p.parquet.reset(new ParquetReader(p.fd.value, s));
      }
    }
    p.reset();
  });
}
int FileReader::next(std::vector<Cell> &row)
{
  auto &p = *impl_;
  bool eof = false;
  int ret = protect(p.error, [&] {
    if (p.spec.format != Format::GLOB) {
      check(p.fd.value, p.spec);
    }
    std::vector<Cell> all;
    bool available = p.raw(all);
    if (p.spec.format != Format::GLOB) { check(p.fd.value, p.spec); }
    if (!available) {
      eof = true;
      return;
    }
    row.clear();
    for (auto i : p.projection) {
      row.push_back(std::move(all[i]));
    }
    ++p.row_number;
  });
  if (ret != OB_SUCCESS) {
    p.error = p.spec.path + ": record " + std::to_string(p.row_number + 1) + ", line " +
              std::to_string(p.record_line) + ": " + p.error;
  }
  return ret == OB_SUCCESS && eof ? OB_ITER_END : ret;
}
int FileReader::validate()
{
  auto &p = *impl_;
  return protect(p.error, [&] { if (p.fd.value >= 0 && p.spec.format != Format::GLOB) { check(p.fd.value, p.spec); } });
}
int FileReader::rewind()
{
  auto &p = *impl_;
  return protect(p.error, [&] {
    if (p.spec.format != Format::GLOB) {
      check(p.fd.value, p.spec);
    }
    p.reset();
  });
}
static void infer_cell(Column &column, const Cell &cell, Kind kind)
{
  if (cell.is_null) {
    column.nullable = true;
  } else {
    column.kind = widen(column.kind, kind);
    column.length = std::max(column.length, uint32_t(cell.text.size()));
    if (kind == Kind::DATETIME && cell.text.size() > 20) {
      column.scale = std::max(column.scale, uint8_t(cell.text.size() - 20));
    }
  }
}

int infer(ScanSpec &s, const std::string &root, std::string &error, const std::function<int()> &cancel)
{
  return protect(error, [&] {
    validate_options(s.options);
    if (s.format == Format::GLOB) {
      std::vector<std::string> files;
      int ret = discover(s.path, root, files, error);
      require(ret == OB_SUCCESS, error, ret);
      s.columns = {{"file", Kind::VARCHAR, 4096}};
      s.rows = files.size();
      return;
    }
    FileReader reader;
    auto &p = *reader.impl_;
    p.cancel = cancel;
    p.fd = input(s.path, root, s.path);
    s.identity = identity(p.fd.value);
    p.spec = s;
    p.root = root;
    s.columns.clear();
    if (s.format == Format::PARQUET) {
      ParquetReader parquet(p.fd.value, s);
      s.columns = parquet.columns();
      s.rows = parquet.rows();
      check(p.fd.value, s);
      return;
    }
    std::vector<Cell> cells;
    uint64_t row = 0;
    try {
      if (s.format == Format::CSV) {
        if (p.csv(cells)) {
          if (s.options.header) {
            deduplicate_csv_header(cells);
          }
          for (size_t i = 0; i < cells.size(); ++i) {
            s.columns.push_back(
                {s.options.header ? cells[i].text : "column" + std::to_string(i), Kind::NIL, 0});
          }
          validate_columns(s.columns);
          if (!s.options.header) {
            for (size_t i = 0; i < cells.size(); ++i) {
              infer_cell(s.columns[i], cells[i], classify(cells[i].text));
            }
            ++row;
          }
        }
        while (p.csv(cells)) {
          require(cells.size() == s.columns.size(), "CSV field count differs from header");
          ++row;
          for (size_t i = 0; i < cells.size(); ++i) {
            infer_cell(s.columns[i], cells[i], classify(cells[i].text));
          }
          if (row % 256 == 0) {
            check(p.fd.value, s);
          }
        }
      } else {
        std::vector<std::pair<std::string, Cell>> fields;
        std::vector<uint64_t> seen;
        while (p.json(fields)) {
          ++row;
          for (auto &f : fields) {
            auto it = std::find_if(s.columns.begin(), s.columns.end(),
                                   [&](const Column &c) { return c.name == f.first; });
            if (it == s.columns.end()) {
              s.columns.push_back({f.first, Kind::NIL, 0});
              seen.push_back(0);
              it = std::prev(s.columns.end());
              require(s.columns.size() <= MAX_COLUMNS, "JSONL field union exceeds 1024 columns");
            }
            ++seen[it - s.columns.begin()];
            infer_cell(*it, f.second, f.second.inferred_kind);
          }
          if (row % 256 == 0) {
            check(p.fd.value, s);
          }
        }
        for (size_t i = 0; i < seen.size(); ++i) {
          s.columns[i].nullable = s.columns[i].nullable || seen[i] < row;
        }
      }
    } catch (const Failure &e) {
      throw Failure(e.code, s.path + ": record " + std::to_string(row + 1) + ", line " +
                                std::to_string(p.record_line) + ": " + e.what());
    }
    for (auto &column : s.columns) {
      column.nullable = column.nullable || column.kind == Kind::NIL;
    }
    validate_columns(s.columns);
    s.rows = row;
    check(p.fd.value, s);
  });
}
int verify(const ScanSpec &s, const std::string &root, std::string &error)
{
  if (s.format == Format::GLOB) {
    std::vector<std::string> files;
    return discover(s.path, root, files, error);
  }
  return protect(error, [&] {
    std::string path;
    Fd fd = input(s.path, root, path);
    check(fd.value, s);
  });
}

int discover(const std::string &pattern, const std::string &secure, std::vector<std::string> &files,
             std::string &error)
{
  return protect(error, [&] {
    valid_path(pattern);
    auto root = root_path(secure);
    std::string absolute = pattern;
    if (pattern.front() != '/') {
      std::array<char, 4096> cwd{};
      require(getcwd(cwd.data(), cwd.size()), "cannot resolve working directory");
      absolute = std::string(cwd.data()) + "/" + pattern;
    }
    auto rel = relative(absolute, root);
    std::vector<std::string> parts;
    size_t pos = 0;
    while (pos < rel.size()) {
      auto end = rel.find('/', pos);
      auto part = rel.substr(pos, end == std::string::npos ? rel.size() - pos : end - pos);
      require(!part.empty() && part != ".." && part != ".", "glob escapes secure_file_priv",
              OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
      parts.push_back(part);
      if (end == std::string::npos) {
        break;
      }
      pos = end + 1;
    }
    std::vector<std::string> dirs = {""};
    files.clear();
    for (size_t level = 0; level < parts.size(); ++level) {
      std::vector<std::string> next;
      for (const auto &dir : dirs) {
        Fd fd = walk(root, dir, true);
        DIR *raw = fdopendir(fd.value);
        require(raw, "cannot enumerate glob directory");
        fd.value = -1;
        std::unique_ptr<DIR, decltype(&closedir)> listing(raw, closedir);
        for (;;) {
          errno = 0;
          auto *entry = readdir(listing.get());
          if (entry == nullptr) {
            require(errno == 0, "cannot finish glob directory enumeration", OB_IO_ERROR);
            break;
          }
          std::string name = entry->d_name;
          if (name == "." || name == ".." ||
              fnmatch(parts[level].c_str(), name.c_str(), FNM_PERIOD) != 0) {
            continue;
          }
          struct stat st {
          };
          require(fstatat(dirfd(listing.get()), name.c_str(), &st, AT_SYMLINK_NOFOLLOW) == 0,
                  "glob file changed during discovery");
          auto path = dir.empty() ? name : dir + "/" + name;
          if (level + 1 == parts.size()) {
            if (S_ISREG(st.st_mode)) {
              files.push_back(root + (root == "/" ? "" : "/") + path);
            }
          } else if (S_ISDIR(st.st_mode)) {
            next.push_back(path);
          }
          require(files.size() + next.size() <= 10000, "glob exceeds 10000 entries");
        }
      }
      dirs = std::move(next);
    }
    std::sort(files.begin(), files.end());
  });
}

namespace
{
Fd export_parent(const std::string &path, const std::string &secure)
{
  const auto slash = path.find_last_of('/');
  const auto root = root_path(secure);
  const auto parent_path = lexical_path(slash == std::string::npos ? "." : path.substr(0, slash == 0 ? 1 : slash));
  if (parent_path != root) {
    relative(parent_path, root);
  }
  const auto parent = canonical(parent_path);
  return walk(root, parent == root ? "" : relative(parent, root), true);
}
}  // namespace

struct CsvWriter::Impl {
  Fd parent, fd;
  ScanSpec spec;
  std::string name, temp, error;
  bool finished = false;
  ~Impl()
  {
    if (parent.value >= 0 && !temp.empty()) {
      unlinkat(parent.value, temp.c_str(), 0);
    }
  }
  void write(const std::string &text)
  {
    size_t pos = 0;
    while (pos < text.size()) {
      ssize_t n = ::write(fd.value, text.data() + pos, text.size() - pos);
      if (n < 0 && errno == EINTR) {
        continue;
      }
      require(n > 0, "CSV export write failed");
      pos += n;
    }
  }
  void row(const std::vector<Cell> &cells)
  {
    require(cells.size() == spec.columns.size(), "CSV export column count mismatch");
    std::string text;
    for (size_t i = 0; i < cells.size(); ++i) {
      if (i) {
        text += spec.options.delimiter;
      }
      if (cells[i].is_null) {
        text += spec.options.null_text;
        require(text.size() < MAX_RECORD, "export row exceeds 8 MiB");
        continue;
      }
      const auto &s = cells[i].text;
      require(utf8(s), "CSV export requires UTF-8 text");
      require(s.size() <= MAX_FIELD, "export field exceeds 1 MiB");
      bool quoted = (i == 0 && s.compare(0, 3, "\xef\xbb\xbf") == 0) ||
                    s == spec.options.null_text ||
                    s.find_first_of(std::string(1, spec.options.delimiter) + "\r\n" +
                                    spec.options.quote) != std::string::npos;
      require(!quoted || spec.options.quote, "CSV quote is disabled but field needs quoting");
      if (quoted) {
        text += spec.options.quote;
      }
      for (char c : s) {
        if (quoted && (c == spec.options.quote ||
                       (spec.options.escape != spec.options.quote && c == spec.options.escape))) {
          require(spec.options.escape, "CSV escape is disabled");
          text += spec.options.escape;
        }
        text += c;
      }
      if (quoted) {
        text += spec.options.quote;
      }
      require(text.size() < MAX_RECORD, "export row exceeds 8 MiB");
    }
    text += '\n';
    write(text);
  }
};
CsvWriter::CsvWriter() : impl_(new Impl)
{
}
CsvWriter::~CsvWriter() = default;
const std::string &CsvWriter::error() const
{
  return impl_->error;
}
int CsvWriter::open(const ScanSpec &s, const std::string &secure)
{
  auto &p = *impl_;
  return protect(p.error, [&] {
    require(p.fd.value < 0 && p.temp.empty() && !p.finished,
            "CSV export is already open", OB_INVALID_ARGUMENT);
    validate_options(s.options);
    valid_path(s.path);
    p.spec = s;
    auto slash = s.path.find_last_of('/');
    p.name = slash == std::string::npos ? s.path : s.path.substr(slash + 1);
    require(!p.name.empty() && p.name != "." && p.name != "..", "invalid export filename");
    p.parent = export_parent(s.path, secure);
    struct stat st {
    };
    int exists = fstatat(p.parent.value, p.name.c_str(), &st, AT_SYMLINK_NOFOLLOW);
    require(exists < 0 && errno == ENOENT, "CSV export target already exists",
            OB_FILE_ALREADY_EXIST);
    for (unsigned i = 0; i < 100; ++i) {
      auto candidate = ".seekdb-copy-" + std::to_string(getpid()) + "-" +
               std::to_string(reinterpret_cast<uintptr_t>(&p)) + "-" + std::to_string(i);
      int fd = openat(p.parent.value, candidate.c_str(),
                      O_WRONLY | O_CREAT | O_EXCL | O_CLOEXEC | O_NOFOLLOW, 0600);
      if (fd >= 0) {
        p.fd = Fd(fd);
        // The destructor may unlink only a file this writer actually created.
        // swap is noexcept, including when allocation fails during later writes.
        p.temp.swap(candidate);
        break;
      }
      require(errno == EEXIST, "cannot create CSV export temporary file");
    }
    require(p.fd.value >= 0, "cannot allocate unique CSV export temporary file");
    if (s.options.header) {
      std::vector<Cell> names;
      for (const auto &c : s.columns) {
        names.push_back({c.name, false});
      }
      p.row(names);
    }
  });
}
int CsvWriter::row(const std::vector<Cell> &cells)
{
  return protect(impl_->error, [&] { impl_->row(cells); });
}
int CsvWriter::finish(const std::string &secure)
{
  auto &p = *impl_;
  return protect(p.error, [&] {
    require(p.fd.value >= 0 && !p.finished, "CSV export is not open");
    require(fsync(p.fd.value) == 0, "cannot sync CSV export");
    // Reopen under the current policy. A directory fd remains valid even
    // after its directory is moved outside secure_file_priv.
    const auto destination = export_parent(p.spec.path, secure);
    struct stat original{}, current{};
    require(fstat(p.parent.value, &original) == 0 && fstat(destination.value, &current) == 0 &&
                original.st_dev == current.st_dev && original.st_ino == current.st_ino,
            "CSV export directory changed", OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
    if (linkat(p.parent.value, p.temp.c_str(), destination.value, p.name.c_str(), 0) != 0) {
      const int code = errno == EEXIST ? OB_FILE_ALREADY_EXIST : OB_IO_ERROR;
      throw Failure(code, "cannot publish CSV export");
    }
    // Publication is the commit point. A cleanup failure must not turn an
    // already visible, complete export into a failed query. Retain ownership
    // of the temporary link so destruction retries cleanup.
    p.finished = true;
    if (unlinkat(p.parent.value, p.temp.c_str(), 0) == 0) {
      p.temp.clear();
    }
  });
}
}  // namespace file_sql
}  // namespace sql
}  // namespace oceanbase
