/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#define USING_LOG_PREFIX SQL_ENG
#include "sql/engine/basic/file_sql/file_scan_operator.h"

#include "sql/engine/basic/file_sql/file_scan_utils.h"
#include "sql/engine/basic/ob_function_table_op.h"
#include "sql/engine/basic/ob_select_into_op.h"
#include "sql/engine/expr/ob_expr_lob_utils.h"
#include "common/json_type/ob_json_tree.h"
#include "share/ob_lob_access_utils.h"
#include "sql/engine/ob_exec_context.h"
#include "sql/engine/ob_physical_plan.h"
#include "sql/resolver/dml/file_sql_resolver.h"

namespace oceanbase
{
namespace sql
{
using namespace common;
struct FileScanState {
  file_sql::ScanSpec spec;
  file_sql::FileReader reader;
  std::string root, error;
  std::vector<file_sql::Cell> row;
  std::vector<std::vector<file_sql::Cell>> batch;
};
void destroy_file_state(FileScanState *&state)
{
  delete state;
  state = nullptr;
}
int check_file_state(FileScanState *state)
{
  return state ? file_sql_report(state->reader.validate(), state->reader.error()) : OB_SUCCESS;
}
int rescan_file_state(FileScanState *state)
{
  return state ? file_sql_report(state->reader.rewind(), state->reader.error()) : OB_ERR_UNEXPECTED;
}
int ObFunctionTableOp::open_file_sql()
try
{
  int ret = OB_SUCCESS;
  destroy_file_state(file_scan_);
  file_scan_ = new (std::nothrow) FileScanState;
  if (!file_scan_) {
    return OB_ALLOCATE_MEMORY_FAILED;
  }
  auto &state = *file_scan_;
  ObDatum *datum = nullptr;
  if (OB_FAIL(file_sql_security(*ctx_.get_my_session(), ctx_.get_allocator(), state.root))) {
  } else if (OB_FAIL(MY_SPEC.value_expr_->eval(eval_ctx_, datum))) {
  } else if (datum->is_null()) {
    ret = OB_ERR_UNEXPECTED;
  } else {
    auto value = datum->get_string();
    if (OB_FAIL(file_sql::ScanSpec::decode(value.ptr(), value.length(), state.spec, state.error))) {
    } else {
      std::vector<size_t> projection;
      for (auto id : MY_SPEC.file_column_ids_) {
        projection.push_back(id);
      }
      ret = state.reader.open(state.spec, state.root, projection);
      state.error = state.reader.error();
    }
  }
  return OB_FAIL(ret) ? file_sql_report(ret, state.error) : ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObFunctionTableOp::next_file_sql()
try
{
  clear_evaluated_flag();
  auto &state = *file_scan_;
  int ret = ctx_.check_status();
  if (OB_SUCC(ret)) {
    ret = state.reader.next(state.row);
  }
  for (int64_t i = 0; OB_SUCC(ret) && i < MY_SPEC.column_exprs_.count(); ++i) {
    ObObj value;
    auto *expr = MY_SPEC.column_exprs_.at(i);
    auto kind = state.spec.columns.at(MY_SPEC.file_column_ids_.at(i)).kind;
    if (OB_FAIL(file_sql::to_object(state.row.at(i), kind, value, state.error))) {
    } else if (OB_FAIL(
                   expr->locate_datum_for_write(eval_ctx_).from_obj(value, expr->obj_datum_map_))) {
    } else {
      expr->set_evaluated_projected(eval_ctx_);
    }
  }
  return ret == OB_SUCCESS || ret == OB_ITER_END
             ? ret
             : file_sql_report(ret, state.error.empty() ? state.reader.error() : state.error);
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObFunctionTableOp::batch_file_sql(int64_t max_rows)
try
{
  clear_evaluated_flag();
  clear_datum_eval_flag();
  brs_.skip_->reset(MY_SPEC.max_batch_size_);
  brs_.size_ = 0;
  brs_.end_ = false;
  auto &state = *file_scan_;
  state.batch.clear();
  size_t bytes = 0;
  int ret = ctx_.check_status();
  int64_t count = std::min<int64_t>(max_rows, std::max<int64_t>(1, MY_SPEC.max_batch_size_));
  for (int64_t i = 0; OB_SUCC(ret) && i < count; ++i) {
    std::vector<file_sql::Cell> row;
    ret = state.reader.next(row);
    if (ret == OB_ITER_END) {
      ret = OB_SUCCESS;
      brs_.end_ = true;
      break;
    }
    if (OB_FAIL(ret)) {
      break;
    }
    for (const auto &c : row) {
      bytes += c.text.size() + sizeof(c);
    }
    state.batch.push_back(std::move(row));
    if (bytes >= file_sql::MAX_WORKING_SET / 2) {
      break;
    }
  }
  brs_.size_ = state.batch.size();
  for (int64_t c = 0; OB_SUCC(ret) && c < MY_SPEC.column_exprs_.count(); ++c) {
    auto *expr = MY_SPEC.column_exprs_.at(c);
    auto *datums = expr->locate_datums_for_update(eval_ctx_, brs_.size_);
    auto kind = state.spec.columns.at(MY_SPEC.file_column_ids_.at(c)).kind;
    for (int64_t r = 0; OB_SUCC(ret) && r < brs_.size_; ++r) {
      ObObj value;
      if (OB_FAIL(file_sql::to_object(state.batch[r][c], kind, value, state.error))) {
      } else {
        ret = datums[expr->is_batch_result() ? r : 0].from_obj(value, expr->obj_datum_map_);
      }
    }
    if (OB_SUCC(ret)) {
      expr->set_evaluated_projected(eval_ctx_);
    }
  }
  return OB_FAIL(ret)
             ? file_sql_report(ret, state.error.empty() ? state.reader.error() : state.error)
             : ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObFunctionTableOp::inner_get_next_batch(int64_t max_rows)
{
  if (MY_SPEC.file_sql_) {
    return batch_file_sql(max_rows);
  }
  // Existing stream functions are row operators; no vector path is introduced for them.
  return OB_NOT_SUPPORTED;
}

struct FileCopyState {
  file_sql::ScanSpec spec;
  common::ObArenaAllocator row_allocator{"FileSqlCopy"};
  file_sql::CsvWriter writer;
  std::string error, root;
  bool done = false;
  int64_t rows = 0;
};
void destroy_file_copy(FileCopyState *&state)
{
  delete state;
  state = nullptr;
}
int ObSelectIntoOp::open_file_copy()
try
{
  destroy_file_copy(file_copy_);
  file_copy_ = new (std::nothrow) FileCopyState;
  if (!file_copy_) {
    return OB_ALLOCATE_MEMORY_FAILED;
  }
  auto &state = *file_copy_;
  int ret = file_sql_security(*ctx_.get_my_session(), ctx_.get_allocator(), state.root);
  const auto &data = MY_SPEC.external_properties_.str_;
  if (OB_SUCC(ret)) {
    ret = file_sql::ScanSpec::decode(data.ptr(), data.length(), state.spec, state.error);
  }
  if (OB_SUCC(ret)) {
    ret = state.writer.open(state.spec, state.root);
    state.error = state.writer.error();
  }
  return OB_FAIL(ret) ? file_sql_report(ret, state.error) : ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObSelectIntoOp::finish_file_copy()
try
{
  if (file_copy_ == nullptr || !file_copy_->done) { return OB_SUCCESS; }
  int ret = ctx_.check_status();
  if (OB_SUCC(ret)) {
    ret = file_sql_check_sources(ctx_, ctx_.get_physical_plan_ctx()->get_phy_plan()->get_file_sql_sources());
  }
  if (OB_SUCC(ret)) {
    ret = file_sql_security(*ctx_.get_my_session(), ctx_.get_allocator(), file_copy_->root);
  }
  if (OB_SUCC(ret)) {
    ret = file_copy_->writer.finish(file_copy_->root);
    if (OB_FAIL(ret)) { ret = file_sql_report(ret, file_copy_->writer.error()); }
  }
  return ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObSelectIntoOp::write_file_copy_row()
try
{
  auto &state = *file_copy_;
  state.row_allocator.reuse();
  std::vector<file_sql::Cell> cells;
  size_t row_bytes = 0;
  std::string value;
  int ret = OB_SUCCESS;
  for (auto *expr : MY_SPEC.select_exprs_) {
    if (OB_FAIL(ret)) {
      break;
    }
    ObDatum *datum = nullptr;
    file_sql::Cell cell;
    if (OB_FAIL(expr->eval(eval_ctx_, datum))) {
    } else if (!datum->is_null()) {
      cell.is_null = false;
      ObObj object;
      if (OB_FAIL(datum->to_obj(object, expr->obj_meta_))) {
      } else if (object.is_string_type() || object.is_json()) {
        ObString text;
        ObTextStringIter iter(object);
        int64_t bytes = 0;
        if (OB_FAIL(ObTextStringHelper::build_text_iter(iter, ctx_, &state.row_allocator))) {
        } else if (OB_FAIL(iter.get_byte_len(bytes))) {
        } else if (bytes < 0 || bytes > int64_t(file_sql::MAX_FIELD)) {
          ret = OB_SIZE_OVERFLOW;
        } else if (OB_FAIL(iter.get_full_data(text))) {
        } else if (object.is_json()) {
          ObIJsonBase *json = nullptr;
          ObJsonBuffer output(&state.row_allocator);
          if (OB_FAIL(ObJsonBaseFactory::get_json_base(&state.row_allocator, text,
              ObJsonInType::JSON_BIN, ObJsonInType::JSON_TREE, json))) {
          } else if (OB_FAIL(json->print(output, false))) {
          } else if (output.length() > int64_t(file_sql::MAX_FIELD)) {
            ret = OB_SIZE_OVERFLOW;
          } else {
            cell.text.assign(output.ptr(), output.length());
          }
        } else {
          cell.text.assign(text.ptr(), text.length());
        }
      } else {
        char buffer[256];
        int64_t pos = 0;
        if (OB_FAIL(object.print_plain_str_literal(buffer, sizeof(buffer), pos))) {
        } else {
          cell.text.assign(buffer, pos);
        }
      }
    }
    if (OB_SUCC(ret)) {
      row_bytes += cell.text.size() + sizeof(cell);
      if (row_bytes > file_sql::MAX_RECORD) { ret = OB_SIZE_OVERFLOW; break; }
      cells.push_back(std::move(cell));
    }
  }
  if (OB_SUCC(ret)) {
    ret = state.writer.row(cells);
    if (OB_SUCC(ret)) {
      ++state.rows;
    }
  }
  return OB_FAIL(ret) ? file_sql_report(ret, state.writer.error()) : ret;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
int ObSelectIntoOp::run_file_copy(bool batch, int64_t max_rows)
try
{
  auto &state = *file_copy_;
  if (state.done) {
    if (batch) {
      brs_.size_ = 0;
      brs_.end_ = true;
      return OB_SUCCESS;
    }
    return OB_ITER_END;
  }
  int ret = OB_SUCCESS;
  if (batch) {
    const ObBatchRows *rows = nullptr;
    bool end = false;
    ObEvalCtx::BatchInfoScopeGuard guard(eval_ctx_);
    while (OB_SUCC(ret) && !end) {
      if (OB_FAIL(ctx_.check_status())) {
      } else if (OB_FAIL(child_->get_next_batch(max_rows, rows))) {
      } else {
        guard.set_batch_size(rows->size_);
        for (int64_t i = 0; OB_SUCC(ret) && i < rows->size_; ++i) {
          if (rows->skip_->at(i)) {
            continue;
          }
          guard.set_batch_idx(i);
          ret = write_file_copy_row();
        }
        end = rows->end_;
      }
    }
  } else {
    while (OB_SUCC(ret)) {
      if (OB_FAIL(ctx_.check_status())) {
      } else if (OB_FAIL(child_->get_next_row())) {
        if (ret == OB_ITER_END) {
          ret = OB_SUCCESS;
          break;
        }
      } else {
        ret = write_file_copy_row();
      }
    }
  }
  if (OB_SUCC(ret)) {
    state.done = true;
    ctx_.get_physical_plan_ctx()->set_affected_rows(state.rows);
  }
  if (OB_FAIL(ret)) {
    destroy_file_copy(file_copy_);
    return ret;
  }
  if (batch) {
    brs_.size_ = 0;
    brs_.end_ = true;
    return OB_SUCCESS;
  }
  return OB_ITER_END;
}
catch (const std::bad_alloc &)
{
  return OB_ALLOCATE_MEMORY_FAILED;
}
}  // namespace sql
}  // namespace oceanbase
