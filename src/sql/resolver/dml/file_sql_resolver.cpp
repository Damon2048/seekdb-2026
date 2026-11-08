/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL_RESV
#include "sql/resolver/dml/file_sql_resolver.h"

#include <map>
#include <set>

#include "share/ob_server_struct.h"
#include "share/schema/ob_schema_utils.h"
#include "sql/engine/basic/file_sql/file_scan_utils.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/parser/ob_parser.h"
#include "sql/resolver/dml/ob_dml_resolver.h"
#include "sql/resolver/dml/ob_select_stmt.h"
#include "sql/resolver/expr/ob_raw_expr_util.h"
#include "sql/resolver/ob_resolver.h"
#include "sql/session/ob_sql_session_info.h"

namespace oceanbase
{
namespace sql
{
using namespace common;
using namespace share;
namespace
{
std::string string(const ObString &value)
{
  return std::string(value.ptr(), value.length());
}
std::string node_text(const ParseNode *node)
{
  return node == nullptr ? std::string() : std::string(node->str_value_, node->str_len_);
}
std::string lowercase(std::string s)
{
  for (char &c : s) {
    if (c >= 'A' && c <= 'Z') {
      c += 'a' - 'A';
    }
  }
  return s;
}
const ParseNode *identifier_node(const ParseNode *node)
{
  if (node && node->type_ == T_COLUMN_REF && node->num_child_ == 3 &&
      node->children_[0] == nullptr && node->children_[1] == nullptr) {
    return node->children_[2];
  }
  return node;
}
int option(const std::string &key, const ParseNode *value, file_sql::Options &options, bool copy,
           std::string &error)
{
  int ret = OB_SUCCESS;
  std::string text;
  bool boolean = false;
  int64_t integer = 0;
  if (value == nullptr) {
    boolean = true;
    text = "true";
  } else if (value->type_ == T_VARCHAR) {
    text = node_text(value);
  } else if (value->type_ == T_BOOL) {
    boolean = value->value_ != 0;
    text = boolean ? "true" : "false";
  } else if (value->type_ == T_INT) {
    integer = value->value_;
    text = std::to_string(integer);
  } else if (value->type_ == T_OP_NEG && value->num_child_ == 1 && value->children_[0] &&
             value->children_[0]->type_ == T_INT) {
    integer = -value->children_[0]->value_;
    text = std::to_string(integer);
  } else if (copy && key == "format") {
    text = node_text(identifier_node(value));
  } else {
    error = "file SQL options must be literal constants";
    return OB_INVALID_ARGUMENT;
  }
  if (key == "header") {
    auto t = lowercase(text);
    if (t == "true" || t == "1") {
      options.header = true;
    } else if (t == "false" || t == "0") {
      options.header = false;
    } else {
      ret = OB_INVALID_ARGUMENT;
      error = "header must be TRUE or FALSE";
    }
  } else if (key == "delimiter" || key == "delim" || key == "sep") {
    if (text.size() != 1) {
      ret = OB_INVALID_ARGUMENT;
      error = "delimiter must be one ASCII byte";
    } else {
      options.delimiter = text[0];
    }
  } else if (key == "quote" || key == "escape") {
    if (text.size() > 1) {
      ret = OB_INVALID_ARGUMENT;
      error = "quote/escape must be zero or one ASCII byte";
    } else {
      (key == "quote" ? options.quote : options.escape) = text.empty() ? 0 : text[0];
    }
  } else if (key == "nullstr" || key == "null" || key == "null_text") {
    options.null_text = text;
  } else if (key == "sample_size") {
    if (copy || text != "-1") {
      ret = OB_NOT_SUPPORTED;
      error = "sample_size only supports -1 (full schema inference)";
    }
  } else if (key == "format") {
    if (!copy || lowercase(text) != "csv") {
      ret = OB_INVALID_ARGUMENT;
      error = "COPY only supports FORMAT CSV";
    }
  } else {
    ret = OB_INVALID_ARGUMENT;
    error = "unknown file SQL option: " + key;
  }
  return ret;
}
int options(const ParseNode *args, int begin, file_sql::Options &out,
            file_sql::Format format, std::string &error)
{
  std::set<std::string> seen;
  for (int64_t i = begin; args && i < args->num_child_; ++i) {
    const ParseNode *node = args->children_[i];
    if (!node || node->num_child_ != 2 ||
        (node->type_ != T_OP_EQ && node->type_ != T_FILE_SQL_OPTION)) {
      error = "expected a named file SQL argument";
      return OB_INVALID_ARGUMENT;
    }
    const ParseNode *key = identifier_node(node->children_[0]);
    if (!key || key->type_ != T_IDENT) {
      error = "invalid file SQL option name";
      return OB_INVALID_ARGUMENT;
    }
    std::string name = lowercase(node_text(key));
    if (name == "delim" || name == "sep") {
      name = "delimiter";
    }
    if (name == "null" || name == "null_text") {
      name = "nullstr";
    }
    if (!seen.insert(name).second) {
      error = "duplicate file SQL option: " + name;
      return OB_INVALID_ARGUMENT;
    }
    const auto *value = node->children_[1];
    if (name == "format" && format == file_sql::Format::JSONL) {
      if (value == nullptr || value->type_ != T_VARCHAR ||
          lowercase(node_text(value)) != "newline_delimited") {
        error = "read_json only supports format='newline_delimited'";
        return OB_NOT_SUPPORTED;
      }
      continue;
    }
    int ret = option(name, value, out, format == file_sql::Format::COPY, error);
    if (ret != OB_SUCCESS) {
      return ret;
    }
  }
  return OB_SUCCESS;
}
int descriptor(ObIAllocator &allocator, const file_sql::ScanSpec &spec, ObString &value)
{
  auto encoded = spec.encode();
  return ob_write_string(allocator, ObString(encoded.size(), encoded.data()), value);
}
int parse_select(ObResolverParams &params, const ObString &text, ObStmt *&stmt)
{
  ObParser parser(*params.allocator_, params.session_info_->get_sql_mode(),
                  params.session_info_->get_charsets4parser());
  ParseResult result;
  int ret = parser.parse(text, result);
  if (OB_SUCC(ret)) {
    if (!result.result_tree_ || result.result_tree_->num_child_ != 1) {
      ret = OB_ERR_UNEXPECTED;
    } else {
      ObResolver resolver(params);
      ret = resolver.resolve(ObResolver::IS_NOT_PREPARED_STMT, *result.result_tree_->children_[0],
                             stmt);
    }
  }
  return ret;
}
int quoted_name(ObSqlString &out, const ParseNode *node)
{
  int ret = out.append("`");
  std::string name = node_text(node);
  for (char c : name) {
    if (OB_SUCC(ret)) {
      ret = out.append(c == '`' ? "``" : std::string(1, c).c_str());
    }
  }
  return OB_SUCC(ret) ? out.append("`") : ret;
}
}  // namespace
int file_sql_report(int ret, const std::string &error)
try
{
  if (ret == OB_SUCCESS || ret == OB_ITER_END) {
    return ret;
  }
  if (ret == OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS) {
    LOG_USER_ERROR(OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS);
  } else if (ret == OB_FILE_ALREADY_EXIST) {
    LOG_USER_ERROR(OB_FILE_ALREADY_EXIST);
  } else if (ret == OB_NOT_SUPPORTED) {
    LOG_USER_ERROR(OB_NOT_SUPPORTED, error.c_str());
  } else if (ret == OB_INVALID_DATA || ret == OB_INVALID_ARGUMENT || ret == OB_SIZE_OVERFLOW) {
    std::string message = "file SQL: " + error;
    LOG_USER_ERROR(OB_ERR_UNEXPECTED, message.c_str());
    ret = OB_ERR_UNEXPECTED;
  }
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int file_sql_security(ObSQLSessionInfo &session, ObIAllocator &allocator, std::string &root)
try
{
  int ret = OB_SUCCESS;
  bool enabled = false;
  ObString secure;
  if (OB_FAIL(session.get_sys_variable(SYS_VAR_ENABLE_FILE_SQL, enabled))) {
  } else if (!enabled) {
    return file_sql_report(OB_NOT_SUPPORTED, "file SQL: enable_file_sql is OFF");
  } else if (GCTX.schema_service_ == nullptr) {
    ret = OB_ERR_UNEXPECTED;
  } else if (OB_FAIL(schema::ObSchemaUtils::get_runtime_varchar_variable(
                 *GCTX.schema_service_, SYS_VAR_SECURE_FILE_PRIV, allocator, secure))) {
  } else {
    root = string(secure);
    if (root.empty() || 0 == secure.case_compare("NULL")) {
      ret = OB_ERR_NO_PRIV_DIRECT_PATH_ACCESS;
    }
  }
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int file_sql_check_sources(ObExecContext &context, const ObIArray<ObString> &sources)
try
{
  if (sources.empty()) {
    return OB_SUCCESS;
  }
  int ret = OB_SUCCESS;
  std::string root, error;
  if (!context.get_my_session()) {
    return OB_ERR_UNEXPECTED;
  }
  if (OB_FAIL(file_sql_security(*context.get_my_session(), context.get_allocator(), root))) {
    return ret;
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < sources.count(); ++i) {
    file_sql::ScanSpec spec;
    const auto &data = sources.at(i);
    if (OB_FAIL(file_sql::ScanSpec::decode(data.ptr(), data.length(), spec, error))) {
    } else if (spec.format != file_sql::Format::COPY) {
      ret = file_sql::verify(spec, root, error);
    }
    if (OB_FAIL(ret)) {
      ret = file_sql_report(ret, error);
    }
  }
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObDMLResolver::resolve_file_sql_table(const ParseNode &node, TableItem *&table)
try
{
  int ret = OB_SUCCESS;
  std::string root, error;
  if (OB_FAIL(file_sql_security(*session_info_, *allocator_, root))) {
    return ret;
  }
  if (node.num_child_ != 3 || !node.children_[0] || !node.children_[1] ||
      node.children_[1]->num_child_ < 1) {
    return OB_INVALID_ARGUMENT;
  }
  const ParseNode *args = node.children_[1];
  const ParseNode *path = args->children_[0];
  if (!path || path->type_ != T_VARCHAR) {
    return file_sql_report(OB_INVALID_ARGUMENT, "file path must be a literal string");
  }
  file_sql::ScanSpec spec;
  spec.format = file_sql::Format(node.children_[0]->value_);
  spec.path = node_text(path);
  if (OB_FAIL(options(args, 1, spec.options, spec.format, error))) {
    return file_sql_report(ret, error);
  }
  if (spec.format != file_sql::Format::CSV) {
    for (int64_t i = 1; i < args->num_child_; ++i) {
      auto key = lowercase(node_text(identifier_node(args->children_[i]->children_[0])));
      if (key != "sample_size" && !(key == "format" && spec.format == file_sql::Format::JSONL)) {
        return file_sql_report(OB_INVALID_ARGUMENT, "unsupported option for this file reader");
      }
    }
  }
  if (spec.format != file_sql::Format::GLOB &&
      spec.path.find_first_of("*?[") != std::string::npos) {
    std::vector<std::string> files;
    if (OB_FAIL(file_sql::discover(spec.path, root, files, error))) {
      return file_sql_report(ret, error);
    }
    if (files.size() != 1) {
      return file_sql_report(OB_INVALID_ARGUMENT,
                             "read_* requires exactly one file; use glob() to discover files");
    }
    spec.path = files.front();
  }
  if (OB_FAIL(file_sql::infer(spec, root, error, [] { return THIS_WORKER.check_status(); }))) {
    return file_sql_report(ret, error);
  }
  ObString encoded;
  ObConstRawExpr *value = nullptr;
  ObDMLStmt *stmt = get_stmt();
  if (OB_FAIL(descriptor(*allocator_, spec, encoded))) {
  } else if (OB_FAIL(ObRawExprUtils::build_const_string_expr(*params_.expr_factory_, ObVarcharType,
                                                             encoded, CS_TYPE_BINARY, value))) {
  } else if ((table = stmt->create_table_item(*allocator_)) == nullptr) {
    ret = OB_ALLOCATE_MEMORY_FAILED;
  } else {
    table->table_id_ = generate_table_id();
    table->type_ = TableItem::FUNCTION_TABLE;
    table->file_sql_ = true;
    table->is_system_table_ = false;
    table->function_table_expr_ = value;
    if (node.children_[2]) {
      table->alias_name_ = ObString(node.children_[2]->str_len_, node.children_[2]->str_value_);
      table->table_name_ = table->alias_name_;
    } else {
      const char *name = spec.format == file_sql::Format::CSV       ? "read_csv"
                         : spec.format == file_sql::Format::JSONL   ? "read_json"
                         : spec.format == file_sql::Format::PARQUET ? "read_parquet"
                                                                    : "glob";
      table->table_name_ = name;
    }
    if (OB_FAIL(stmt->add_table_item(session_info_, table))) {
    } else if (OB_FAIL(stmt->get_query_ctx()->file_sql_sources_.push_back(encoded))) {
    } else {
      stmt->get_query_ctx()->disable_udf_parallel_ = true;
      ObSEArray<ColumnItem, 8> columns;
      ret = resolve_file_sql_columns(*table, columns);
    }
  }
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObDMLResolver::resolve_file_sql_columns(const TableItem &table, ObIArray<ColumnItem> &out)
try
{
  int ret = OB_SUCCESS;
  file_sql::ScanSpec spec;
  std::string error;
  const auto &obj = static_cast<ObConstRawExpr *>(table.function_table_expr_)->get_value();
  auto data = obj.get_string();
  if (OB_FAIL(file_sql::ScanSpec::decode(data.ptr(), data.length(), spec, error))) {
    return file_sql_report(ret, error);
  }
  for (size_t i = 0; OB_SUCC(ret) && i < spec.columns.size(); ++i) {
    uint64_t id = OB_APP_MIN_COLUMN_ID + i;
    ColumnItem *column = get_stmt()->get_column_item_by_id(table.table_id_, id);
    if (!column) {
      ObObjMeta meta;
      meta.set_type(file_sql::object_type(spec.columns[i].kind));
      meta.set_collation_type(meta.is_string_type() ? CS_TYPE_UTF8MB4_BIN : CS_TYPE_BINARY);
      meta.set_collation_level(meta.is_string_type() ? CS_LEVEL_IMPLICIT : meta.is_null() ? CS_LEVEL_IGNORABLE : CS_LEVEL_NUMERIC);
      ObAccuracy accuracy = ObAccuracy::MAX_ACCURACY[meta.get_type()];
      if (meta.get_type() == ObDoubleType) { accuracy.set_scale(-1); }
      if (meta.get_type() == ObDateTimeType) { accuracy.set_scale(spec.columns[i].scale); }
      if (meta.is_string_type()) {
        accuracy.set_length(std::max<uint32_t>(1, spec.columns[i].length));
      }
      ObString name;
      if (OB_FAIL(ob_write_string(
              *allocator_, ObString(spec.columns[i].name.size(), spec.columns[i].name.data()),
              name))) {
      } else {
        ret = resolve_function_table_column_item(table, meta, accuracy, name, id, column);
      }
    }
    if (OB_SUCC(ret)) {
      ret = out.push_back(*column);
    }
  }
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int resolve_file_sql_statement(ObResolverParams &params, const ParseNode &node, ObStmt *&stmt)
try
{
  // DESCRIBE of ordinary SQL retains its original EXPLAIN behavior.
  if (node.type_ == T_FILE_SQL_DESCRIBE) {
    std::vector<const ParseNode *> pending{node.children_[0]};
    bool file = false;
    while (!pending.empty() && !file) {
      const ParseNode *part = pending.back(); pending.pop_back();
      if (part == nullptr) { continue; }
      file = part->type_ == T_FILE_SQL_TABLE;
      for (int64_t i = 0; !file && i < part->num_child_; ++i) { pending.push_back(part->children_[i]); }
    }
    if (!file) {
      ParseNode explain{};
      ParseNode *children[5] = {nullptr, nullptr, nullptr, nullptr, node.children_[0]};
      explain.type_ = T_EXPLAIN; explain.num_child_ = 5; explain.children_ = children;
      ObResolver resolver(params);
      return resolver.resolve(ObResolver::IS_NOT_PREPARED_STMT, explain, stmt);
    }
  }
  int ret = OB_SUCCESS;
  std::string root, error;
  if (OB_FAIL(file_sql_security(*params.session_info_, *params.allocator_, root))) {
    return ret;
  }
  const ParseNode *source = node.children_[0];
  ObStmt *child = nullptr;
  if (source->type_ == T_SELECT) {
    ObResolver resolver(params);
    ret = resolver.resolve(ObResolver::IS_NOT_PREPARED_STMT, *source, child);
  } else if (node.type_ == T_FILE_SQL_COPY && source->type_ == T_RELATION_FACTOR) {
    ObSqlString sql;
    ret = sql.append("SELECT * FROM ");
    for (int i = 0; OB_SUCC(ret) && i < source->num_child_; ++i) {
      if (source->children_[i]) {
        if (i > 0 && source->children_[i - 1]) {
          ret = sql.append(".");
        }
        if (OB_SUCC(ret)) {
          ret = quoted_name(sql, source->children_[i]);
        }
      }
    }
    if (OB_SUCC(ret)) {
      ret = parse_select(params, sql.string(), child);
    }
  } else {
    ret = OB_INVALID_ARGUMENT;
  }
  if (OB_FAIL(ret)) {
    return ret;
  }
  if (!child || !child->is_select_stmt()) {
    return OB_INVALID_ARGUMENT;
  }
  auto *select = static_cast<ObSelectStmt *>(child);
  if (node.type_ == T_FILE_SQL_DESCRIBE) {
    ObSqlString sql;
    std::map<uint64_t, file_sql::ScanSpec> schemas;
    for (int64_t i = 0; OB_SUCC(ret) && i < select->get_select_item_size(); ++i) {
      const auto &item = select->get_select_item(i);
      const char *type = ob_obj_type_str(item.expr_->get_result_type().get_type());
      bool nullable = true;
      if (item.expr_->is_column_ref_expr()) {
        const auto *column = static_cast<const ObColumnRefRawExpr *>(item.expr_);
        const auto *table = select->get_table_item_by_id(column->get_table_id());
        if (table != nullptr && table->file_sql_) {
          auto inserted = schemas.try_emplace(table->table_id_);
          auto &schema = inserted.first->second;
          if (inserted.second) {
            const auto data = static_cast<const ObConstRawExpr *>(
                table->function_table_expr_)->get_value().get_string();
            if (OB_FAIL(file_sql::ScanSpec::decode(data.ptr(), data.length(), schema, error))) {
              return file_sql_report(ret, error);
            }
          }
          const auto index = column->get_column_id() - OB_APP_MIN_COLUMN_ID;
          if (index >= schema.columns.size()) {
            return OB_ERR_UNEXPECTED;
          }
          type = file_sql::type_name(schema.columns[index].kind);
          nullable = schema.columns[index].nullable || !select->get_joined_tables().empty();
        }
      }
      if (i) {
        ret = sql.append(" UNION ALL ");
      }
      if (OB_SUCC(ret)) {
        ret = sql.append("SELECT ");
      }
      if (OB_SUCC(ret)) {
        ret = sql_append_hex_escape_str(
            item.alias_name_.empty() ? item.expr_name_ : item.alias_name_, sql);
      }
      if (OB_SUCC(ret)) {
        ret = sql.append(" AS column_name,");
      }
      if (OB_SUCC(ret)) {
        ret = sql_append_hex_escape_str(ObString(type), sql);
      }
      if (OB_SUCC(ret)) {
        ret = sql.append_fmt(" AS column_type,'%s' AS `null`,NULL AS `key`,NULL AS `default`,NULL AS extra",
                             nullable ? "YES" : "NO");
      }
    }
    if (OB_SUCC(ret)) {
      ret = parse_select(params, sql.string(), stmt);
    }
    return ret;
  }
  if (select->has_select_into()) {
    return file_sql_report(OB_INVALID_ARGUMENT, "COPY source cannot already have INTO");
  }
  file_sql::ScanSpec spec;
  spec.format = file_sql::Format::COPY;
  spec.path = node_text(node.children_[1]);
  if (OB_FAIL(options(node.children_[2], 0, spec.options, spec.format, error))) {
    return file_sql_report(ret, error);
  }
  for (int64_t i = 0; i < select->get_select_item_size(); ++i) {
    const auto &item = select->get_select_item(i);
    spec.columns.push_back({string(item.alias_name_.empty() ? item.expr_name_ : item.alias_name_),
                            file_sql::Kind::VARCHAR, uint32_t(file_sql::MAX_FIELD)});
  }
  ObString encoded;
  if (OB_FAIL(descriptor(*params.allocator_, spec, encoded))) {
    return ret;
  }
  auto *into = OB_NEWx(ObSelectIntoItem, params.allocator_);
  if (!into) {
    return OB_ALLOCATE_MEMORY_FAILED;
  }
  into->into_type_ = T_INTO_OUTFILE;
  ObString owned_path;
  if (OB_FAIL(ob_write_string(*params.allocator_, ObString(spec.path.size(), spec.path.data()), owned_path))) {
    return ret;
  }
  into->outfile_name_.set_varchar(owned_path);
  into->external_properties_ = encoded;
  select->set_select_into(into);
  select->get_query_ctx()->disable_udf_parallel_ = true;
  if (OB_FAIL(select->get_query_ctx()->file_sql_sources_.push_back(encoded))) {
    return ret;
  }
  stmt = select;
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
}  // namespace sql
}  // namespace oceanbase
