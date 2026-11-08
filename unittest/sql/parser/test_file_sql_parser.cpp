/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <gtest/gtest.h>

#include "common/sql_mode/ob_sql_mode.h"
#include "sql/parser/ob_parser.h"
using namespace oceanbase::common;
using namespace oceanbase::sql;
namespace
{
int file_nodes(const ParseNode *node, ObItemType type)
{
  if (!node) {
    return 0;
  }
  int n = node->type_ == type;
  for (int i = 0; i < node->num_child_; ++i) {
    n += file_nodes(node->children_[i], type);
  }
  return n;
}
}  // namespace
TEST(FileSqlParser, readers_aliases_named_arguments_and_native_joins)
{
  const char *sql[] = {
      "SELECT * FROM read_csv('/tmp/x.csv',header=true,delim=';',sample_size=-1) AS c",
      "SELECT x.a FROM read_json('/tmp/x.jsonl') x LEFT JOIN read_parquet('/tmp/y.parquet') y ON "
      "x.id=y.id",
      "SELECT * FROM read_ndjson('/tmp/x',sample_size => -1)",
      "SELECT * FROM read_csv(_utf8mb4'/tmp/x.csv',null='NULL',quote => '\"')",
      "SELECT file FROM glob('/tmp/*.csv')"};
  for (auto text : sql) {
    ObArenaAllocator allocator(ObModIds::TEST);
    ObParser parser(allocator, DEFAULT_MYSQL_MODE);
    ParseResult result;
    ASSERT_EQ(OB_SUCCESS, parser.parse(text, result)) << text;
    EXPECT_GE(file_nodes(result.result_tree_, T_FILE_SQL_TABLE), 1);
  }
}
TEST(FileSqlParser, reader_requires_a_path_followed_by_named_options)
{
  const char *sql[] = {
      "SELECT * FROM read_csv('/tmp/x.csv', 'xml')",
      "SELECT * FROM read_csv('/tmp/x.csv', header=true, false)",
      "SELECT * FROM read_json('/tmp/x.jsonl', -1)",
      "SELECT * FROM read_parquet(?)",
      "SELECT * FROM glob()"};
  for (auto text : sql) {
    ObArenaAllocator allocator(ObModIds::TEST);
    ObParser parser(allocator, DEFAULT_MYSQL_MODE);
    ParseResult result;
    EXPECT_EQ(OB_ERR_PARSE_SQL, parser.parse(text, result, STD_MODE, false, true)) << text;
  }
}
TEST(FileSqlParser, describe_copy_and_ordinary_names)
{
  const char *sql[] = {
      "DESCRIBE SELECT * FROM read_csv('/tmp/x')",
      "COPY docs TO '/tmp/out.csv' (FORMAT CSV,HEADER true,DELIMITER ';',QUOTE '\"',ESCAPE "
      "'\"',NULL 'NULL')",
      "COPY (SELECT id,COUNT(*) AS n FROM read_csv('/tmp/x') GROUP BY id) TO '/tmp/out' (HEADER)",
      "CREATE TABLE read_csv(glob INT,read_json VARCHAR(4))",
      "EXPLAIN SELECT * FROM read_csv('/tmp/x')"};
  for (auto text : sql) {
    ObArenaAllocator allocator(ObModIds::TEST);
    ObParser parser(allocator, DEFAULT_MYSQL_MODE);
    ParseResult result;
    ASSERT_EQ(OB_SUCCESS, parser.parse(text, result)) << text;
  }
  ObArenaAllocator allocator(ObModIds::TEST);
  ObParser parser(allocator, DEFAULT_MYSQL_MODE);
  ParseResult bad;
  EXPECT_NE(OB_SUCCESS, parser.parse("COPY (SELECT 1) TO", bad, STD_MODE, false, true));
}
