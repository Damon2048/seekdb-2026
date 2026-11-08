/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL_RESV
#include "sql/resolver/dml/ob_del_upd_resolver.h"
#include "sql/resolver/ddl/ai_column_resolver.h"
#include "sql/resolver/dml/ob_default_value_utils.h"
#include "sql/resolver/expr/ob_raw_expr_util.h"
#include "sql/session/ob_sql_session_info.h"

namespace oceanbase { namespace sql {
using namespace common;
using namespace share;
using namespace share::schema;

int ObDelUpdResolver::resolve_ai_invalidation(ObIArray<ObTableAssignment> &assigns)
{
  int ret = OB_SUCCESS;
  const auto build_change = [&](const ObAssignment &input, const ObColumnSchemaV2 &input_column,
                                ObRawExpr *&changed) -> int {
    int ret = OB_SUCCESS;
    ObSEArray<ObQualifiedName, 2> references;
    const bool binary = input_column.is_string_type()
        || is_lob_storage(input_column.get_data_type()) || input_column.is_json();
    // Model input changes are byte-sensitive even under a case/accent-insensitive collation.
    const ObString comparison = binary
        ? ObString("NOT(CAST(ai_old AS BINARY)<=>CAST(ai_new AS BINARY))")
        : ObString("NOT(ai_old<=>ai_new)");
    if (OB_FAIL(ObRawExprUtils::build_generated_column_expr(comparison, *params_.expr_factory_,
        *session_info_, changed, references, nullptr, nullptr, schema_checker_, ObResolverUtils::DISABLE_CHECK))) {}
    for (int64_t r = 0; OB_SUCC(ret) && r < references.count(); ++r) {
      auto &reference = references.at(r);
      ObRawExpr *value = reference.col_name_ == ObString("ai_old")
          ? static_cast<ObRawExpr *>(input.column_expr_) : input.expr_;
      ret = ObRawExprUtils::replace_ref_column(changed, reference.ref_expr_, value);
    }
    return ret;
  };
  for (int64_t t = 0; OB_SUCC(ret) && t < assigns.count(); ++t) {
    TableItem *table = get_stmt()->get_table_item_by_id(assigns.at(t).table_id_);
    const ObTableSchema *schema = nullptr;
    if (OB_ISNULL(table)) { ret = OB_ERR_UNEXPECTED; }
    else if (OB_FAIL(schema_checker_->get_table_schema(table->get_base_table_item().ref_id_, schema))) {}
    else if (OB_ISNULL(schema)) { ret = OB_ERR_UNEXPECTED; }
    else if (schema->get_column_schema(AiColumnResolver::STATE_COLUMN) == nullptr
        || !schema->get_column_schema(AiColumnResolver::STATE_COLUMN)->is_ai_state_column()) { continue; }
    if (OB_FAIL(ret)) { break; }
    ObRawExpr *queue = nullptr;
    ColumnItem *state_item = nullptr;
    bool invalidated = false;
    if (OB_FAIL(resolve_basic_column_item(*table, ObString(AiColumnResolver::STATE_COLUMN), true, state_item))) {}
    else { queue = state_item->expr_; }
    // Materialize implicit timestamp changes before collecting AI dependencies.
    // Comparing explicit assignments first preserves no-op UPDATE behavior.
    const int64_t explicit_count = assigns.at(t).assignments_.count();
    for (auto it = schema->column_begin(); OB_SUCC(ret) && it != schema->column_end(); ++it) {
      const ObColumnSchemaV2 &timestamp = **it;
      if (!timestamp.is_on_update_current_timestamp()) { continue; }
      bool assigned = false;
      if (OB_FAIL(ObResolverUtils::check_whether_assigned(get_stmt(), assigns.at(t).assignments_,
          table->table_id_, timestamp.get_column_id(), assigned))) { break; }
      if (assigned) { continue; }
      ObSEArray<ObRawExpr *, 4> changes;
      for (int64_t a = 0; OB_SUCC(ret) && a < explicit_count; ++a) {
        const ObAssignment &input = assigns.at(t).assignments_.at(a);
        const ObColumnSchemaV2 *input_column = schema->get_column_schema(input.column_expr_->get_column_id());
        ObRawExpr *changed = nullptr;
        if (OB_ISNULL(input_column)) { ret = OB_ERR_UNEXPECTED; }
        else if (OB_FAIL(build_change(input, *input_column, changed))) {}
        else { ret = changes.push_back(changed); }
      }
      ColumnItem *item = nullptr;
      ObRawExpr *condition = nullptr, *now = nullptr;
      ObAssignment assignment;
      ObDefaultValueUtils defaults(get_stmt(), &params_, this);
      if (OB_FAIL(ret)) {}
      else if (OB_FAIL(resolve_basic_column_item(*table, timestamp.get_column_name_str(), true, item))) {}
      else if (OB_FAIL(ObRawExprUtils::build_or_exprs(*params_.expr_factory_, changes, condition))) {}
      else if (OB_FAIL(defaults.build_now_expr(item, now))) {}
      else if (OB_FAIL(ObRawExprUtils::build_case_when_expr(*params_.expr_factory_, condition,
          now, item->expr_, assignment.expr_))) {}
      else if (OB_FAIL(assignment.expr_->formalize(session_info_))) {}
      else if (OB_FAIL(ObRawExprUtils::build_column_conv_expr(*params_.expr_factory_, *allocator_,
          *item->expr_, assignment.expr_, session_info_))) {}
      else {
        item->expr_->set_result_flag(ON_UPDATE_NOW_FLAG);
        assignment.column_expr_ = item->expr_;
        assignment.is_implicit_ = true;
        ret = assigns.at(t).assignments_.push_back(assignment);
      }
    }
    const int64_t input_count = assigns.at(t).assignments_.count();
    for (auto it = schema->column_begin(); OB_SUCC(ret) && it != schema->column_end(); ++it) {
      const ObColumnSchemaV2 *column = *it;
      if (!column->is_ai_column()) { continue; }
      AiColumnInfo info;
      ObSEArray<ObRawExpr *, 4> changes;
      if (OB_FAIL(info.decode(*allocator_, column->get_ai_column_info()))) { break; }
      for (int64_t a = 0; OB_SUCC(ret) && a < input_count; ++a) {
        const ObAssignment &input = assigns.at(t).assignments_.at(a);
        const uint64_t id = input.column_expr_->get_column_id();
        const ObColumnSchemaV2 *input_column = schema->get_column_schema(id);
        bool dependency = input_column != nullptr && input_column->is_rowkey_column();
        for (int64_t d = 0; !dependency && d < info.dependencies_.count(); ++d) {
          dependency = info.dependencies_.at(d) == id;
        }
        if (dependency) {
          ObRawExpr *changed = nullptr;
          if (OB_ISNULL(input_column)) { ret = OB_ERR_UNEXPECTED; }
          else { ret = build_change(input, *input_column, changed); }
          if (OB_SUCC(ret)) { ret = changes.push_back(changed); }
        }
      }
      if (OB_FAIL(ret) || changes.empty()) { continue; }
      ObRawExpr *condition = nullptr, *null_value = nullptr;
      if (OB_FAIL(ObRawExprUtils::build_or_exprs(*params_.expr_factory_, changes, condition))) {}
      else if (OB_FAIL(ObRawExprUtils::build_null_expr(*params_.expr_factory_, null_value))) {}
      // Native assignments maintain normal and vector indexes in the same transaction.
      for (int64_t c = 0; OB_SUCC(ret) && c < 2; ++c) {
        ColumnItem *item = nullptr;
        const ObString &name = c == 0 ? column->get_column_name_str() : info.stage_name_;
        ObAssignment assignment;
        if (OB_FAIL(resolve_basic_column_item(*table, name, true, item))) {}
        else if (OB_FAIL(ObRawExprUtils::build_case_when_expr(*params_.expr_factory_, condition,
            null_value, item->expr_, assignment.expr_))) {}
        else if (OB_FAIL(assignment.expr_->formalize(session_info_))) {}
        else if (OB_FAIL(ObRawExprUtils::build_column_conv_expr(*params_.expr_factory_, *allocator_,
            *item->expr_, assignment.expr_, session_info_))) {}
        else {
          assignment.column_expr_ = item->expr_;
          assignment.is_implicit_ = true;
          ret = assigns.at(t).assignments_.push_back(assignment);
        }
      }
      if (OB_SUCC(ret)) {
        // Missing column entries mean PENDING, independent of the output's NULLness.
        ObSqlString text;
        ObRawExpr *removed = nullptr, *next_queue = nullptr;
        ObSEArray<ObQualifiedName, 1> references;
        if (OB_FAIL(text.append_fmt("JSON_REMOVE(COALESCE(ai_queue,JSON_OBJECT()),'$.owner','$.lease','$.eligible_us','$.request_id','$.columns.\"%lu\"')", column->get_column_id()))) {}
        else if (OB_FAIL(ObRawExprUtils::build_generated_column_expr(text.string(), *params_.expr_factory_,
            *session_info_, removed, references, nullptr, nullptr, schema_checker_, ObResolverUtils::DISABLE_CHECK))) {}
        else if (references.count() != 1) { ret = OB_ERR_UNEXPECTED; }
        else if (OB_FAIL(ObRawExprUtils::replace_ref_column(removed, references.at(0).ref_expr_, queue))) {}
        else if (OB_FAIL(ObRawExprUtils::build_case_when_expr(*params_.expr_factory_, condition, removed, queue, next_queue))) {}
        else { queue = next_queue; invalidated = true; }
      }
    }
    if (OB_SUCC(ret) && invalidated) {
      ObAssignment assignment;
      assignment.column_expr_ = state_item->expr_;
      assignment.expr_ = queue;
      assignment.is_implicit_ = true;
      if (OB_FAIL(queue->formalize(session_info_))) {}
      else if (OB_FAIL(ObRawExprUtils::build_column_conv_expr(*params_.expr_factory_, *allocator_,
          *state_item->expr_, assignment.expr_, session_info_))) {}
      else { ret = assigns.at(t).assignments_.push_back(assignment); }
    }
  }
  return ret;
}

} }
