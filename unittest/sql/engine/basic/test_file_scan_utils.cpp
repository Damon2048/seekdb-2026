/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <gtest/gtest.h>
#include <sys/stat.h>
#include <unistd.h>

#include <fstream>
#include <limits>

#include "sql/engine/basic/file_sql/file_scan_utils.h"
using namespace oceanbase::common;
using namespace oceanbase::sql::file_sql;
namespace
{
struct FileSqlFixture {
  std::string directory, error;
  std::vector<std::string> files;
  FileSqlFixture()
  {
    char name[] = "/tmp/seekdb-file-sql-XXXXXX";
    char *p = mkdtemp(name);
    if (p) {
      directory = p;
    }
  }
  ~FileSqlFixture()
  {
    for (const auto &name : files) {
      unlink(name.c_str());
    }
    if (!directory.empty()) {
      rmdir(directory.c_str());
    }
  }
  std::string write(const std::string &name, const std::string &bytes)
  {
    auto path = directory + "/" + name;
    std::ofstream file(path, std::ios::binary);
    file.write(bytes.data(), bytes.size());
    file.close();
    files.push_back(path);
    return path;
  }
  ScanSpec schema(const std::string &path, Format format = Format::CSV)
  {
    ScanSpec spec;
    spec.path = path;
    spec.format = format;
    int ret = infer(spec, directory, error);
    EXPECT_EQ(OB_SUCCESS, ret) << error;
    return spec;
  }
};
}  // namespace
TEST(FileScanUtils, csv_full_inference_quotes_utf8_nulls_crlf_and_rescan)
{
  FileSqlFixture f;
  auto path =
      f.write("data.csv",
              "id,text,amount,flag,date,dt,empty\r\n1,\"雪,\"\"quote\"\"\nnext\",1.5,true,2024-02-"
              "29,2024-02-29 12:34:56,\r\n2,\"\",2,false,2024-03-01,2024-03-01T00:00:00,\r\n");
  auto spec = f.schema(path);
  ASSERT_EQ(7, spec.columns.size());
  EXPECT_EQ(Kind::BIGINT, spec.columns[0].kind);
  EXPECT_EQ(Kind::DOUBLE, spec.columns[2].kind);
  EXPECT_EQ(Kind::BOOLEAN, spec.columns[3].kind);
  EXPECT_EQ(Kind::DATE, spec.columns[4].kind);
  EXPECT_EQ(Kind::DATETIME, spec.columns[5].kind);
  EXPECT_EQ(Kind::NIL, spec.columns[6].kind);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0, 1, 6}));
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("雪,\"quote\"\nnext", row[1].text);
  EXPECT_TRUE(row[2].is_null);
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_FALSE(row[1].is_null);
  EXPECT_TRUE(row[1].text.empty());
  EXPECT_EQ(OB_ITER_END, reader.next(row));
  ASSERT_EQ(OB_SUCCESS, reader.rewind());
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("1", row[0].text);
  auto encoded = spec.encode();
  ScanSpec restored;
  ASSERT_EQ(OB_SUCCESS, ScanSpec::decode(encoded.data(), encoded.size(), restored, f.error));
  EXPECT_TRUE(restored.identity == spec.identity);
  EXPECT_EQ(spec.columns[1].name, restored.columns[1].name);
}
TEST(FileScanUtils, full_file_numeric_boundaries_and_temporal_validation)
{
  FileSqlFixture f;
  std::string csv = "a,b,c,d\n";
  for (int i = 0; i < 10000; ++i) {
    csv += "1,1,2024-02-29,\n";
  }
  csv += "9223372036854775807,9223372036854775808,2023-02-29,tail\n";
  auto spec = f.schema(f.write("wide.csv", csv));
  EXPECT_EQ(Kind::BIGINT, spec.columns[0].kind);
  EXPECT_EQ(Kind::VARCHAR, spec.columns[1].kind);
  EXPECT_EQ(Kind::VARCHAR, spec.columns[2].kind);
  EXPECT_EQ(Kind::VARCHAR, spec.columns[3].kind);
  EXPECT_EQ(Kind::VARCHAR, classify("NaN"));
  EXPECT_EQ(Kind::VARCHAR, classify("1e9999"));
  EXPECT_EQ(Kind::VARCHAR, classify("0x10"));
  EXPECT_EQ(Kind::BIGINT, classify("-9223372036854775808"));
  EXPECT_EQ(Kind::DOUBLE, widen(Kind::BIGINT, Kind::DOUBLE));
  EXPECT_EQ(Kind::DATETIME, widen(Kind::DATE, Kind::DATETIME));
}

TEST(FileScanUtils, csv_duplicate_headers_keep_column_positions_on_rescan)
{
  FileSqlFixture f;
  const auto spec = f.schema(f.write("duplicates.csv",
      "ID,id,id__2,id\n1,one,true,1.25\n2,two,false,2.5\n"));
  ASSERT_EQ(4, spec.columns.size());
  EXPECT_EQ(2, spec.rows);
  EXPECT_EQ("ID", spec.columns[0].name);
  EXPECT_EQ("id__3", spec.columns[1].name);
  EXPECT_EQ("id__2", spec.columns[2].name);
  EXPECT_EQ("id__4", spec.columns[3].name);
  EXPECT_EQ(Kind::BIGINT, spec.columns[0].kind);
  EXPECT_EQ(Kind::VARCHAR, spec.columns[1].kind);
  EXPECT_EQ(Kind::BOOLEAN, spec.columns[2].kind);
  EXPECT_EQ(Kind::DOUBLE, spec.columns[3].kind);

  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {3, 1})) << reader.error();
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  ASSERT_EQ(2, row.size());
  EXPECT_EQ("1.25", row[0].text);
  EXPECT_EQ("one", row[1].text);
  ASSERT_EQ(OB_SUCCESS, reader.rewind()) << reader.error();
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("one", row[1].text);
}

TEST(FileScanUtils, csv_duplicate_header_suffix_preserves_utf8_at_name_limit)
{
  FileSqlFixture f;
  const std::string prefix(253, 'x');
  const auto name = prefix + "雪";
  const auto spec = f.schema(f.write("long-name.csv", name + "," + name + "\n1,2\n"));
  ASSERT_EQ(2, spec.columns.size());
  EXPECT_EQ(name, spec.columns[0].name);
  EXPECT_EQ(prefix + "__2", spec.columns[1].name);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {1})) << reader.error();
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  ASSERT_EQ(1, row.size());
  EXPECT_EQ("2", row[0].text);
}

TEST(FileScanUtils, jsonl_union_missing_fields_conflicts_and_rejected_nesting)
{
  FileSqlFixture f;
  auto spec =
      f.schema(f.write("data.jsonl",
                       "{\"id\":1,\"word\":\"雪\",\"mixed\":2}\n{\"id\":2,\"extra\":true,\"mixed\":"
                       "\"text\"}\n{\"id\":3,\"word\":null,\"dt\":\"2024-01-01\"}\n"),
               Format::JSONL);
  ASSERT_EQ(5, spec.columns.size());
  size_t word = 0, extra = 0, mixed = 0;
  for (size_t i = 0; i < spec.columns.size(); ++i) {
    if (spec.columns[i].name == "word") {
      word = i;
    }
    if (spec.columns[i].name == "extra") {
      extra = i;
    }
    if (spec.columns[i].name == "mixed") {
      mixed = i;
    }
  }
  EXPECT_EQ(Kind::VARCHAR, spec.columns[mixed].kind);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {word, extra}));
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("雪", row[0].text);
  EXPECT_TRUE(row[1].is_null);
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_TRUE(row[0].is_null);
  EXPECT_EQ("true", row[1].text);
  for (const char *bad : {"{\"x\":[1]}\n", "{\"x\":{\"y\":1}}\n", "[1,2]\n", "{bad}\n"}) {
    ScanSpec s;
    s.format = Format::JSONL;
    s.path = f.write("bad.jsonl", bad);
    EXPECT_NE(OB_SUCCESS, infer(s, f.directory, f.error));
    EXPECT_NE(std::string::npos, f.error.find("record"));
  }
}
TEST(FileScanUtils, malformed_rows_and_file_changes_are_errors)
{
  FileSqlFixture f;
  for (const char *bad :
       {"a,b\n1\n", "a,b\n1,2,3\n", "a\n\"unfinished", "a\n\"ok\"tail\n", "a\n\xff\n"}) {
    ScanSpec s;
    s.path = f.write("bad.csv", bad);
    EXPECT_NE(OB_SUCCESS, infer(s, f.directory, f.error));
  }
  auto spec = f.schema(f.write("change.csv", "a\n1\n"));
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0}));
  std::ofstream append(spec.path, std::ios::app);
  append << "2\n";
  append.close();
  std::vector<Cell> row;
  EXPECT_NE(OB_SUCCESS, reader.next(row));
  EXPECT_NE(OB_SUCCESS, reader.rewind());
  EXPECT_NE(OB_SUCCESS, verify(spec, f.directory, f.error));
  auto replacement = f.schema(f.write("replace.csv", "a\n1\n"));
  auto temp = f.write("temp.csv", "a\n9\n");
  ASSERT_EQ(0, rename(temp.c_str(), replacement.path.c_str()));
  EXPECT_NE(OB_SUCCESS, verify(replacement, f.directory, f.error));
}
TEST(FileScanUtils, secure_paths_glob_and_export_atomicity)
{
  FileSqlFixture f, outside;
  auto source = f.write("input.csv", "a,b\n1,雪\n");
  auto external = outside.write("secret.csv", "secret\n99\n");
  auto link = f.directory + "/escape.csv";
  f.files.push_back(link);
  ASSERT_EQ(0, symlink(external.c_str(), link.c_str()));
  ScanSpec denied;
  denied.path = link;
  EXPECT_NE(OB_SUCCESS, infer(denied, f.directory, f.error));
  denied.path = source;
  EXPECT_NE(OB_SUCCESS, infer(denied, "", f.error));
  std::vector<std::string> paths;
  ASSERT_EQ(OB_SUCCESS, discover(f.directory + "/*.csv", f.directory, paths, f.error));
  ASSERT_EQ(1, paths.size());
  EXPECT_EQ(source, paths[0]);
  EXPECT_NE(OB_SUCCESS, discover(f.directory + "/../*", f.directory, paths, f.error));
  auto spec = f.schema(source);
  spec.format = Format::COPY;
  spec.path = f.directory + "/export.csv";
  spec.options.null_text = "NULL";
  spec.options.delimiter = ';';
  f.files.push_back(spec.path);
  {
    CsvWriter aborted;
    ASSERT_EQ(OB_SUCCESS, aborted.open(spec, f.directory));
    ASSERT_EQ(OB_SUCCESS, aborted.row({{"NULL", false}, {"", true}}));
  }
  EXPECT_NE(0, access(spec.path.c_str(), F_OK));
  {
    CsvWriter writer;
    ASSERT_EQ(OB_SUCCESS, writer.open(spec, f.directory));
    ASSERT_EQ(OB_SUCCESS, writer.row({{"NULL", false}, {"snow;\"\n雪", false}}));
    ASSERT_EQ(OB_SUCCESS, writer.row({{"", true}, {"", false}}));
    ASSERT_EQ(OB_SUCCESS, writer.finish(f.directory));
  }
  CsvWriter existing;
  EXPECT_EQ(OB_FILE_ALREADY_EXIST, existing.open(spec, f.directory));
  ScanSpec imported;
  imported.path = spec.path;
  imported.options = spec.options;
  ASSERT_EQ(OB_SUCCESS, infer(imported, f.directory, f.error));
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(imported, f.directory, {0, 1}));
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("NULL", row[0].text);
  EXPECT_FALSE(row[0].is_null);
  EXPECT_EQ("snow;\"\n雪", row[1].text);
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_TRUE(row[0].is_null);
  EXPECT_FALSE(row[1].is_null);
}
TEST(FileScanUtils, snappy_literals_copies_and_malformed_inputs)
{
  std::string out, error;
  std::string literal;
  literal.push_back(5);
  literal.push_back(16);
  literal += "hello";
  ASSERT_EQ(OB_SUCCESS, snappy_decode(literal, out, error));
  EXPECT_EQ("hello", out);
  std::string copy;
  copy.push_back(8);
  copy.push_back(0);
  copy.push_back('a');
  copy.push_back(26);
  copy.push_back(1);
  copy.push_back(0);
  ASSERT_EQ(OB_SUCCESS, snappy_decode(copy, out, error));
  EXPECT_EQ("aaaaaaaa", out);
  for (auto bad :
       {std::string("\xff", 1), std::string("\x05\x02\x00\x00", 4), literal.substr(0, 3)}) {
    EXPECT_NE(OB_SUCCESS, snappy_decode(bad, out, error));
  }
}
namespace
{
std::string parquet_fixture(const char *name)
{
  for (const char *prefix : {"tools/deploy/mysql_test/test_suite/file_sql/data/",
                             "../tools/deploy/mysql_test/test_suite/file_sql/data/",
                             "../../tools/deploy/mysql_test/test_suite/file_sql/data/",
                             "../../../tools/deploy/mysql_test/test_suite/file_sql/data/"}) {
    std::string path = std::string(prefix) + name;
    std::ifstream in(path, std::ios::binary);
    if (in) {
      return std::string(std::istreambuf_iterator<char>(in), {});
    }
  }
  ADD_FAILURE() << "cannot locate Parquet fixture " << name;
  return {};
}
}  // namespace
TEST(FileScanUtils, independently_encoded_parquet_plain_dictionary_snappy_v2_and_nulls)
{
  for (auto name : {"plain.parquet", "snappy.parquet", "v2.parquet"}) {
    FileSqlFixture f;
    auto spec = f.schema(f.write(name, parquet_fixture(name)), Format::PARQUET);
    ASSERT_EQ(7, spec.columns.size()) << f.error;
    EXPECT_EQ(4, spec.rows);
    EXPECT_EQ(Kind::DATE, spec.columns[4].kind);
    EXPECT_EQ(Kind::DATETIME, spec.columns[5].kind);
    FileReader reader;
    ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0, 1, 2, 3, 4, 5, 6})) << reader.error();
    std::vector<Cell> row;
    ASSERT_EQ(OB_SUCCESS, reader.next(row)) << reader.error();
    EXPECT_EQ("1", row[0].text);
    EXPECT_EQ("one", row[1].text);
    EXPECT_EQ("2024-02-29", row[4].text);
    EXPECT_EQ("2024-02-29 12:34:56.000000", row[5].text);
    EXPECT_TRUE(row[6].is_null);
    ASSERT_EQ(OB_SUCCESS, reader.next(row)) << reader.error();
    EXPECT_TRUE(row[2].is_null);
    EXPECT_TRUE(row[4].is_null);
    ASSERT_EQ(OB_SUCCESS, reader.next(row)) << reader.error();
    EXPECT_TRUE(row[1].is_null);
    EXPECT_EQ("1969-12-31", row[4].text);
    ASSERT_EQ(OB_SUCCESS, reader.next(row)) << reader.error();
    EXPECT_EQ("5", row[0].text);
    EXPECT_EQ(OB_ITER_END, reader.next(row));
    ASSERT_EQ(OB_SUCCESS, reader.rewind());
    ASSERT_EQ(OB_SUCCESS, reader.next(row));
    EXPECT_EQ("1", row[0].text);
  }
}
TEST(FileScanUtils, parquet_many_pages_row_groups_and_projection)
{
  FileSqlFixture f;
  auto spec = f.schema(f.write("pages.parquet", parquet_fixture("pages.parquet")), Format::PARQUET);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0, 2}));
  std::vector<Cell> row;
  int64_t count = 0, sum = 0;
  int ret = OB_SUCCESS;
  while ((ret = reader.next(row)) == OB_SUCCESS) {
    EXPECT_EQ(std::to_string(count), row[0].text);
    sum += count++;
  }
  EXPECT_EQ(OB_ITER_END, ret) << reader.error();
  EXPECT_EQ(5000, count);
  EXPECT_EQ(12497500, sum);
  auto pruned =
      f.schema(f.write("prune.parquet", parquet_fixture("pruning.parquet")), Format::PARQUET);
  FileReader id;
  ASSERT_EQ(OB_SUCCESS, id.open(pruned, f.directory, {0}));
  for (int i = 1; i <= 3; ++i) {
    ASSERT_EQ(OB_SUCCESS, id.next(row)) << id.error();
    EXPECT_EQ(std::to_string(i), row[0].text);
  }
  EXPECT_EQ(OB_ITER_END, id.next(row));
  FileReader unsupported;
  ASSERT_EQ(OB_SUCCESS, unsupported.open(pruned, f.directory, {1}));
  EXPECT_NE(OB_SUCCESS, unsupported.next(row));
}
TEST(FileScanUtils, parquet_corruption_and_bounded_descriptors)
{
  FileSqlFixture f;
  auto bytes = parquet_fixture("snappy.parquet");
  ASSERT_GT(bytes.size(), 20);
  bytes[12] ^= 1;
  auto spec = f.schema(f.write("corrupt.parquet", bytes), Format::PARQUET);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0}));
  std::vector<Cell> row;
  EXPECT_NE(OB_SUCCESS, reader.next(row));
  ScanSpec truncated;
  truncated.format = Format::PARQUET;
  truncated.path = f.write("truncated.parquet", "PAR1\xff\xff\xff\x7fPAR1");
  EXPECT_NE(OB_SUCCESS, infer(truncated, f.directory, f.error));
  ScanSpec decoded;
  std::string error;
  EXPECT_NE(OB_SUCCESS, ScanSpec::decode("bad", 3, decoded, error));
}

TEST(FileScanUtils, dates_before_epoch_remain_signed)
{
  std::string error; ObObj object;
  ASSERT_EQ(OB_SUCCESS,to_object(Cell{"1969-12-31",false},Kind::DATE,object,error));
  EXPECT_EQ(-1,object.get_date());
  ASSERT_EQ(OB_SUCCESS,to_object(Cell{"1969-12-31 23:59:59.000000",false},Kind::DATETIME,object,error));
  EXPECT_EQ(-1000000,object.get_datetime());
  ASSERT_EQ(OB_SUCCESS,to_object(Cell{"0001-01-01",false},Kind::DATE,object,error));
  EXPECT_EQ(-719162,object.get_date());
}

TEST(FileScanUtils, numeric_lexemes_and_subnormals_preserve_values)
{
  for (const char *text : {"+-1", "++1", "--1", "-+1", "+", "-", "1e9999", "1e-9999"}) {
    EXPECT_EQ(Kind::VARCHAR, classify(text)) << text;
  }
  EXPECT_EQ(Kind::BIGINT, classify("+9223372036854775807"));
  for (const char *text : {"4.9406564584124654e-324", "-4.9406564584124654e-324"}) {
    EXPECT_EQ(Kind::DOUBLE, classify(text));
    std::string error;
    ObObj value;
    ASSERT_EQ(OB_SUCCESS, to_object(Cell{text, false}, Kind::DOUBLE, value, error)) << error;
    EXPECT_EQ(text[0] == '-' ? -std::numeric_limits<double>::denorm_min()
                            : std::numeric_limits<double>::denorm_min(), value.get_double());
  }
  FileSqlFixture f;
  auto spec = f.schema(f.write("lexemes.csv", "value\n1\n+-1\n"));
  ASSERT_EQ(Kind::VARCHAR, spec.columns[0].kind);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0}));
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("+-1", row[0].text);
}

TEST(FileScanUtils, jsonl_blank_lines_do_not_accumulate_into_a_record)
{
  FileSqlFixture f;
  std::string text;
  const std::string blank = std::string(1024, ' ') + "\r\n";
  for (size_t i = 0; i <= MAX_RECORD / 1024; ++i) { text += blank; }
  text += "{\"id\":7}\n\t\r\n{\"id\":8}\n";
  auto spec = f.schema(f.write("blank.jsonl", text), Format::JSONL);
  ASSERT_EQ(2, spec.rows);
  FileReader reader;
  ASSERT_EQ(OB_SUCCESS, reader.open(spec, f.directory, {0}));
  std::vector<Cell> row;
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("7", row[0].text);
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("8", row[0].text);
  EXPECT_EQ(OB_ITER_END, reader.next(row));
  ASSERT_EQ(OB_SUCCESS, reader.rewind());
  ASSERT_EQ(OB_SUCCESS, reader.next(row));
  EXPECT_EQ("7", row[0].text);
}

TEST(FileScanUtils, export_does_not_replace_a_target_created_during_query)
{
  FileSqlFixture f;
  auto spec = f.schema(f.write("input.csv", "id\n1\n"));
  spec.format = Format::COPY;
  spec.path = f.directory + "/output.csv";
  {
    CsvWriter writer;
    ASSERT_EQ(OB_SUCCESS, writer.open(spec, f.directory));
    ASSERT_EQ(OB_SUCCESS, writer.row({{"1", false}}));
    EXPECT_EQ(OB_INVALID_ARGUMENT, writer.open(spec, f.directory));
    f.write("output.csv", "existing data\n");
    EXPECT_EQ(OB_FILE_ALREADY_EXIST, writer.finish(f.directory));
  }
  std::ifstream output(spec.path);
  std::string line;
  ASSERT_TRUE(std::getline(output, line));
  EXPECT_EQ("existing data", line);
  std::vector<std::string> temps;
  ASSERT_EQ(OB_SUCCESS, discover(f.directory + "/.seekdb-copy-*", f.directory, temps, f.error));
  EXPECT_TRUE(temps.empty());
}

TEST(FileScanUtils, csv_record_limit_counts_escaped_bytes)
{
  FileSqlFixture f;
  // Each field decodes to less than 1 MiB, but the escaped row on disk
  // exceeds 8 MiB. Count both bytes of each doubled quote.
  const std::string field = "\"" + std::string(2 * (MAX_FIELD - 1), '"') + "\"";
  std::string csv = "a,b,c,d,e\n" + field;
  for (int i = 0; i < 4; ++i) {
    csv += "," + field;
  }
  ScanSpec spec;
  spec.path = f.write("oversized.csv", csv + "\n");
  EXPECT_EQ(OB_INVALID_DATA, infer(spec, f.directory, f.error));
  EXPECT_NE(std::string::npos, f.error.find("CSV record exceeds 8 MiB")) << f.error;
}

TEST(FileScanUtils, export_preserves_bom_in_first_header)
{
  FileSqlFixture f;
  ScanSpec spec;
  spec.path = f.directory + "/bom.csv";
  f.files.push_back(spec.path);
  const std::string name = "\xef\xbb\xbf" "name";
  spec.columns = {{name, Kind::VARCHAR, 16}};
  CsvWriter writer;
  ASSERT_EQ(OB_SUCCESS, writer.open(spec, f.directory));
  ASSERT_EQ(OB_SUCCESS, writer.row({{"value", false}}));
  ASSERT_EQ(OB_SUCCESS, writer.finish(f.directory));
  const auto imported = f.schema(spec.path);
  ASSERT_EQ(1, imported.columns.size());
  EXPECT_EQ(name, imported.columns[0].name);
}

TEST(FileScanUtils, export_rechecks_destination_before_publishing)
{
  FileSqlFixture f, outside;
  ScanSpec spec;
  spec.path = f.directory + "/output.csv";
  spec.columns = {{"id", Kind::BIGINT, 0}};
  {
    CsvWriter writer;
    ASSERT_EQ(OB_SUCCESS, writer.open(spec, f.directory));
    ASSERT_EQ(OB_SUCCESS, writer.row({{"1", false}}));
    EXPECT_EQ(OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS, writer.finish(outside.directory));
  }
  EXPECT_NE(0, access(spec.path.c_str(), F_OK));

  const auto moved = outside.directory + "/moved";
  {
    CsvWriter writer;
    ASSERT_EQ(OB_SUCCESS, writer.open(spec, f.directory));
    ASSERT_EQ(OB_SUCCESS, writer.row({{"1", false}}));
    ASSERT_EQ(0, rename(f.directory.c_str(), moved.c_str()));
    ASSERT_EQ(0, mkdir(f.directory.c_str(), 0700));
    EXPECT_EQ(OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS, writer.finish(f.directory));
  }
  EXPECT_NE(0, access(spec.path.c_str(), F_OK));
  EXPECT_EQ(0, rmdir(moved.c_str()));
}
