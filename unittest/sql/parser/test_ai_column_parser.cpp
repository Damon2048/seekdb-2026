/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <gtest/gtest.h>
#include "sql/parser/ob_parser.h"
#include "common/sql_mode/ob_sql_mode.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;
namespace {
int count_nodes(const ParseNode *node, ObItemType type)
{
  if (node == nullptr) { return 0; }
  int count = node->type_ == type ? 1 : 0;
  for (int i = 0; i < node->num_child_; ++i) { count += count_nodes(node->children_[i], type); }
  return count;
}
}

TEST(AiColumnParser, create_add_modify_and_show)
{
  const char *statements[] = {
    "CREATE TABLE docs(id BIGINT PRIMARY KEY, body TEXT, tags JSON AI COLUMN(AI_COMPLETE('m',body)) WITH(sync_mode='async',max_retries=2), emb VECTOR(4) AI COLUMN(AI_EMBED('e',body)))",
    "ALTER TABLE docs ADD COLUMN tags JSON AI COLUMN(AI_COMPLETE('m',CONCAT('雪',body))) WITH(max_retries=0)",
    "ALTER TABLE docs MODIFY COLUMN tags JSON AI COLUMN(AI_COMPLETE('m',body)) WITH(sync_mode='ASYNC')",
    "SHOW AI COLUMNS FROM docs",
    "ALTER TABLE docs RETRY AI COLUMN tags WHERE status='FAILED' AND `status`='business'",
  };
  const ObItemType types[] = {T_CREATE_TABLE,T_ALTER_TABLE,T_ALTER_TABLE,T_SHOW_AI_COLUMNS,T_RETRY_AI_COLUMN};
  for (int i = 0; i < 5; ++i) {
    ObArenaAllocator allocator(ObModIds::TEST);
    ObParser parser(allocator, DEFAULT_MYSQL_MODE);
    ParseResult result;
    ASSERT_EQ(OB_SUCCESS, parser.parse(ObString(statements[i]), result)) << statements[i];
    ASSERT_NE(nullptr, result.result_tree_);
    ASSERT_EQ(types[i], result.result_tree_->children_[0]->type_);
    if (i < 3) { ASSERT_EQ(i == 0 ? 2 : 1, count_nodes(result.result_tree_, T_AI_COLUMN)); }
  }
}

TEST(AiColumnParser, ordinary_identifiers_and_invalid_syntax)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObParser parser(allocator, DEFAULT_MYSQL_MODE);
  ParseResult ordinary;
  ASSERT_EQ(OB_SUCCESS, parser.parse("CREATE TABLE retry(ai INT, retry INT)", ordinary));
  for (const char *text : {"ALTER TABLE docs RETRY AI COLUMN", "ALTER TABLE docs RETRY AI COLUMN tags WHERE",
      "CREATE TABLE t(v JSON AI COLUMN(AI_COMPLETE('m','x')) WITH(sync_mode))"}) {
    ParseResult result;
    EXPECT_NE(OB_SUCCESS, parser.parse(ObString(text), result, STD_MODE, false, true));
  }
}
