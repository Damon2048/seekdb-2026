/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL_RESV
#include "sql/resolver/ddl/ai_column_resolver.h"
#include "sql/resolver/expr/ob_raw_expr_util.h"
#include "sql/resolver/ddl/ob_ddl_resolver.h"
#include "sql/session/ob_sql_session_info.h"
#include "query/vector/ob_vector_index_util.h"
#include "sql/engine/expr/ob_expr_uuid.h"
#include "sql/parser/ob_parser.h"
#include "sql/resolver/dml/ob_update_resolver.h"
#include "sql/privilege_check/ob_ai_model_priv_util.h"

namespace oceanbase { namespace sql {
using namespace common;
using namespace share;
using namespace share::schema;

int AiColumnResolver::make_state_column(ObColumnSchemaV2 &column)
{
  int ret = column.set_column_name(STATE_COLUMN);
  column.set_data_type(ObLongTextType);
  column.set_data_length(ObAccuracy::MAX_ACCURACY[ObLongTextType].get_length());
  column.set_charset_type(CHARSET_UTF8MB4);
  column.set_collation_type(CS_TYPE_UTF8MB4_BIN);
  column.set_nullable(true);
  column.set_is_hidden(true);
  column.add_column_flag(AI_COLUMN_STATE_FLAG);
  return ret;
}

int AiColumnResolver::make_stage_column(ObIAllocator &allocator,
    const ObColumnSchemaV2 &source, ObColumnSchemaV2 &stage)
{
  int ret = OB_SUCCESS;
  AiColumnInfo info;
  if (OB_FAIL(info.decode(allocator, source.get_ai_column_info()))) {}
  else if (OB_FAIL(stage.assign(source))) {}
  else if (OB_FAIL(stage.set_column_name(info.stage_name_))) {}
  else if (OB_FAIL(stage.set_ai_column_info(ObString()))) {}
  else {
    stage.set_column_flags(AI_COLUMN_STATE_FLAG);
    stage.set_rowkey_position(0);
    stage.set_index_position(0);
    stage.set_is_hidden(true);
    stage.set_column_id(OB_INVALID_ID);
  }
  return ret;
}

int AiColumnResolver::make_request_column(ObIAllocator &allocator,
    const ObColumnSchemaV2 &source, ObColumnSchemaV2 &request)
{
  int ret = OB_SUCCESS;
  AiColumnInfo info;
  ObSqlString name;
  if (OB_FAIL(info.decode(allocator, source.get_ai_column_info()))) {}
  else if (OB_FAIL(info.request_column_name(name))) {}
  else if (OB_FAIL(make_state_column(request))) {}
  else if (OB_FAIL(request.set_column_name(name.string()))) {}
  else {
    request.set_data_type(ObVarcharType);
    request.set_data_length(64);
  }
  return ret;
}

int AiColumnResolver::parse_options(const ParseNode *options, int64_t &max_retries)
{
  int ret = OB_SUCCESS;
  bool seen_mode = false, seen_retries = false;
  max_retries = 2;
  for (int64_t i = 0; OB_SUCC(ret) && options != nullptr && i < options->num_child_; ++i) {
    const ParseNode *option = options->children_[i];
    if (OB_ISNULL(option) || option->num_child_ != 2
        || OB_ISNULL(option->children_[0]) || OB_ISNULL(option->children_[1])) {
      ret = OB_INVALID_ARGUMENT;
    } else {
      const ParseNode &name = *option->children_[0];
      const ParseNode &value = *option->children_[1];
      ObString key(name.str_len_, name.str_value_);
      if (0 == key.case_compare("sync_mode")) {
        if (seen_mode || value.type_ != T_VARCHAR
            || 0 != ObString(value.str_len_, value.str_value_).case_compare("async")) {
          ret = OB_INVALID_ARGUMENT;
        }
        seen_mode = true;
      } else if (0 == key.case_compare("max_retries")) {
        if (seen_retries || value.type_ != T_INT || value.value_ < 0 || value.value_ > INT32_MAX) {
          ret = OB_INVALID_ARGUMENT;
        } else { max_retries = value.value_; }
        seen_retries = true;
      } else { ret = OB_INVALID_ARGUMENT; }
    }
  }
  if (OB_FAIL(ret)) { LOG_USER_ERROR(OB_INVALID_ARGUMENT, "AI COLUMN options"); }
  return ret;
}

int AiColumnResolver::resolve(ObResolverParams &params, ObTableSchema &table,
                             ObColumnSchemaV2 &column, const ParseNode &definition)
{
  int ret = OB_SUCCESS;
  AiColumnInfo info;
  ObRawExpr *expression = nullptr;
  ObSEArray<ObQualifiedName, 4> references;
  const ObColumnSchemaV2 *state_column = table.get_column_schema(STATE_COLUMN);
  if (state_column != nullptr && !state_column->is_ai_state_column()) {
    return OB_INVALID_ARGUMENT;
  }
  if (definition.type_ != T_AI_COLUMN || definition.num_child_ != 2
      || OB_ISNULL(definition.children_[0]) || OB_ISNULL(params.session_info_)
      || OB_ISNULL(params.expr_factory_) || OB_ISNULL(params.allocator_)
      || column.is_rowkey_column() || !column.is_nullable()) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(parse_options(definition.children_[1], info.max_retries_))) {
  } else if (OB_FAIL(ObRawExprUtils::build_generated_column_expr(*params.expr_factory_,
      *params.session_info_, *definition.children_[0], expression, references, nullptr,
      nullptr, params.schema_checker_, ObResolverUtils::DISABLE_CHECK))) {
  } else if (OB_ISNULL(expression) || (expression->get_expr_type() != T_FUN_SYS_AI_COMPLETE
      && expression->get_expr_type() != T_FUN_SYS_AI_EMBED)) {
    ret = OB_INVALID_ARGUMENT;
  }
  if (OB_SUCC(ret)) {
    // The asynchronous executor uses a system connection; authorize the rule's
    // creator before persisting work that will later run with that connection.
    ObSchemaGetterGuard *guard = params.schema_checker_ == nullptr
        ? nullptr : params.schema_checker_->get_schema_guard();
    ObSessionPrivInfo session_priv;
    bool allowed = false;
    if (OB_ISNULL(guard)) { ret = OB_ERR_UNEXPECTED; }
    else if (OB_FAIL(guard->get_session_priv_info(params.session_info_->get_priv_user_id(),
        params.session_info_->get_database_name(), session_priv))) {}
    else {
      ObAIServiceEndpointPrivUtil privileges(*guard);
      if (OB_FAIL(privileges.check_access_ai_model_priv(*params.allocator_, session_priv, allowed))) {}
      else if (!allowed) {
        ret = OB_ERR_NO_PRIVILEGE;
        LOG_USER_ERROR(OB_ERR_NO_PRIVILEGE, "access ai model");
      }
    }
    if (OB_FAIL(ret)) { return ret; }
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < references.count(); ++i) {
    auto &name = references.at(i);
    const ObColumnSchemaV2 *dependency = table.get_column_schema(name.col_name_);
    if (dependency != nullptr && dependency->is_ai_column()) {
      ret = OB_NOT_SUPPORTED;
    } else if (!name.database_name_.empty() || !name.tbl_name_.empty() || OB_ISNULL(dependency)
        || dependency->is_hidden() || dependency->is_generated_column()
        || dependency->get_column_id() == column.get_column_id()) {
      ret = OB_INVALID_ARGUMENT;
    } else if (OB_FAIL(ObRawExprUtils::init_column_expr(*dependency, params.session_info_, *name.ref_expr_))) {
    } else if (OB_FAIL(info.dependencies_.push_back(dependency->get_column_id()))) {
    }
  }
  if (OB_SUCC(ret)) {
    ObSEArray<ObRawExpr *, 8> queue;
    ret = queue.push_back(expression);
    for (int64_t i = 0; OB_SUCC(ret) && i < queue.count(); ++i) {
      ObRawExpr *part = queue.at(i);
      if (part != expression && (part->get_expr_type() == T_FUN_SYS_AI_COMPLETE
          || part->get_expr_type() == T_FUN_SYS_AI_EMBED || part->get_expr_type() == T_FUN_SYS_AI_RERANK)) {
        ret = OB_INVALID_ARGUMENT;
      } else if (part != expression && OB_FAIL(ObRawExprUtils::check_deterministic_single(
          part, ObResolverUtils::CHECK_FOR_GENERATED_COLUMN))) {
      }
      for (int64_t j = 0; OB_SUCC(ret) && j < part->get_param_count(); ++j) {
        ret = queue.push_back(part->get_param_expr(j));
      }
    }
  }
  if (OB_SUCC(ret) && (expression->get_param_count() < 2 || expression->get_param_count() > 3
      || !expression->get_param_expr(0)->is_const_expr()
      || !static_cast<ObConstRawExpr *>(expression->get_param_expr(0))->get_value().is_string_type()
      || static_cast<ObConstRawExpr *>(expression->get_param_expr(0))->get_value().get_string().empty())) {
    ret = OB_INVALID_ARGUMENT;
  }
  if (OB_SUCC(ret) && column.is_collection()) {
    if (expression->get_expr_type() != T_FUN_SYS_AI_EMBED) { ret = OB_INVALID_ARGUMENT; }
    else if (OB_FAIL(ObVectorIndexUtil::get_vector_dim_from_extend_type_info(column.get_extended_type_info(), info.dimension_))) {}
    else if (info.dimension_ <= 0) { ret = OB_INVALID_ARGUMENT; }
    else if (expression->get_param_count() == 3) {
      ObRawExpr *dimension = expression->get_param_expr(2);
      if (!dimension->is_const_expr()
          || !static_cast<ObConstRawExpr *>(dimension)->get_value().is_integer_type()) {
        ret = OB_INVALID_ARGUMENT;
      } else if (static_cast<ObConstRawExpr *>(dimension)->get_value().get_int() != info.dimension_) {
        ret = OB_ERR_INVALID_VECTOR_DIM;
        LOG_USER_ERROR(OB_ERR_INVALID_VECTOR_DIM, static_cast<unsigned>(info.dimension_),
            static_cast<unsigned>(static_cast<ObConstRawExpr *>(dimension)->get_value().get_int()));
      }
    }
  } else if (OB_SUCC(ret) && (expression->get_expr_type() != T_FUN_SYS_AI_COMPLETE
      || !(column.is_string_type() || column.is_json() || ob_is_numeric_type(column.get_data_type())))) {
    ret = OB_INVALID_ARGUMENT;
  }
  if (OB_SUCC(ret) && OB_FAIL(expression->formalize(params.session_info_))) {}
  if (OB_SUCC(ret)) {
    ObColumnSchemaV2 printed(params.allocator_);
    char uuid[UuidCommon::LENGTH_UUID];
    ObSqlString stage_name;
    const ObColumnSchemaV2 *existing = table.get_column_schema(column.get_column_name_str());
    AiColumnInfo previous;
    if (existing != nullptr && existing->is_ai_column()) {
      ret = previous.decode(*params.allocator_, existing->get_ai_column_info());
    }
    if (OB_FAIL(ret)) {}
    else if (!previous.stage_name_.empty()) {
      // Stored LOB header flags are physical metadata, not a SQL type change.
      // JSON accuracy is normalized later by the ALTER resolver.
      bool same_type = existing->get_data_type() == column.get_data_type()
          && existing->get_collation_type() == column.get_collation_type()
          && (column.is_json() || existing->get_accuracy() == column.get_accuracy())
          && existing->get_extended_type_info().count() == column.get_extended_type_info().count();
      for (int64_t i = 0; same_type && i < existing->get_extended_type_info().count(); ++i) {
        same_type = existing->get_extended_type_info().at(i) == column.get_extended_type_info().at(i);
      }
      if (!same_type) { ret = OB_NOT_SUPPORTED; }
      else { info.stage_name_ = previous.stage_name_; }
    } else if (OB_FAIL(ObExprUuid::generate_uuid(uuid))) {}
    else if (OB_FAIL(stage_name.append_fmt("__ai_stage_%.*s", UuidCommon::LENGTH_UUID, uuid))) {}
    else { ret = ob_write_string(*params.allocator_, stage_name.string(), info.stage_name_); }
    ObString encoded;
    if (OB_FAIL(ret)) {}
    else if (OB_FAIL(ObDDLResolver::print_expr_to_default_value(*expression, printed,
        params.schema_checker_, params.session_info_->get_timezone_info()))) {
    } else {
      info.expression_ = printed.get_cur_default_value().get_string();
      if (OB_FAIL(info.encode(*params.allocator_, encoded))) {}
      else { ret = column.set_ai_column_info(encoded); }
    }
  }
  if (ret == OB_INVALID_ARGUMENT) { LOG_USER_ERROR(OB_INVALID_ARGUMENT, "AI COLUMN definition"); }
  return ret;
}

namespace {
int ai_quote_identifier(ObSqlString &sql, const ObString &name)
{
  int ret = sql.append("`");
  for (int64_t i = 0; OB_SUCC(ret) && i < name.length(); ++i) {
    if (name.ptr()[i] == '`') { ret = sql.append("``"); }
    else { ret = sql.append(name.ptr() + i, 1); }
  }
  return OB_SUCC(ret) ? sql.append("`") : ret;
}
int ai_rewrite_status(ParseNode *&node, const ParseNode *status, int64_t depth = 0)
{
  int ret = OB_SUCCESS;
  if (node == nullptr) { return ret; }
  if (depth > 256) { return OB_SIZE_OVERFLOW; }
  if (node->type_ == T_COLUMN_REF && node->num_child_ == 3
      && node->children_[0] == nullptr && node->children_[1] == nullptr
      && node->children_[2] != nullptr && !node->children_[2]->is_input_quoted_
      && 0 == ObString(node->children_[2]->str_len_, node->children_[2]->str_value_).case_compare("status")) {
    node = const_cast<ParseNode *>(status);
  } else {
    for (int64_t i = 0; OB_SUCC(ret) && i < node->num_child_; ++i) {
      ret = ai_rewrite_status(node->children_[i], status, depth + 1);
    }
  }
  return ret;
}
}

int AiColumnResolver::catalog_query(ObResolverParams &params, bool tasks, ParseNode *&query)
{
  int ret = OB_SUCCESS;
  ObSchemaGetterGuard *guard = params.schema_checker_->get_schema_guard();
  ObSEArray<const ObTableSchema *, 32> tables;
  ObSqlString sql;
  if (OB_ISNULL(guard)) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(guard->get_table_schemas_in_runtime(tables))) {
  } else if (tasks) {
    ret = sql.append("SELECT 0 AS table_id,0 AS column_id,CAST('' AS CHAR(64)) AS request_id,"
        "CAST('' AS CHAR(1024)) AS rowkey_predicate,CAST(NULL AS DATETIME(6)) AS eligible_ts,"
        "0 AS state,0 AS retry_count,CAST(NULL AS SIGNED) AS last_error WHERE FALSE");
  } else {
    ret = sql.append("SELECT 0 AS table_id,0 AS column_id,CAST('' AS CHAR(256)) AS column_name,"
        "'' AS normalized_expr,0 AS max_retries,1 AS sync_mode,0 AS definition_version,"
        "0 AS state_column_id,0 AS request_column_id,0 AS result_spec_column_id WHERE FALSE");
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < tables.count(); ++i) {
    const auto &table = *tables.at(i);
    const auto *state = table.get_column_schema(STATE_COLUMN);
    if (!table.is_user_table() || table.is_index_table() || table.is_in_recyclebin()
        || state == nullptr || !state->is_ai_state_column()) {
      continue;
    }
    ObSqlString qualified, rowkey;
    if (tasks) {
      const ObDatabaseSchema *database = nullptr;
      if (OB_FAIL(guard->get_database_schema(table.get_database_id(), database))) {}
      else if (OB_ISNULL(database)) { ret = OB_ERR_UNEXPECTED; }
      else if (OB_FAIL(ai_quote_identifier(qualified, database->get_database_name_str()))) {}
      else if (OB_FAIL(qualified.append("."))) {}
      else if (OB_FAIL(ai_quote_identifier(qualified, table.get_table_name_str()))) {}
      else if (OB_FAIL(rowkey.append("CONCAT("))) {}
      const auto &key = table.get_rowkey_info();
      for (int64_t k = 0; OB_SUCC(ret) && k < key.get_size(); ++k) {
        const auto *column = table.get_column_schema(key.get_column(k)->column_id_);
        ObSqlString identifier;
        if (OB_ISNULL(column)) { ret = OB_ERR_UNEXPECTED; }
        else if (k > 0 && OB_FAIL(rowkey.append(",' AND ',"))) {}
        else if (OB_FAIL(ai_quote_identifier(identifier, column->get_column_name_str()))) {}
        else if (OB_FAIL(sql_append_hex_escape_str(identifier.string(), rowkey))) {}
        else if (OB_FAIL(rowkey.append(",' = ',"))) {}
        else if (column->is_string_type() || ob_is_datetime_tc(column->get_data_type())) {
          ret = rowkey.append_fmt("QUOTE(%s)", identifier.ptr());
        } else {
          ret = rowkey.append_fmt("CAST(%s AS CHAR)", identifier.ptr());
        }
      }
      if (OB_SUCC(ret)) { ret = rowkey.append(")"); }
    }
    for (auto it = table.column_begin(); OB_SUCC(ret) && it != table.column_end(); ++it) {
      const auto &column = **it;
      if (!column.is_ai_column()) { continue; }
      AiColumnInfo info;
      ObSqlString request_name;
      if (OB_FAIL(info.decode(*params.allocator_, column.get_ai_column_info()))) {}
      else if (OB_FAIL(info.request_column_name(request_name))) {}
      else if (OB_FAIL(sql.append_fmt(" UNION ALL SELECT %lu,%lu,", table.get_table_id(), column.get_column_id()))) {}
      else if (!tasks) {
        const auto *stage = table.get_column_schema(info.stage_name_);
        const auto *request = table.get_column_schema(request_name.string());
        if (OB_ISNULL(stage)) { ret = OB_ERR_UNEXPECTED; }
        else if (OB_FAIL(sql_append_hex_escape_str(column.get_column_name_str(), sql))) {}
        else if (OB_FAIL(sql.append(","))) {}
        else if (OB_FAIL(sql.append("CONCAT("))) {}
        else if (OB_FAIL(sql_append_hex_escape_str(info.expression_, sql))) {}
        else if (OB_FAIL(sql.append(", ' /* ', "))) {}
        else if (OB_FAIL(sql_append_hex_escape_str(
            ObString(column.is_collection() ? "Validate the vector dimension."
                                            : ai_column_result_instruction(column.get_data_type())), sql))) {}
        else if (OB_FAIL(sql.append(", ' */')"))) {}
        else if (OB_FAIL(sql.append_fmt(",%ld,1,%ld,%lu,%lu,%lu", info.max_retries_,
            table.get_schema_version(), state->get_column_id(), request == nullptr ? 0 : request->get_column_id(),
            stage->get_column_id()))) {}
      } else {
        ObSqlString progress;
        if (OB_FAIL(progress.append_fmt("JSON_EXTRACT(`__ai_column_state`,'$.columns.\"%lu\"')",
                                        column.get_column_id()))) {}
        else if (OB_FAIL(sql.append_fmt(
            "COALESCE(JSON_UNQUOTE(JSON_EXTRACT(`__ai_column_state`,'$.request_id')),SHA2(CONCAT('%lu:',%s),256)),%s,"
            "FROM_UNIXTIME(COALESCE(JSON_EXTRACT(`__ai_column_state`,'$.eligible_us'),0)/1000000),"
            "CASE WHEN COALESCE(JSON_EXTRACT(%s,'$.attempts'),0)>0 THEN 3 "
            "WHEN COALESCE(JSON_UNQUOTE(JSON_EXTRACT(`__ai_column_state`,'$.owner')),'')<>'' THEN 2 ELSE 1 END,"
            "COALESCE(JSON_EXTRACT(%s,'$.attempts'),0),JSON_EXTRACT(%s,'$.error') "
            "FROM %s WHERE COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.status')),'PENDING')='PENDING' "
            "OR COALESCE(JSON_UNQUOTE(JSON_EXTRACT(%s,'$.definition')),'')<>",
            table.get_table_id(), rowkey.ptr(), rowkey.ptr(), progress.ptr(), progress.ptr(), progress.ptr(),
            qualified.ptr(), progress.ptr(), progress.ptr()))) {}
        else { ret = sql_append_hex_escape_str(column.get_ai_column_info(), sql); }
      }
    }
  }
  if (OB_SUCC(ret)) {
    ObString stable;
    ParseResult result;
    ObParser parser(*params.allocator_, params.session_info_->get_sql_mode(), params.session_info_->get_charsets4parser());
    if (OB_FAIL(ob_write_string(*params.allocator_, sql.string(), stable))) {}
    else if (OB_FAIL(parser.parse(stable, result))) {}
    else if (OB_ISNULL(result.result_tree_) || result.result_tree_->num_child_ != 1) { ret = OB_ERR_UNEXPECTED; }
    else { query = result.result_tree_->children_[0]; }
  }
  return ret;
}

int AiColumnResolver::rewrite_statement(ObResolverParams &params, const ParseNode &node, ParseNode *&rewritten)
{
  int ret = OB_SUCCESS;
  if (node.type_ == T_RETRY_AI_COLUMN && node.num_child_ == 5) {
    LOG_USER_ERROR(OB_NOT_SUPPORTED, "combining AI COLUMN RETRY with another ALTER action");
    return OB_NOT_SUPPORTED;
  }
  const ParseNode *relation = node.num_child_ > 0 ? node.children_[0] : nullptr;
  const ObTableSchema *table = nullptr;
  ObSqlString sql, qualified;
  if (OB_ISNULL(relation) || relation->type_ != T_RELATION_FACTOR || relation->num_child_ < 2
      || OB_ISNULL(relation->children_[1]) || OB_ISNULL(params.session_info_)
      || OB_ISNULL(params.schema_checker_) || OB_ISNULL(params.allocator_)) { return OB_INVALID_ARGUMENT; }
  const ParseNode *db_node = relation->children_[0];
  const ParseNode *table_node = relation->children_[1];
  ObString database = db_node == nullptr ? params.session_info_->get_database_name()
      : ObString(db_node->str_len_, db_node->str_value_);
  ObString name(table_node->str_len_, table_node->str_value_);
  if (OB_FAIL(params.schema_checker_->get_table_schema(database, name, false, table))) {}
  else if (OB_ISNULL(table) || !table->is_user_table()) { ret = OB_TABLE_NOT_EXIST; }
  else if (OB_FAIL(ai_quote_identifier(qualified, database))) {}
  else if (OB_FAIL(qualified.append("."))) {}
  else { ret = ai_quote_identifier(qualified, name); }
  if (OB_FAIL(ret)) { return ret; }
  if (node.type_ == T_RETRY_AI_COLUMN) {
    if (node.num_child_ != 4 || node.children_[1] == nullptr) { return OB_INVALID_ARGUMENT; }
    const ParseNode &target = *node.children_[1];
    const ObColumnSchemaV2 *column = table->get_column_schema(ObString(target.str_len_, target.str_value_));
    AiColumnInfo info;
    if (OB_ISNULL(column) || !column->is_ai_column()) {
      LOG_USER_ERROR(OB_NOT_SUPPORTED, "retrying a column that is not an AI column");
      return OB_NOT_SUPPORTED;
    }
    if (OB_FAIL(info.decode(*params.allocator_, column->get_ai_column_info()))) {}
    else if (OB_FAIL(sql.append_fmt("UPDATE %s SET ", qualified.ptr()))) {}
    else if (OB_FAIL(ai_quote_identifier(sql, column->get_column_name_str()))) {}
    else if (OB_FAIL(sql.append("=NULL,"))) {}
    else if (OB_FAIL(ai_quote_identifier(sql, info.stage_name_))) {}
    else { ret = sql.append_fmt("=NULL,`__ai_column_state`=JSON_REMOVE(COALESCE(`__ai_column_state`,JSON_OBJECT()),'$.owner','$.lease','$.eligible_us','$.request_id','$.columns.\"%lu\"')", column->get_column_id()); }
    if (OB_SUCC(ret) && node.children_[2] != nullptr) {
      ObSqlString status_sql;
      const ParseNode *status = nullptr;
      if (OB_FAIL(status_sql.append_fmt("COALESCE(JSON_UNQUOTE(JSON_EXTRACT(`__ai_column_state`,'$.columns.\"%lu\".status')),'PENDING')", column->get_column_id()))) {}
      else if (OB_FAIL(ObRawExprUtils::parse_expr_node_from_str(status_sql.string(),
          params.session_info_->get_charsets4parser(), *params.allocator_, status, params.session_info_->get_sql_mode()))) {}
      else { ret = ai_rewrite_status(const_cast<ParseNode *&>(node.children_[2]), status); }
    }
  } else if (node.type_ == T_SHOW_AI_COLUMNS) {
    bool first = true;
    for (auto it = table->column_begin(); OB_SUCC(ret) && it != table->column_end(); ++it) {
      const ObColumnSchemaV2 &column = **it;
      if (!column.is_ai_column()) { continue; }
      AiColumnInfo info;
      ObString type = column.is_collection() ? column.get_extended_type_info().at(0) : ObString(ob_obj_type_str(column.get_data_type()));
      if (OB_FAIL(info.decode(*params.allocator_, column.get_ai_column_info()))) {}
      else if (!first && OB_FAIL(sql.append(" UNION ALL "))) {}
      else if (OB_FAIL(sql.append("SELECT "))) {}
      else if (OB_FAIL(sql_append_hex_escape_str(column.get_column_name_str(), sql))) {}
      else if (OB_FAIL(sql.append(" AS Column_name,"))) {}
      else if (OB_FAIL(sql_append_hex_escape_str(type, sql))) {}
      else if (OB_FAIL(sql.append(" AS Result_type,"))) {}
      else if (OB_FAIL(sql_append_hex_escape_str(info.expression_, sql))) {}
      else if (OB_FAIL(sql.append_fmt(" AS Expression,'async' AS Sync_mode,%ld AS Max_retries,", info.max_retries_))) {}
      else if (OB_FAIL(sql_append_hex_escape_str(column.get_ai_column_info(), sql))) {}
      else { ret = sql.append_fmt(" AS Definition FROM (SELECT COUNT(*) AS n FROM %s WHERE 0) AS schema_access", qualified.ptr()); }
      first = false;
    }
    if (OB_SUCC(ret) && first) {
      ret = sql.append_fmt("SELECT '' AS Column_name,'' AS Result_type,'' AS Expression,'' AS Sync_mode,0 AS Max_retries,'' AS Definition FROM %s WHERE 0", qualified.ptr());
    }
  } else { return OB_INVALID_ARGUMENT; }
  if (OB_SUCC(ret)) {
    ObString stable;
    ParseResult result;
    ObParser parser(*params.allocator_, params.session_info_->get_sql_mode(), params.session_info_->get_charsets4parser());
    if (OB_FAIL(ob_write_string(*params.allocator_, sql.string(), stable))) {}
    else if (OB_FAIL(parser.parse(stable, result))) {}
    else if (OB_ISNULL(result.result_tree_) || result.result_tree_->num_child_ != 1) { ret = OB_ERR_UNEXPECTED; }
    else {
      rewritten = result.result_tree_->children_[0];
      if (node.type_ == T_RETRY_AI_COLUMN) { rewritten->children_[ObUpdateResolver::WHERE] = node.children_[2]; }
    }
  }
  return ret;
}

} }
