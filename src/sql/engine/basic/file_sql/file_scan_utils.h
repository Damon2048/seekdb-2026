/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

#include "common/object/ob_object.h"
#include "share/ob_errno.h"

namespace oceanbase
{
namespace sql
{
namespace file_sql
{
constexpr size_t MAX_FIELD = 1024 * 1024;
constexpr size_t MAX_RECORD = 8 * MAX_FIELD;
constexpr size_t MAX_COLUMNS = 1024;
constexpr size_t MAX_PAGE = 16 * MAX_FIELD;
constexpr size_t MAX_WORKING_SET = 64 * MAX_FIELD;
enum class Format : uint8_t { CSV, JSONL, PARQUET, GLOB, COPY };
enum class Kind : uint8_t { NIL, BIGINT, DOUBLE, BOOLEAN, VARCHAR, DATE, DATETIME };
struct Column {
  std::string name;
  Kind kind = Kind::NIL;
  uint32_t length = 0;
  bool nullable = false;
  uint8_t scale = 0;
};
struct Cell {
  std::string text;
  bool is_null = true;
  Kind inferred_kind = Kind::NIL;
};
struct Options {
  bool header = true;
  char delimiter = ',';
  char quote = '"';
  char escape = '"';
  std::string null_text;
  bool operator==(const Options &o) const;
};
struct Identity {
  uint64_t device = 0, inode = 0, size = 0;
  int64_t mtime_sec = 0, mtime_ns = 0, ctime_sec = 0, ctime_ns = 0;
  bool operator==(const Identity &o) const;
};
struct ScanSpec {
  Format format = Format::CSV;
  std::string path;
  Identity identity;
  Options options;
  std::vector<Column> columns;
  uint64_t rows = 0;
  std::string encode() const;
  static int decode(const char *data, size_t size, ScanSpec &spec, std::string &error);
};
Kind classify(const std::string &value);
Kind widen(Kind a, Kind b);
common::ObObjType object_type(Kind kind);
const char *type_name(Kind kind);
int to_object(const Cell &cell, Kind kind, common::ObObj &object, std::string &error);
int infer(ScanSpec &spec, const std::string &secure_root, std::string &error,
          const std::function<int()> &cancel = {});
int verify(const ScanSpec &spec, const std::string &secure_root, std::string &error);
int discover(const std::string &pattern, const std::string &secure_root,
             std::vector<std::string> &files, std::string &error);
int snappy_decode(const std::string &input, std::string &output, std::string &error);

// Keeps only the current record, and for Parquet one page/dictionary per projected column.
class FileReader
{
 public:
  FileReader();
  ~FileReader();
  int open(const ScanSpec &spec, const std::string &secure_root,
           const std::vector<size_t> &projection);
  int next(std::vector<Cell> &row);
  int rewind();
  int validate();
  const std::string &error() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
  FileReader(const FileReader &) = delete;
  FileReader &operator=(const FileReader &) = delete;
  friend int infer(ScanSpec &, const std::string &, std::string &, const std::function<int()> &);
};

class CsvWriter
{
 public:
  CsvWriter();
  ~CsvWriter();
  int open(const ScanSpec &spec, const std::string &secure_root);
  int row(const std::vector<Cell> &cells);
  int finish(const std::string &secure_root);
  const std::string &error() const;

 private:
  struct Impl;
  std::unique_ptr<Impl> impl_;
};
}  // namespace file_sql
}  // namespace sql
}  // namespace oceanbase
