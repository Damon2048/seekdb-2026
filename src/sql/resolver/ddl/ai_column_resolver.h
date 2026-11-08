/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include "sql/resolver/expr/ob_raw_expr.h"
#include "sql/resolver/ob_resolver_define.h"
#include "share/ai_service/ai_column_info.h"
#include "share/schema/ob_table_schema.h"

namespace oceanbase { namespace sql {

class AiColumnResolver
{
public:
  static constexpr const char *STATE_COLUMN = "__ai_column_state";
  static int make_state_column(share::schema::ObColumnSchemaV2 &column);
  static int make_stage_column(common::ObIAllocator &allocator,
      const share::schema::ObColumnSchemaV2 &source, share::schema::ObColumnSchemaV2 &stage);
  static int make_request_column(common::ObIAllocator &allocator,
      const share::schema::ObColumnSchemaV2 &source, share::schema::ObColumnSchemaV2 &request);
  static int catalog_query(ObResolverParams &params, bool tasks, ParseNode *&query);
  static int rewrite_statement(ObResolverParams &params, const ParseNode &node, ParseNode *&rewritten);
  static int parse_options(const ParseNode *options, int64_t &max_retries);
  static int resolve(ObResolverParams &params, share::schema::ObTableSchema &table,
                     share::schema::ObColumnSchemaV2 &column, const ParseNode &definition);
};

} }
