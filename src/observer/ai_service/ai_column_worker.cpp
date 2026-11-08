/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SERVER_OMT
#include "observer/omt/ob_ai_service.h"
#include "observer/ob_inner_sql_result.h"
#include "sql/engine/expr/ob_expr_lob_utils.h"
#include "share/ai_service/ai_column_info.h"
#include "share/schema/ob_multi_version_schema_service.h"
#include "share/schema/ob_schema_getter_guard.h"
#include "share/ob_server_struct.h"
#include "common/mysqlclient/ob_mysql_proxy.h"
#include "common/mysqlclient/ob_mysql_transaction.h"
#include "common/ob_timeout_ctx.h"
#include "query/ai/ai_column_context.h"
#include "query/session/ob_inner_sql_connection_access.h"
#include "sql/session/ob_sql_session_info.h"
#include "sql/engine/expr/ob_expr_uuid.h"
#include "lib/thread/ob_thread_name.h"

namespace oceanbase { namespace omt {
using namespace common;
using namespace share;
using namespace share::schema;
namespace {
constexpr const char *QUEUE = "`__ai_column_state`";
constexpr int64_t LEASE_US = 180 * 1000 * 1000;

int identifier(ObSqlString &sql, const ObString &name)
{
  int ret = sql.append("`");
  for (int64_t i = 0; OB_SUCC(ret) && i < name.length(); ++i) {
    if (name.ptr()[i] == '`') { ret = sql.append("``"); }
    else { ret = sql.append(name.ptr() + i, 1); }
  }
  if (OB_SUCC(ret)) { ret = sql.append("`"); }
  return ret;
}

int literal(ObSqlString &sql, const ObString &value)
{
  int ret = sql.append("CONVERT(");
  if (OB_SUCC(ret)) { ret = sql_append_hex_escape_str(value, sql); }
  if (OB_SUCC(ret)) { ret = sql.append(" USING utf8mb4)"); }
  return ret;
}

int column_path(ObSqlString &sql, uint64_t id, const char *field = nullptr)
{
  return field == nullptr ? sql.append_fmt("'$.columns.\"%lu\"'", id)
      : sql.append_fmt("'$.columns.\"%lu\".%s'", id, field);
}

int definition_changed(ObSqlString &sql, const ObColumnSchemaV2 &column)
{
  int ret = sql.append_fmt("COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,", QUEUE);
  if (OB_FAIL(ret)) {}
  else if (OB_FAIL(column_path(sql, column.get_column_id(), "definition"))) {}
  else if (OB_FAIL(sql.append(")),'')<>"))) {}
  else { ret = literal(sql, column.get_ai_column_info()); }
  return ret;
}

int json_object(ObIAllocator &allocator, const ObString &text, ObJsonObject *&object)
{
  int ret = OB_SUCCESS;
  ObIJsonBase *base = nullptr;
  if (text.empty()) {
    object = OB_NEWx(ObJsonObject, &allocator, &allocator);
    ret = object == nullptr ? OB_ALLOCATE_MEMORY_FAILED : OB_SUCCESS;
  } else if (OB_FAIL(ObJsonBaseFactory::get_json_base(&allocator, text,
      ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, base))) {}
  else if (OB_ISNULL(base) || base->json_type() != ObJsonNodeType::J_OBJECT) { ret = OB_INVALID_DATA; }
  else { object = static_cast<ObJsonObject *>(base); }
  return ret;
}

ObJsonObject *entry(ObJsonObject *queue, uint64_t id)
{
  char key[32];
  int64_t pos = 0;
  databuff_printf(key, sizeof(key), pos, "%lu", id);
  ObJsonNode *columns = queue == nullptr ? nullptr : queue->get_value("columns");
  ObJsonNode *value = columns != nullptr && columns->json_type() == ObJsonNodeType::J_OBJECT
      ? static_cast<ObJsonObject *>(columns)->get_value(ObString(pos, key)) : nullptr;
  return value != nullptr && value->json_type() == ObJsonNodeType::J_OBJECT
      ? static_cast<ObJsonObject *>(value) : nullptr;
}

ObString string_field(ObJsonObject *object, const char *key)
{
  ObJsonNode *value = object == nullptr ? nullptr : object->get_value(key);
  return value != nullptr && value->json_type() == ObJsonNodeType::J_STRING
      ? static_cast<ObJsonString *>(value)->value() : ObString();
}

int64_t int_field(ObJsonObject *object, const char *key)
{
  ObJsonNode *value = object == nullptr ? nullptr : object->get_value(key);
  return value != nullptr && value->json_type() == ObJsonNodeType::J_INT ? value->get_int() : 0;
}

int read_text_result(ObIAllocator &allocator, sqlclient::ObMySQLResult &result, int64_t index,
                     ObString &text, bool &is_null)
{
  int ret = OB_SUCCESS;
  ObObj value;
  is_null = false;
  if (OB_FAIL(result.get_obj(index, value, nullptr, &allocator))) {}
  else if (value.is_null()) { is_null = true; }
  else if (!value.is_string_type()) { ret = OB_INVALID_DATA; }
  else {
    auto *inner = dynamic_cast<observer::ObInnerSQLResult *>(&result);
    if (inner != nullptr) {
      ret = sql::ObTextStringHelper::read_real_string_data(inner->result_set().get_exec_context(),
          &allocator, value, text);
    } else if (is_lob_storage(value.get_type()) && value.has_lob_header()) {
      ret = OB_NOT_SUPPORTED;
    } else { text = value.get_string(); }
    if (OB_SUCC(ret)) { ret = ob_write_string(allocator, text, text); }
  }
  return ret;
}

int fetch_state(ObIAllocator &allocator, const ObSqlString &table, const ObSqlString &predicate,
                const ObString &owner, ObJsonObject *&state)
{
  int ret = OB_SUCCESS;
  ObSqlString sql;
  ObMySQLProxy::MySQLResult result;
  if (OB_FAIL(sql.append_fmt("SELECT %s FROM %s WHERE %s AND JSON_UNQUOTE(JSON_EXTRACT(%s,'$.owner'))=",
      QUEUE, table.ptr(), predicate.ptr(), QUEUE))) {}
  else if (OB_FAIL(literal(sql, owner))) {}
  else if (OB_FAIL(GCTX.sql_proxy_->read(result, sql.ptr()))) {}
  else if (OB_ISNULL(result.get_result())) { ret = OB_ERR_UNEXPECTED; }
  else if (OB_FAIL(result.get_result()->next())) {}
  else {
    ObString text;
    bool is_null = false;
    if (OB_FAIL(read_text_result(allocator, *result.get_result(), 0, text, is_null))) {}
    else if (is_null) { ret = OB_STATE_NOT_MATCH; }
    else { ret = json_object(allocator, text, state); }
  }
  return ret;
}

// Include current schema identity in every write, not only a check before an HTTP call.
int owned_where(ObSqlString &sql, const ObSqlString &predicate, const ObString &owner,
                const ObTableSchema &schema)
{
  int ret = sql.append_fmt(" WHERE (%s) AND JSON_UNQUOTE(JSON_EXTRACT(%s,'$.owner'))=", predicate.ptr(), QUEUE);
  if (OB_FAIL(ret)) {}
  else if (OB_FAIL(literal(sql, owner))) {}
  else { ret = sql.append_fmt(" AND EXISTS(SELECT 1 FROM oceanbase.__all_table WHERE table_id=%lu AND schema_version=%ld)",
      schema.get_table_id(), schema.get_schema_version()); }
  return ret;
}

int write_owned(ObSqlString &sql, const ObSqlString &predicate, const ObString &owner,
                const ObTableSchema &schema)
{
  int ret = owned_where(sql, predicate, owner, schema);
  int64_t affected = 0;
  if (OB_FAIL(ret)) {}
  else if (OB_FAIL(GCTX.sql_proxy_->write(sql.ptr(), affected))) {}
  else if (affected != 1) { ret = OB_STATE_NOT_MATCH; }
  return ret;
}

int set_progress(ObSqlString &sql, uint64_t id, const ObString &definition, int64_t attempts,
                 bool done, bool success, int error)
{
  int ret = sql.append_fmt("%s=JSON_SET(%s,", QUEUE, QUEUE);
  if (OB_FAIL(ret)) {}
  else if (OB_FAIL(column_path(sql, id))) {}
  else if (OB_FAIL(sql.append_fmt(",JSON_OBJECT('status','PENDING','attempts',%ld,'done',%d,'success',%d,'error',%d,'definition',",
      attempts, done ? 1 : 0, success ? 1 : 0, error))) {}
  else if (OB_FAIL(literal(sql, definition))) {}
  else { ret = sql.append_fmt("),'$.lease',%ld)", ObTimeUtility::current_time() + LEASE_US); }
  return ret;
}

int execute_column(ObIAllocator &allocator, const ObTableSchema &schema, const ObColumnSchemaV2 &column,
                   const ObSqlString &table, const ObSqlString &predicate, const ObString &owner,
                   int64_t attempts)
{
  int ret = OB_SUCCESS;
  AiColumnInfo info;
  ObSqlString sql;
  ObString output;
  bool is_null = false;
  if (OB_FAIL(info.decode(allocator, column.get_ai_column_info()))) { return ret; }
  ObSqlString hint;
  if (OB_FAIL(hint.append_fmt("\nAI COLUMN SQL result type: %s", ob_obj_type_str(column.get_data_type())))) { return ret; }
  if (column.is_string_type() && !is_lob_storage(column.get_data_type())) {
    if (OB_FAIL(hint.append_fmt("(%d)", column.get_data_length()))) { return ret; }
  }
  if (OB_FAIL(hint.append_fmt("\n%s", ai_column_result_instruction(column.get_data_type())))) { return ret; }
  // Evaluate the schema expression using the SQL engine and its existing AI functions.
  // The SELECT is an independent read: no business transaction or row lock spans HTTP.
  if (OB_FAIL(sql.append_fmt("SELECT %.*s FROM %s", info.expression_.length(), info.expression_.ptr(), table.ptr()))) {}
  else if (OB_FAIL(owned_where(sql, predicate, owner, schema))) {}
  else {
    ObTimeoutCtx timeout;
    if (OB_FAIL(timeout.set_timeout(75 * 1000 * 1000))) {}
    else {
      query::AiColumnExecutionGuard::OutputHintGuard output_hint(hint.ptr());
      query::AiColumnExecutionGuard::EmbeddingDimensionGuard dimension(info.dimension_);
      ObMySQLProxy::MySQLResult result;
      if (OB_FAIL(GCTX.sql_proxy_->read(result, sql.ptr()))) {}
      else if (OB_ISNULL(result.get_result())) { ret = OB_ERR_UNEXPECTED; }
      else if (OB_FAIL(result.get_result()->next())) { return ret; }
      else {
        ret = read_text_result(allocator, *result.get_result(), 0, output, is_null);
      }
    }
  }
  int call_error = ret;
  if (OB_SUCC(ret)) {
    ObMySQLTransaction transaction;
    int64_t affected = 0;
    sql.reset();
    if (OB_FAIL(sql.append_fmt("UPDATE %s SET ", table.ptr()))) {}
    else if (OB_FAIL(identifier(sql, info.stage_name_))) {}
    else if (OB_FAIL(sql.append("="))) {}
    else if (is_null && OB_FAIL(sql.append("NULL"))) {}
    else if (!is_null && OB_FAIL(literal(sql, output))) {}
    else if (OB_FAIL(sql.append(","))) {}
    else if (OB_FAIL(set_progress(sql, column.get_column_id(), column.get_ai_column_info(), attempts + 1, true, true, 0))) {}
    else if (OB_FAIL(owned_where(sql, predicate, owner, schema))) {}
    else if (OB_FAIL(transaction.start(GCTX.sql_proxy_))) {}
    else {
      sql::ObSQLSessionInfo *session = query::ObInnerSQLConnectionAccess::get_session(transaction.get_connection());
      if (OB_ISNULL(session)) { ret = OB_ERR_UNEXPECTED; }
      else {
        const ObSQLMode previous = session->get_sql_mode();
        session->set_sql_mode(previous | SMO_STRICT_ALL_TABLES | SMO_NO_ZERO_DATE | SMO_NO_ZERO_IN_DATE);
        ret = transaction.write(sql.ptr(), affected);
        session->set_sql_mode(previous);
        if (OB_SUCC(ret) && affected != 1) { ret = OB_STATE_NOT_MATCH; }
      }
    }
    const int end_ret = transaction.is_started() ? transaction.end(OB_SUCC(ret)) : OB_SUCCESS;
    if (OB_SUCC(ret)) { ret = end_ret; }
    call_error = ret;
  }
  if (OB_FAIL(call_error) && call_error != OB_STATE_NOT_MATCH && call_error != OB_ITER_END) {
    sql.reset();
    if (OB_FAIL(sql.append_fmt("UPDATE %s SET ", table.ptr()))) {}
    else if (OB_FAIL(set_progress(sql, column.get_column_id(), column.get_ai_column_info(), attempts + 1,
        attempts >= info.max_retries_, false, call_error))) {}
    else { ret = write_owned(sql, predicate, owner, schema); }
  }
  return ret;
}

int process_row(ObIAllocator &allocator, const ObTableSchema &schema, const ObSqlString &table,
                const ObSqlString &predicate, const ObString &owner)
{
  int ret = OB_SUCCESS;
  ObJsonObject *state = nullptr;
  if (OB_FAIL(fetch_state(allocator, table, predicate, owner, state))) { return ret; }
  for (auto it = schema.column_begin(); OB_SUCC(ret) && it != schema.column_end(); ++it) {
    const ObColumnSchemaV2 &column = **it;
    if (!column.is_ai_column()) { continue; }
    ObJsonObject *progress = entry(state, column.get_column_id());
    const bool same_definition = string_field(progress, "definition") == column.get_ai_column_info();
    if (same_definition && (string_field(progress, "status") != ObString("PENDING") || int_field(progress, "done") != 0)) {
      continue;
    }
    ret = execute_column(allocator, schema, column, table, predicate, owner,
        same_definition ? int_field(progress, "attempts") : 0);
  }
  if (OB_FAIL(ret)) { return ret; }
  if (OB_FAIL(fetch_state(allocator, table, predicate, owner, state))) { return ret; }
  bool terminal = true;
  ObSqlString assignments, queue;
  ret = queue.append(QUEUE);
  for (auto it = schema.column_begin(); OB_SUCC(ret) && it != schema.column_end(); ++it) {
    const ObColumnSchemaV2 &column = **it;
    if (!column.is_ai_column()) { continue; }
    ObJsonObject *progress = entry(state, column.get_column_id());
    if (string_field(progress, "status") != ObString("PENDING")) { continue; }
    if (int_field(progress, "done") == 0) { terminal = false; continue; }
    AiColumnInfo info;
    if (OB_FAIL(info.decode(allocator, column.get_ai_column_info()))) { break; }
    if (OB_FAIL(assignments.append(","))) {}
    else if (OB_FAIL(identifier(assignments, column.get_column_name_str()))) {}
    else if (OB_FAIL(assignments.append("="))) {}
    else if (int_field(progress, "success") != 0) { ret = identifier(assignments, info.stage_name_); }
    else { ret = assignments.append("NULL"); }
    if (OB_SUCC(ret)) {
      if (OB_FAIL(assignments.append(","))) {}
      else if (OB_FAIL(identifier(assignments, info.stage_name_))) {}
      else { ret = assignments.append("=NULL"); }
    }
    ObSqlString next;
    if (OB_FAIL(ret)) {}
    else if (OB_FAIL(next.append_fmt("JSON_SET(%s,", queue.ptr()))) {}
    else if (OB_FAIL(column_path(next, column.get_column_id(), "status"))) {}
    else if (OB_FAIL(next.append_fmt(",'%s')", int_field(progress, "success") ? "READY" : "FAILED"))) {}
    else { ret = queue.assign(next.string()); }
  }
  ObSqlString sql;
  if (OB_SUCC(ret) && terminal) {
    if (OB_FAIL(sql.append_fmt("UPDATE %s SET %s=JSON_REMOVE(%s,'$.owner','$.lease','$.eligible_us','$.request_id')%s",
        table.ptr(), QUEUE, queue.ptr(), assignments.ptr()))) {}
    else { ret = write_owned(sql, predicate, owner, schema); }
  } else if (OB_SUCC(ret)) {
    const int64_t next_attempt = ObTimeUtility::current_time() + 500000;
    if (OB_FAIL(sql.append_fmt("UPDATE %s SET %s=JSON_SET(%s,'$.owner','','$.lease',%ld,'$.eligible_us',%ld)",
        table.ptr(), QUEUE, QUEUE, next_attempt, next_attempt))) {}
    else { ret = write_owned(sql, predicate, owner, schema); }
  }
  return ret;
}

int poll_table(ObIAllocator &allocator, ObSchemaGetterGuard &guard, const ObTableSchema &schema,
               const ObString &incarnation, bool &worked)
{
  int ret = OB_SUCCESS;
  const ObDatabaseSchema *database = nullptr;
  ObSqlString table, pending, select, needs_clear;
  if (OB_FAIL(guard.get_database_schema(schema.get_database_id(), database))) {}
  else if (OB_ISNULL(database)) { ret = OB_TABLE_NOT_EXIST; }
  else if (OB_FAIL(identifier(table, database->get_database_name_str()))) {}
  else if (OB_FAIL(table.append("."))) {}
  else if (OB_FAIL(identifier(table, schema.get_table_name_str()))) {}
  else if (OB_FAIL(pending.append("(0"))) {}
  else if (OB_FAIL(needs_clear.append("(0"))) {}
  for (auto it = schema.column_begin(); OB_SUCC(ret) && it != schema.column_end(); ++it) {
    const ObColumnSchemaV2 &column = **it;
    if (!column.is_ai_column()) { continue; }
    AiColumnInfo info;
    if (OB_FAIL(info.decode(allocator, column.get_ai_column_info()))) {}
    else if (OB_FAIL(pending.append_fmt(" OR COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,", QUEUE))) {}
    else if (OB_FAIL(column_path(pending, column.get_column_id(), "status"))) {}
    else if (OB_FAIL(pending.append(")),'PENDING')='PENDING' OR "))) {}
    else if (OB_FAIL(definition_changed(pending, column))) {}
    else if (OB_FAIL(needs_clear.append(" OR ("))) {}
    else if (OB_FAIL(definition_changed(needs_clear, column))) {}
    else if (OB_FAIL(needs_clear.append(" AND ("))) {}
    else if (OB_FAIL(identifier(needs_clear, column.get_column_name_str()))) {}
    else if (OB_FAIL(needs_clear.append(" IS NOT NULL OR "))) {}
    else if (OB_FAIL(identifier(needs_clear, info.stage_name_))) {}
    else { ret = needs_clear.append(" IS NOT NULL))"); }
  }
  if (OB_SUCC(ret)) { ret = pending.append_fmt(") AND (COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.lease')) AS SIGNED),0)<=%ld OR COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.incarnation')),'')<>", QUEUE, ObTimeUtility::current_time(), QUEUE); }
  if (OB_SUCC(ret)) { ret = literal(pending, incarnation); }
  if (OB_SUCC(ret)) { ret = pending.append_fmt(" OR COALESCE(CAST(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.schema_version')) AS SIGNED),0)<>%ld)", QUEUE, schema.get_schema_version()); }
  if (OB_SUCC(ret)) { ret = select.append("SELECT "); }
  const ObRowkeyInfo &key = schema.get_rowkey_info();
  for (int64_t k = 0; OB_SUCC(ret) && k < key.get_size(); ++k) {
    const ObColumnSchemaV2 *column = schema.get_column_schema(key.get_column(k)->column_id_);
    if (k > 0) { ret = select.append(","); }
    if (OB_SUCC(ret)) { ret = column == nullptr ? OB_ERR_UNEXPECTED : identifier(select, column->get_column_name_str()); }
  }
  if (OB_SUCC(ret)) {
    ret = select.append_fmt(",CAST(%s) AS SIGNED) FROM %s WHERE %s LIMIT 1",
                            needs_clear.ptr(), table.ptr(), pending.ptr());
  }
  ObSqlString predicate;
  int64_t clear_old_results = 0;
  if (OB_SUCC(ret)) {
    ObMySQLProxy::MySQLResult result;
    if (OB_FAIL(GCTX.sql_proxy_->read(result, select.ptr()))) {}
    else if (OB_ISNULL(result.get_result())) { ret = OB_ERR_UNEXPECTED; }
    else if (OB_FAIL(result.get_result()->next())) {}
    else if (OB_FAIL(result.get_result()->get_int(key.get_size(), clear_old_results))) {}
    else {
      for (int64_t k = 0; OB_SUCC(ret) && k < key.get_size(); ++k) {
        ObObj value;
        char *buffer = nullptr;
        int64_t length = 0, pos = 0;
        if (k > 0) { ret = predicate.append(" AND "); }
        if (OB_FAIL(ret)) {}
        else if (OB_FAIL(identifier(predicate, schema.get_column_schema(key.get_column(k)->column_id_)->get_column_name_str()))) {}
        else if (OB_FAIL(predicate.append("="))) {}
        else if (OB_FAIL(result.get_result()->get_obj(k, value, nullptr, &allocator))) {}
        else if (OB_FAIL(value.print_sql_literal(buffer, length, pos, allocator))) {}
        else { ret = predicate.append(buffer, pos); }
      }
    }
  }
  char uuid[sql::UuidCommon::LENGTH_UUID];
  ObSqlString claim;
  int64_t affected = 0;
  if (OB_FAIL(ret)) { return ret == OB_ITER_END ? OB_SUCCESS : ret; }
  if (OB_FAIL(sql::ObExprUuid::generate_uuid(uuid))) {}
  else if (OB_FAIL(claim.append_fmt("UPDATE %s SET ", table.ptr()))) {}
  ObSqlString queue_expression;
  if (OB_SUCC(ret)) {
    ret = queue_expression.append_fmt("JSON_SET(COALESCE(%s,JSON_OBJECT()),'$.columns',COALESCE(JSON_EXTRACT(%s,'$.columns'),JSON_OBJECT()))", QUEUE, QUEUE);
  }
  for (auto it = schema.column_begin(); OB_SUCC(ret) && it != schema.column_end(); ++it) {
    const ObColumnSchemaV2 &column = **it;
    if (!column.is_ai_column()) { continue; }
    AiColumnInfo info;
    ObSqlString changed, next, request_name;
    if (OB_FAIL(info.decode(allocator, column.get_ai_column_info()))) {}
    else if (OB_FAIL(definition_changed(changed, column))) {}
    else if (OB_FAIL(info.request_column_name(request_name))) {}
    else if (schema.get_column_schema(request_name.string()) != nullptr) {
      if (OB_FAIL(identifier(claim, request_name.string()))) {}
      else if (OB_FAIL(claim.append_fmt("=COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.request_id')),", QUEUE))) {}
      else if (OB_FAIL(literal(claim, ObString(sizeof(uuid), uuid)))) {}
      else { ret = claim.append("),"); }
    }
    // DML normally clears stale results before a claim. Avoid an assignment
    // to the result column when no invalidation is needed by the worker.
    for (int c = 0; clear_old_results != 0 && OB_SUCC(ret) && c < 2; ++c) {
      const ObString &name = c == 0 ? column.get_column_name_str() : info.stage_name_;
      if (OB_FAIL(identifier(claim, name))) {}
      else if (OB_FAIL(claim.append_fmt("=CASE WHEN %s THEN NULL ELSE ", changed.ptr()))) {}
      else if (OB_FAIL(identifier(claim, name))) {}
      else { ret = claim.append(" END,"); }
    }
    if (OB_FAIL(ret)) {}
    else if (OB_FAIL(next.append_fmt("JSON_SET(%s,", queue_expression.ptr()))) {}
    else if (OB_FAIL(column_path(next, column.get_column_id()))) {}
    else if (OB_FAIL(next.append_fmt(",CASE WHEN %s THEN JSON_OBJECT('status','PENDING','attempts',0,'done',0,'success',0,'definition',", changed.ptr()))) {}
    else if (OB_FAIL(literal(next, column.get_ai_column_info()))) {}
    else if (OB_FAIL(next.append_fmt(") ELSE JSON_EXTRACT(%s,", QUEUE))) {}
    else if (OB_FAIL(column_path(next, column.get_column_id()))) {}
    else if (OB_FAIL(next.append(") END)"))) {}
    else { ret = queue_expression.assign(next.string()); }
  }
  if (OB_SUCC(ret)) {
    ret = claim.append_fmt("%s=JSON_SET(%s,'$.owner',", QUEUE, queue_expression.ptr());
  }
  if (OB_FAIL(ret)) {}
  else if (OB_FAIL(literal(claim, ObString(sizeof(uuid), uuid)))) {}
  else if (OB_FAIL(claim.append_fmt(",'$.request_id',COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.request_id')),", QUEUE))) {}
  else if (OB_FAIL(literal(claim, ObString(sizeof(uuid), uuid)))) {}
  else if (OB_FAIL(claim.append(")"))) {}
  else if (OB_FAIL(claim.append(",'$.incarnation',"))) {}
  else if (OB_FAIL(literal(claim, incarnation))) {}
  else if (OB_FAIL(claim.append_fmt(",'$.schema_version',%ld,'$.lease',%ld) WHERE (%s) AND (%s)",
      schema.get_schema_version(), ObTimeUtility::current_time() + LEASE_US, predicate.ptr(), pending.ptr()))) {}
  else if (OB_FAIL(GCTX.sql_proxy_->write(claim.ptr(), affected))) {}
  else if (affected == 1) {
    worked = true;
    ret = process_row(allocator, schema, table, predicate, ObString(sizeof(uuid), uuid));
  }
  return ret;
}
} // anonymous namespace

void ObAiService::run1()
{
  lib::set_thread_name("AiColumnWorker");
  query::AiColumnExecutionGuard maintenance;
  ObSqlString incarnation;
  if (OB_SUCCESS != incarnation.append_fmt("%ld-%ld", static_cast<int64_t>(getpid()), incarnation_)) { return; }
  ObSEArray<uint64_t, 8> ai_table_ids;
  int64_t cached_schema_version = -1;
  while (!has_set_stop()) {
    bool worked = false;
    if (GCTX.schema_service_ != nullptr && GCTX.sql_proxy_ != nullptr
        && GCTX.schema_service_->is_runtime_schema_refreshed()) {
      ObArenaAllocator allocator("AiColumnWorker");
      ObSchemaGetterGuard guard;
      int64_t schema_version = -1;
      int ret = GCTX.schema_service_->get_runtime_schema_guard(guard);
      if (OB_SUCC(ret)) { ret = guard.get_schema_version(schema_version); }
      if (OB_SUCC(ret) && schema_version != cached_schema_version) {
        ObSEArray<const ObTableSchema *, 32> tables;
        if (OB_SUCC(ret)) { ret = guard.get_table_schemas_in_runtime(tables); }
        ai_table_ids.reuse();
        for (int64_t i = 0; OB_SUCC(ret) && i < tables.count(); ++i) {
          const ObTableSchema &table = *tables.at(i);
          if (table.is_user_table() && !table.is_index_table() && table.get_column_schema("__ai_column_state") != nullptr
              && table.get_column_schema("__ai_column_state")->is_ai_state_column()) {
            ret = ai_table_ids.push_back(table.get_table_id());
          }
        }
        if (OB_SUCC(ret)) { cached_schema_version = schema_version; }
      }
      for (int64_t i = 0; OB_SUCC(ret) && !has_set_stop() && i < ai_table_ids.count(); ++i) {
        const ObTableSchema *table = nullptr;
        if (OB_FAIL(guard.get_table_schema(ai_table_ids.at(i), table))) {}
        else if (table != nullptr) {
          const int task_ret = poll_table(allocator, guard, *table, incarnation.string(), worked);
          if (task_ret != OB_SUCCESS && task_ret != OB_STATE_NOT_MATCH && task_ret != OB_ITER_END) {
            LOG_WARN("AI column task deferred", K(task_ret), "table_id", table->get_table_id());
          }
          allocator.reuse();
        }
      }
    }
    if (!worked) { usleep(100000); }
  }
}

} }
