/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL
#include "sql/ai_column/ai_column_read.h"
#include "query/ai/ai_column_context.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/ob_sql_context.h"
#include "sql/session/ob_inner_sql_connection.h"
#include "query/session/ob_inner_sql_connection_access.h"
#include "share/ai_service/ai_column_info.h"
#include "share/schema/ob_schema_getter_guard.h"
#include "common/mysqlclient/ob_mysql_proxy.h"

namespace oceanbase { namespace sql {
using namespace common;
using namespace share;
using namespace share::schema;
namespace {
int quote_name(ObSqlString &sql, const ObString &name)
{
  int ret = sql.append("`");
  for (int64_t i = 0; OB_SUCC(ret) && i < name.length(); ++i) {
    if (name.ptr()[i] == '`') { ret = sql.append("``"); }
    else { ret = sql.append(name.ptr() + i, 1); }
  }
  return OB_SUCC(ret) ? sql.append("`") : ret;
}
}

int ai_column_check_strict_read(ObExecContext &context, const ObIArray<uint64_t> &read_ids)
{
  int ret = OB_SUCCESS;
  bool strict = false;
  ObSQLSessionInfo *session = context.get_my_session();
  if (read_ids.empty()) { return ret; }
  if (read_ids.count() % 2 != 0 || OB_ISNULL(session) || context.get_sql_ctx() == nullptr
      || context.get_sql_ctx()->schema_guard_ == nullptr) { return OB_ERR_UNEXPECTED; }
  if (OB_FAIL(session->get_sys_variable(SYS_VAR_AI_COLUMN_STRICT_READ, strict)) || !strict) { return ret; }
  sqlclient::ObISQLConnectionGuard connection;
  ObIInnerSQLConnection *inner = nullptr;
  if (OB_FAIL(query::ObInnerSQLConnectionAccess::create_spi_connection_with_external_session(session, connection))) {}
  else if (OB_ISNULL(inner = as_inner_sql_connection(connection.get_ptr()))) { ret = OB_ERR_UNEXPECTED; }
  if (OB_FAIL(ret)) { return ret; }
  ObSQLSessionInfo::StmtSavedValue saved_session;
  ObIInnerSQLConnection::SavedValue saved_connection;
  if (OB_FAIL(inner->begin_nested_session(saved_session, saved_connection, false))) { return ret; }
  {
    const auto &snapshot = context.get_das_ctx().get_snapshot();
    query::AiColumnExecutionGuard::ReadSnapshotGuard snapshot_guard(snapshot.is_valid() ? &snapshot : nullptr);
    ObArenaAllocator allocator("AiColumnRead");
    ObSchemaGetterGuard &guard = *context.get_sql_ctx()->schema_guard_;
    for (int64_t i = 0; OB_SUCC(ret) && i < read_ids.count(); i += 2) {
      const ObTableSchema *table = nullptr;
      const ObDatabaseSchema *database = nullptr;
      const ObColumnSchemaV2 *column = nullptr;
      ObSqlString sql;
      if (OB_FAIL(guard.get_table_schema(read_ids.at(i), table))) {}
      else if (OB_ISNULL(table) || OB_ISNULL(column = table->get_column_schema(read_ids.at(i + 1)))) { ret = OB_TABLE_NOT_EXIST; }
      else if (OB_FAIL(guard.get_database_schema(table->get_database_id(), database))) {}
      else if (OB_ISNULL(database)) { ret = OB_TABLE_NOT_EXIST; }
      else if (OB_FAIL(sql.append("SELECT 1 FROM "))) {}
      else if (OB_FAIL(quote_name(sql, database->get_database_name_str()))) {}
      else if (OB_FAIL(sql.append("."))) {}
      else if (OB_FAIL(quote_name(sql, table->get_table_name_str()))) {}
      else if (OB_FAIL(sql.append_fmt(" WHERE COALESCE(JSON_UNQUOTE(JSON_EXTRACT(`__ai_column_state`,'$.columns.\"%lu\".status')),'PENDING')<>'READY' OR COALESCE(JSON_UNQUOTE(JSON_EXTRACT(`__ai_column_state`,'$.columns.\"%lu\".definition')),'')<>", column->get_column_id(), column->get_column_id()))) {}
      else if (OB_FAIL(sql_append_hex_escape_str(column->get_ai_column_info(), sql))) {}
      else if (OB_FAIL(sql.append(" LIMIT 1"))) {}
      else {
        ObMySQLProxy::MySQLResult result;
        if (OB_FAIL(inner->execute_read(sql.string(), result, true))) {}
        else if (OB_ISNULL(result.get_result())) { ret = OB_ERR_UNEXPECTED; }
        else if (OB_SUCCESS == (ret = result.get_result()->next())) {
          ret = OB_ERR_UNSUPPORTED_ACTION_ON_GENERATED_COLUMN;
          LOG_USER_ERROR(OB_ERR_UNSUPPORTED_ACTION_ON_GENERATED_COLUMN, "Reading an AI COLUMN containing rows that are not READY");
        } else if (ret == OB_ITER_END) { ret = OB_SUCCESS; }
      }
    }
  }
  int restore_ret = inner->end_nested_session(saved_session, saved_connection);
  if (OB_SUCC(ret)) { ret = restore_ret; }
  return ret;
}
} }
