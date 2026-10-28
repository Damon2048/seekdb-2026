/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once
#include <string>

#include "lib/container/ob_iarray.h"
#include "lib/string/ob_string.h"
#include "sql/parser/parse_node.h"
namespace oceanbase
{
namespace sql
{
class ObExecContext;
class ObSQLSessionInfo;
class ObStmt;
struct ObResolverParams;
int resolve_file_sql_statement(ObResolverParams &params, const ParseNode &node, ObStmt *&stmt);
int file_sql_security(ObSQLSessionInfo &session, common::ObIAllocator &allocator,
                      std::string &root);
int file_sql_report(int ret, const std::string &error);
int file_sql_check_sources(ObExecContext &context,
                           const common::ObIArray<common::ObString> &sources);
}  // namespace sql
}  // namespace oceanbase
