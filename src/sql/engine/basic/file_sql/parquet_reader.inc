/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
// Included inside file_sql. This decoder implements the Apache Parquet storage
// format; query planning and evaluation remain entirely in seekdb.
namespace
{
struct CompactNode {
  int64_t integer = 0;
  std::string text;
  std::map<int, CompactNode> fields;
  std::vector<CompactNode> list;
  const CompactNode &at(int key) const
  {
    auto it = fields.find(key);
    require(it != fields.end(), "missing Parquet metadata field " + std::to_string(key));
    return it->second;
  }
  int64_t num(int key) const
  {
    return at(key).integer;
  }
  int64_t opt(int key, int64_t fallback) const
  {
    auto it = fields.find(key);
    return it == fields.end() ? fallback : it->second.integer;
  }
  bool has(int key) const
  {
    return fields.count(key) != 0;
  }
};
struct Bytes {
  const char *data;
  size_t size, pos = 0;
  Bytes(const char *d, size_t s) : data(d), size(s)
  {
  }
  explicit Bytes(const std::string &s) : Bytes(s.data(), s.size())
  {
  }
  uint8_t byte()
  {
    require(pos < size, "truncated Parquet encoding");
    return static_cast<unsigned char>(data[pos++]);
  }
  uint64_t varint()
  {
    uint64_t value = 0;
    for (unsigned shift = 0; shift < 70; shift += 7) {
      auto c = byte();
      require(shift < 63 || c <= 1, "overflowing Parquet varint");
      value |= uint64_t(c & 127) << shift;
      if (!(c & 128)) {
        return value;
      }
    }
    require(false, "invalid Parquet varint");
    return 0;
  }
  int64_t zigzag()
  {
    uint64_t v = varint();
    return static_cast<int64_t>((v >> 1) ^ uint64_t(-int64_t(v & 1)));
  }
  uint64_t fixed(size_t n)
  {
    require(n <= 8 && n <= size - pos, "truncated Parquet primitive");
    auto value = little(data + pos, n);
    pos += n;
    return value;
  }
  std::string str(size_t n)
  {
    require(n <= size - pos && n <= MAX_PAGE, "invalid Parquet byte length");
    std::string value(data + pos, n);
    pos += n;
    return value;
  }
};
struct Compact : Bytes {
  size_t nodes = 0;
  using Bytes::Bytes;
  CompactNode value(unsigned type, unsigned depth = 0)
  {
    require(depth <= 32 && ++nodes <= 100000, "Parquet metadata resource limit exceeded");
    CompactNode node;
    switch (type) {
      case 1:
        node.integer = 1;
        break;
      case 2:
        node.integer = 0;
        break;
      case 3:
        node.integer = int8_t(byte());
        break;
      case 4:
      case 5:
      case 6:
        node.integer = zigzag();
        require(type != 4 || (node.integer >= INT16_MIN && node.integer <= INT16_MAX), "compact i16 overflow");
        require(type != 5 || (node.integer >= INT32_MIN && node.integer <= INT32_MAX), "compact i32 overflow");
        break;
      case 7:
        node.integer = fixed(8);
        break;
      case 8: {
        auto n = varint();
        require(n <= MAX_PAGE, "Parquet metadata string too large");
        node.text = str(n);
        break;
      }
      case 9:
      case 10: {
        auto h = byte();
        uint64_t n = h >> 4;
        if (n == 15) {
          n = varint();
        }
        require(n <= 100000, "Parquet metadata list too large");
        for (size_t i = 0; i < n; ++i) {
          auto t = h & 15;
          if (t == 1 || t == 2) {
            t = byte();
            require(t == 1 || t == 2, "invalid compact boolean");
          }
          node.list.push_back(value(t, depth + 1));
        }
        break;
      }
      case 11: {
        auto n = varint();
        require(n <= 100000, "Parquet metadata map too large");
        if (n) {
          auto h = byte();
          for (size_t i = 0; i < n; ++i) {
            value(h >> 4, depth + 1);
            value(h & 15, depth + 1);
          }
        }
        break;
      }
      case 12: {
        int previous = 0;
        for (;;) {
          auto h = byte();
          if (h == 0) {
            break;
          }
          auto delta = h >> 4;
          int64_t raw_id = delta ? previous + delta : zigzag();
          require(raw_id > 0 && raw_id <= 32767, "invalid compact field id");
          int id = static_cast<int>(raw_id);
          require(node.fields.emplace(id, value(h & 15, depth + 1)).second,
                  "duplicate compact field");
          previous = id;
        }
        break;
      }
      default:
        require(false, "invalid Thrift compact metadata type");
    }
    return node;
  }
};
struct Hybrid {
  Bytes bytes;
  unsigned width;
  uint64_t left = 0, value = 0;
  bool packed = false;
  size_t bit = 0, base = 0;
  Hybrid(const char *d, size_t n, unsigned w) : bytes(d, n), width(w)
  {
    require(w <= 32, "invalid Parquet bit width");
  }
  uint32_t next()
  {
    if (!left) {
      uint64_t header = bytes.varint();
      require(header > 0, "empty Parquet RLE run");
      packed = header & 1;
      if (packed) {
        require((header >> 1) <= uint64_t(MAX_PAGE) * 8, "Parquet RLE run exceeds resource limit");
        left = (header >> 1) * 8;
        uint64_t n = (left * width + 7) / 8;
        require(n <= bytes.size - bytes.pos, "truncated bit-packed run");
        base = bytes.pos;
        bytes.pos += n;
        bit = 0;
      } else {
        left = header >> 1;
        value = bytes.fixed((width + 7) / 8);
      }
    }
    --left;
    if (!packed) {
      return value;
    }
    uint32_t v = 0;
    for (unsigned i = 0; i < width; ++i) {
      v |=
          uint32_t(
              (static_cast<unsigned char>(bytes.data[base + (bit + i) / 8]) >> ((bit + i) % 8)) & 1)
          << i;
    }
    bit += width;
    return v;
  }
};
std::string unpack_snappy(const std::string &input)
{
  Bytes in(input);
  uint64_t size = in.varint();
  require(size <= MAX_PAGE, "Snappy output exceeds page limit");
  std::string output;
  output.reserve(size);
  while (in.pos < in.size) {
    auto tag = in.byte();
    unsigned kind = tag & 3;
    uint64_t length = 0, offset = 0;
    if (kind == 0) {
      unsigned n = tag >> 2;
      if (n < 60) {
        length = n + 1;
      } else {
        length = in.fixed(n - 59) + 1;
      }
      require(length <= size - output.size() && length <= in.size - in.pos,
              "invalid Snappy literal");
      output.append(in.data + in.pos, length);
      in.pos += length;
    } else {
      if (kind == 1) {
        length = 4 + ((tag >> 2) & 7);
        offset = ((tag & 0xe0) << 3) | in.byte();
      } else if (kind == 2) {
        length = 1 + (tag >> 2);
        offset = in.fixed(2);
      } else {
        length = 1 + (tag >> 2);
        offset = in.fixed(4);
      }
      require(offset > 0 && offset <= output.size() && length <= size - output.size(),
              "invalid Snappy copy");
      for (size_t i = 0; i < length; ++i) {
        output.push_back(output[output.size() - offset]);
      }
    }
  }
  require(output.size() == size, "Snappy uncompressed length mismatch");
  return output;
}
std::string temporal_text(int64_t us, bool date)
{
  int64_t days = us / 86400000000LL, rem = us % 86400000000LL;
  if (rem < 0) {
    --days;
    rem += 86400000000LL;
  }
  int64_t z = days + 719468;
  int64_t era = (z >= 0 ? z : z - 146096) / 146097;
  unsigned doe = z - era * 146097;
  unsigned yo = (doe - doe / 1460 + doe / 36524 - doe / 146096) / 365;
  int y = yo + era * 400;
  unsigned doy = doe - (365 * yo + yo / 4 - yo / 100);
  unsigned mp = (5 * doy + 2) / 153;
  unsigned d = doy - (153 * mp + 2) / 5 + 1;
  unsigned m = mp < 10 ? mp + 3 : mp - 9;
  y += m <= 2;
  require(y >= 1 && y <= 9999, "Parquet date/timestamp is outside SQL range");
  char buffer[40];
  if (date) {
    snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u", y, m, d);
  } else {
    snprintf(buffer, sizeof(buffer), "%04d-%02u-%02u %02ld:%02ld:%02ld.%06ld", y, m, d,
             rem / 3600000000LL, (rem / 60000000) % 60, (rem / 1000000) % 60, rem % 1000000);
  }
  return buffer;
}
struct ParquetField {
  int type = 0, length = 0, repetition = 0, converted = -1, unit = 1;
  Kind kind = Kind::NIL;
  std::string name;
};
struct Chunk {
  uint64_t offset = 0, end = 0, values = 0;
  int codec = 0;
};
struct Group {
  uint64_t rows = 0;
  std::vector<Chunk> chunks;
};
class ParquetReader
{
 public:
  ParquetReader(int fd, const ScanSpec &spec) : fd_(fd)
  {
    load(spec);
  }
  const std::vector<Column> &columns() const
  {
    return columns_;
  }
  uint64_t rows() const
  {
    return rows_;
  }
  void reset()
  {
    group_ = 0;
    row_ = 0;
    streams_.clear();
  }
  bool next(std::vector<Cell> &cells, const std::vector<size_t> &projection)
  {
    while (group_ < groups_.size() && row_ == groups_[group_].rows) {
      ++group_;
      row_ = 0;
      streams_.clear();
    }
    if (group_ >= groups_.size()) {
      return false;
    }
    if (streams_.empty() && !projection.empty()) {
      for (auto i : projection) {
        streams_.emplace_back(new Stream(*this, fields_[i], groups_[group_].chunks[i]));
      }
    }
    cells.assign(columns_.size(), Cell{});
    for (size_t p = 0; p < projection.size(); ++p) {
      cells[projection[p]] = streams_[p]->next();
    }
    size_t memory = 0;
    for (const auto &stream : streams_) {
      memory += stream->memory();
    }
    require(memory <= MAX_WORKING_SET, "Parquet projected pages exceed 64 MiB working set");
    ++row_;
    return true;
  }

 private:
  struct Stream {
    ParquetReader &owner;
    ParquetField field;
    Chunk chunk;
    uint64_t offset, seen = 0;
    std::string data;
    std::vector<Cell> dictionary;
    size_t dictionary_bytes = 0;
    bool dictionary_seen = false;
    std::unique_ptr<Bytes> values;
    std::unique_ptr<Hybrid> levels, indices;
    uint64_t remaining = 0, plain_bit = 0;
    int encoding = 0;
    Stream(ParquetReader &o, const ParquetField &f, const Chunk &c)
        : owner(o), field(f), chunk(c), offset(c.offset)
    {
    }
    size_t memory() const
    {
      return data.capacity() + dictionary_bytes + dictionary.capacity() * sizeof(Cell);
    }
    Cell primitive(Bytes &bytes, uint64_t bit = 0)
    {
      Cell cell;
      cell.is_null = false;
      char buffer[80];
      int64_t n = 0;
      switch (field.type) {
        case 0:
          require(bit / 8 < bytes.size - bytes.pos, "truncated Parquet boolean");
          cell.text = (static_cast<unsigned char>(bytes.data[bytes.pos + bit / 8]) >> (bit % 8)) & 1
                          ? "true"
                          : "false";
          break;
        case 1:
          n = int32_t(bytes.fixed(4));
          if (field.kind == Kind::DATE) {
            require(n >= -719162 && n <= 2932896, "Parquet DATE is outside SQL range");
          }
          cell.text =
              field.kind == Kind::DATE ? temporal_text(n * 86400000000LL, true) : std::to_string(n);
          break;
        case 2:
          n = int64_t(bytes.fixed(8));
          if (field.kind == Kind::DATETIME) {
            if (field.unit == 0) {
              require(n >= INT64_MIN / 1000 && n <= INT64_MAX / 1000, "timestamp overflow");
              n *= 1000;
            } else if (field.unit == 2) {
              n /= 1000;
            }
            cell.text = temporal_text(n, false);
          } else {
            cell.text = std::to_string(n);
          }
          break;
        case 3: {
          uint64_t ns = bytes.fixed(8);
          int64_t days = int32_t(bytes.fixed(4)) - 2440588LL;
          require(days >= -719162 && days <= 2932896, "INT96 date is outside SQL range");
          require(ns < 86400000000000ULL, "invalid INT96 time");
          cell.text = temporal_text(days * 86400000000LL + ns / 1000, false);
          break;
        }
        case 4: {
          uint32_t raw = bytes.fixed(4);
          float v;
          std::memcpy(&v, &raw, 4);
          require(std::isfinite(v), "non-finite Parquet FLOAT");
          snprintf(buffer, sizeof(buffer), "%.9g", double(v));
          cell.text = buffer;
          break;
        }
        case 5: {
          uint64_t raw = bytes.fixed(8);
          double v;
          std::memcpy(&v, &raw, 8);
          require(std::isfinite(v), "non-finite Parquet DOUBLE");
          snprintf(buffer, sizeof(buffer), "%.17g", v);
          cell.text = buffer;
          break;
        }
        case 6: {
          auto size = bytes.fixed(4);
          require(size <= MAX_FIELD, "Parquet field exceeds 1 MiB");
          cell.text = bytes.str(size);
          require(utf8(cell.text), "Parquet VARCHAR is not UTF-8");
          break;
        }
        case 7:
          require(field.length > 0 && field.length <= MAX_FIELD, "invalid fixed byte length");
          cell.text = bytes.str(field.length);
          require(utf8(cell.text), "Parquet fixed VARCHAR is not UTF-8");
          break;
        default:
          require(false, "unsupported Parquet primitive");
      }
      return cell;
    }
    void page()
    {
      values.reset();
      levels.reset();
      indices.reset();
      std::string().swap(data);
      require(offset < chunk.end, "Parquet column has fewer values than row group");
      size_t header_size = std::min<uint64_t>(65536, chunk.end - offset);
      std::string header(header_size, '\0');
      read_at(owner.fd_, offset, header.data(), header.size());
      Compact parser(header);
      auto h = parser.value(12);
      offset += parser.pos;
      int type = h.num(1);
      int64_t compressed = h.num(3), uncompressed = h.num(2);
      require(compressed >= 0 && uncompressed >= 0 && compressed <= int64_t(MAX_PAGE) &&
                  uncompressed <= int64_t(MAX_PAGE) && uint64_t(compressed) <= chunk.end - offset,
              "invalid Parquet page size");
      owner.budget(size_t(compressed) + size_t(uncompressed) + header.size());
      std::string packed(compressed, '\0');
      read_at(owner.fd_, offset, packed.data(), packed.size());
      offset += compressed;
      if (h.has(4)) {
        uint32_t crc = 0xffffffffU;
        for (unsigned char c : packed) {
          crc ^= c;
          for (unsigned j = 0; j < 8; ++j) {
            crc = (crc >> 1) ^ (0xedb88320U & uint32_t(-int32_t(crc & 1)));
          }
        }
        require(~crc == uint32_t(h.num(4)), "Parquet page CRC mismatch");
      }
      auto decompress = [&](const std::string &in, size_t wanted, bool enabled) {
        std::string out;
        if (chunk.codec == 0 || !enabled) {
          out = in;
        } else if (chunk.codec == 1) {
          out = unpack_snappy(in);
        } else {
          throw Failure(OB_NOT_SUPPORTED, "unsupported Parquet compression codec");
        }
        require(out.size() == wanted, "Parquet uncompressed size mismatch");
        return out;
      };
      if (type == 2) {
        require(!dictionary_seen && h.has(7), "invalid Parquet dictionary page");
        dictionary_seen = true;
        data = decompress(packed, uncompressed, true);
        const auto &dh = h.at(7);
        require(dh.num(2) == 0, "unsupported dictionary encoding");
        int64_t count = dh.num(1);
        require(count >= 0 && count <= int64_t(MAX_PAGE / sizeof(Cell)),
                "dictionary count exceeds resource limit");
        Bytes b(data);
        for (int64_t i = 0; i < count; ++i) {
          Cell c = primitive(b, i);
          dictionary_bytes += c.text.size();
          require(dictionary_bytes <= MAX_PAGE, "dictionary exceeds 16 MiB");
          owner.budget(c.text.size() + sizeof(Cell) * 2);
          dictionary.push_back(std::move(c));
        }
        remaining = 0;
        return;
      }
      require(type == 0 || type == 3, "unsupported Parquet page type", OB_NOT_SUPPORTED);
      size_t level_size = 0;
      uint64_t count = 0;
      if (type == 0) {
        require(h.has(5), "missing data page header");
        const auto &dh = h.at(5);
        require(dh.num(3) == 3 && dh.num(4) == 3, "unsupported Parquet level encoding",
                OB_NOT_SUPPORTED);
        count = dh.num(1);
        encoding = dh.num(2);
        data = decompress(packed, uncompressed, true);
        if (field.repetition == 1) {
          require(data.size() >= 4, "missing definition levels");
          level_size = little(data.data(), 4);
          require(level_size <= data.size() - 4, "invalid definition level length");
          levels.reset(new Hybrid(data.data() + 4, level_size, 1));
          level_size += 4;
        }
      } else {
        require(h.has(8), "missing v2 data page header");
        const auto &dh = h.at(8);
        count = dh.num(1);
        require(dh.num(3) == int64_t(count) && dh.num(2) >= 0 && dh.num(2) <= int64_t(count),
                "invalid v2 row counts");
        encoding = dh.num(4);
        int64_t defs = dh.num(5), reps = dh.num(6);
        require(reps == 0 && defs >= 0 && defs <= compressed && defs <= uncompressed,
                "invalid v2 level lengths");
        std::string tail = decompress(packed.substr(defs), uncompressed - defs, dh.opt(7, 1) != 0);
        data = packed.substr(0, defs) + tail;
        level_size = defs;
        if (field.repetition == 1) {
          levels.reset(new Hybrid(data.data(), level_size, 1));
        } else {
          require(defs == 0, "required column has definition levels");
        }
      }
      require(count > 0 && count <= chunk.values - seen, "invalid Parquet data page value count");
      remaining = count;
      values.reset(new Bytes(data.data() + level_size, data.size() - level_size));
      indices.reset();
      plain_bit = 0;
      if (encoding == 2 || encoding == 8) {
        require(dictionary_seen, "dictionary indices without a dictionary");
        unsigned width = values->byte();
        indices.reset(new Hybrid(values->data + values->pos, values->size - values->pos, width));
      } else if (encoding == 3 && field.type == 0) {
        auto size = values->fixed(4);
        require(size <= values->size - values->pos, "invalid boolean RLE length");
        indices.reset(new Hybrid(values->data + values->pos, size, 1));
      } else {
        require(encoding == 0, "unsupported Parquet value encoding", OB_NOT_SUPPORTED);
      }
    }
    Cell next()
    {
      while (!remaining) {
        page();
      }
      --remaining;
      ++seen;
      uint32_t definition = field.repetition == 1 ? levels->next() : 1;
      require(definition <= 1, "invalid flat definition level");
      if (!definition) {
        return Cell{};
      }
      if (indices) {
        auto i = indices->next();
        if (encoding == 3) {
          require(i <= 1, "invalid Parquet boolean");
          return Cell{i ? "true" : "false", false};
        }
        require(i < dictionary.size(), "Parquet dictionary index out of range");
        return dictionary[i];
      }
      auto cell = primitive(*values, plain_bit);
      if (field.type == 0) {
        ++plain_bit;
      }
      return cell;
    }
  };
  void load(const ScanSpec &spec)
  {
    require(spec.identity.size >= 12, "truncated Parquet file");
    std::array<char, 8> tail{};
    std::array<char, 4> magic{};
    read_at(fd_, 0, magic.data(), 4);
    read_at(fd_, spec.identity.size - 8, tail.data(), 8);
    require(
        std::memcmp(magic.data(), "PAR1", 4) == 0 && std::memcmp(tail.data() + 4, "PAR1", 4) == 0,
        "invalid or encrypted Parquet magic");
    uint64_t size = little(tail.data(), 4);
    require(size > 0 && size <= MAX_PAGE && size <= spec.identity.size - 12,
            "Parquet footer exceeds resource limit");
    footer_start_ = spec.identity.size - 8 - size;
    std::string bytes(size, '\0');
    read_at(fd_, footer_start_, bytes.data(), bytes.size());
    Compact parser(bytes);
    auto metadata = parser.value(12);
    require(parser.pos == bytes.size(), "trailing Parquet footer bytes");
    require(metadata.num(3) >= 0, "negative Parquet row count");
    rows_ = metadata.num(3);
    const auto &schema = metadata.at(2).list;
    require(schema.size() > 1 && schema.size() <= MAX_COLUMNS + 1 &&
                schema[0].num(5) == int64_t(schema.size() - 1),
            "only flat Parquet schemas are supported", OB_NOT_SUPPORTED);
    for (size_t i = 1; i < schema.size(); ++i) {
      const auto &node = schema[i];
      require(node.has(1) && !node.has(5) && node.num(3) <= 1 && node.num(3) >= 0,
              "nested/repeated Parquet fields are not supported", OB_NOT_SUPPORTED);
      ParquetField f;
      f.type = node.num(1);
      f.repetition = node.num(3);
      f.length = node.opt(2, 0);
      f.converted = node.opt(6, -1);
      f.name = node.at(4).text;
      if (f.type == 0) {
        f.kind = Kind::BOOLEAN;
      } else if (f.type == 1 || f.type == 2) {
        f.kind = Kind::BIGINT;
      } else if (f.type == 3) {
        f.kind = Kind::DATETIME;
      } else if (f.type == 4 || f.type == 5) {
        f.kind = Kind::DOUBLE;
      } else if (f.type == 6 || f.type == 7) {
        f.kind = Kind::VARCHAR;
      } else {
        throw Failure(OB_NOT_SUPPORTED, "unsupported Parquet physical type");
      }
      if (f.converted == 6) {
        require(f.type == 1, "invalid DATE physical type");
        f.kind = Kind::DATE;
      } else if (f.converted == 9 || f.converted == 10) {
        require(f.type == 2, "invalid TIMESTAMP physical type");
        f.kind = Kind::DATETIME;
        f.unit = f.converted == 9 ? 0 : 1;
      } else {
        require(f.converted == -1 || f.converted == 0 || (f.converted >= 15 && f.converted <= 18),
                "unsupported Parquet logical type", OB_NOT_SUPPORTED);
      }
      if (node.has(10)) {
        const auto &logical = node.at(10);
        if (logical.has(6)) {
          require(f.type == 1, "invalid logical DATE");
          f.kind = Kind::DATE;
        } else if (logical.has(8)) {
          require(f.type == 2, "invalid logical TIMESTAMP");
          f.kind = Kind::DATETIME;
          const auto &unit = logical.at(8).at(2);
          f.unit = unit.has(1) ? 0 : unit.has(2) ? 1 : unit.has(3) ? 2 : -1;
          require(f.unit >= 0, "unsupported timestamp unit");
        } else if (logical.has(11)) {
          f.kind = Kind::NIL;
        } else {
          require(logical.has(1) || logical.has(10), "unsupported Parquet logical annotation",
                  OB_NOT_SUPPORTED);
          if (logical.has(10)) {
            require(logical.at(10).num(2) != 0, "unsigned Parquet integers are not supported",
                    OB_NOT_SUPPORTED);
          }
        }
      }
      fields_.push_back(f);
      columns_.push_back(
          {f.name, f.kind, f.kind == Kind::VARCHAR ? uint32_t(MAX_FIELD) : uint32_t(0),
           f.repetition == 1, static_cast<uint8_t>(f.kind == Kind::DATETIME ? 6 : 0)});
    }
    validate_columns(columns_);
    uint64_t total = 0;
    for (const auto &rg : metadata.at(4).list) {
      Group g;
      require(rg.num(3) >= 0, "negative Parquet row group size");
      g.rows = rg.num(3);
      require(g.rows <= rows_ - total, "Parquet row group count exceeds footer rows");
      total += g.rows;
      const auto &chunks = rg.at(1).list;
      require(chunks.size() == fields_.size(), "Parquet chunk count differs from schema");
      for (size_t i = 0; i < chunks.size(); ++i) {
        const auto &c = chunks[i];
        require(!c.has(1), "external Parquet column files are not supported",
                OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
        const auto &m = c.at(3);
        require(m.num(1) == fields_[i].type && m.at(3).list.size() == 1 &&
                    m.at(3).list[0].text == fields_[i].name,
                "Parquet column schema mismatch");
        int64_t start = m.opt(11, m.num(9)), length = m.num(7);
        require(start >= 4 && length >= 0 && uint64_t(start) < footer_start_ &&
                    uint64_t(length) <= footer_start_ - start,
                "Parquet chunk points outside data section");
        require(m.num(5) == int64_t(g.rows), "flat Parquet column row count mismatch");
        g.chunks.push_back({uint64_t(start), uint64_t(start + length), g.rows, int(m.num(4))});
      }
      groups_.push_back(std::move(g));
    }
    require(total == rows_, "Parquet row groups do not match footer row count");
  }
  void budget(size_t additional) const
  {
    size_t used = 0;
    for (const auto &s : streams_) {
      used += s->memory();
    }
    require(used <= MAX_WORKING_SET && additional <= MAX_WORKING_SET - used,
            "Parquet projected pages exceed 64 MiB working set");
  }
  int fd_;
  uint64_t footer_start_ = 0, rows_ = 0, row_ = 0;
  size_t group_ = 0;
  std::vector<ParquetField> fields_;
  std::vector<Column> columns_;
  std::vector<Group> groups_;
  std::vector<std::unique_ptr<Stream>> streams_;
};
}  // namespace
int snappy_decode(const std::string &input, std::string &output, std::string &error)
{
  return protect(error, [&] { output = unpack_snappy(input); });
}
