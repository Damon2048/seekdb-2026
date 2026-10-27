/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <gtest/gtest.h>
#include "sql/parser/ob_parser.h"
#include "common/sql_mode/ob_sql_mode.h"
#include "sql/resolver/ddl/ai_column_resolver.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;
namespace {
const ParseNode *definition(const ParseNode *node)
{
  if (node == nullptr || node->type_ == T_AI_COLUMN) { return node; }
  for (int i = 0; i < node->num_child_; ++i) {
    const ParseNode *found = definition(node->children_[i]);
    if (found != nullptr) { return found; }
  }
  return nullptr;
}
}
TEST(AiColumnResolver, options_are_checked_without_model_calls)
{
  const char *options[] = {"sync_mode='async',max_retries=2", "max_retries=0", "sync_mode='ASYNC'",
      "sync_mode='sync'", "max_retries=-1", "max_retries=2.5", "max_retries=NULL",
      "max_retries=1,max_retries=2", "sync_mode='async',sync_mode='async'", "unknown=1"};
  for (int i = 0; i < 10; ++i) {
    ObArenaAllocator allocator(ObModIds::TEST);
    ObParser parser(allocator, DEFAULT_MYSQL_MODE);
    ObSqlString sql;
    ASSERT_EQ(OB_SUCCESS, sql.append_fmt("CREATE TABLE t(v JSON AI COLUMN(AI_COMPLETE('m','x')) WITH(%s))", options[i]));
    ParseResult result;
    ASSERT_EQ(OB_SUCCESS, parser.parse(sql.string(), result));
    const ParseNode *ai = definition(result.result_tree_);
    ASSERT_NE(nullptr, ai);
    int64_t retries = -1;
    int ret = AiColumnResolver::parse_options(ai->children_[1], retries);
    if (i < 3) { ASSERT_EQ(OB_SUCCESS, ret) << options[i]; }
    else { ASSERT_NE(OB_SUCCESS, ret) << options[i]; }
    if (i == 1) { ASSERT_EQ(0, retries); }
  }
}
