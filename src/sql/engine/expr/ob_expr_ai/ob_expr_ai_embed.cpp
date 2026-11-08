/*
 * Copyright (c) 2025 OceanBase.
 *
 * Licensed under the Apache License, Version 2.0 (the "License");
 * you may not use this file except in compliance with the License.
 * You may obtain a copy of the License at
 *
 *     http://www.apache.org/licenses/LICENSE-2.0
 *
 * Unless required by applicable law or agreed to in writing, software
 * distributed under the License is distributed on an "AS IS" BASIS,
 * WITHOUT WARRANTIES OR CONDITIONS OF ANY KIND, either express or implied.
 * See the License for the specific language governing permissions and
 * limitations under the License.
 */

#define USING_LOG_PREFIX SQL_ENG
#include "ob_expr_ai_embed.h"
#include "query/ai/ai_column_context.h"
#include "query/ai/ob_ai_endpoint_resolver.h"
#include "share/rc/ob_server_runtime.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase 
{
namespace sql 
{
ObExprAIEmbed::ObExprAIEmbed(common::ObIAllocator &alloc)
    : ObFuncExprOperator(alloc, 
                        T_FUN_SYS_AI_EMBED, 
                        N_AI_EMBED, 
                        MORE_THAN_ZERO,
                        NOT_VALID_FOR_GENERATED_COL, 
                        NOT_ROW_DIMENSION) 
{
}

ObExprAIEmbed::~ObExprAIEmbed() 
{
}

int ObExprAIEmbed::calc_result_typeN(ObExprResType &type,
                                     ObExprResType *types_stack,
                                     int64_t param_num,
                                     common::ObExprTypeCtx &type_ctx) const 
{
  UNUSED(type_ctx);
  UNUSED(types_stack);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num > 3 || param_num < 2)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    types_stack[MODEL_IDX].set_calc_type(ObVarcharType);
    types_stack[MODEL_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    if (!ob_is_string_type(types_stack[CONTENT_IDX].get_type())) {
      types_stack[CONTENT_IDX].set_calc_type(ObVarcharType);
    }
    types_stack[CONTENT_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    if (param_num == 3) {
      if (ob_is_integer_type(types_stack[DIM_IDX].get_type())) {
        types_stack[DIM_IDX].set_calc_type(ObIntType);
        types_stack[DIM_IDX].set_precision(10);
        types_stack[DIM_IDX].set_scale(0);
      } else {
        ret = OB_INVALID_ARGUMENT;
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "ai_embed, dimension parameter must be an integer, not a decimal or float");
      }
    }
    type.set_varchar();
    // DDL interprets the length as characters; the result collation is UTF8MB4.
    type.set_length(OB_MAX_VARCHAR_LENGTH / 4);
    type.set_collation_type(CS_TYPE_UTF8MB4_BIN);
    type.set_collation_level(CS_LEVEL_COERCIBLE);
  }
  return ret;
}

static int make_embed_config(ObIAllocator &allocator, int64_t dimension, ObJsonObject *&config)
{
  int ret = OB_SUCCESS;
  config = nullptr;
  if (dimension > 0) {
    ObJsonInt *value = nullptr;
    if (OB_FAIL(ObAIFuncJsonUtils::get_json_object(allocator, config))
        || OB_FAIL(ObAIFuncJsonUtils::get_json_int(allocator, dimension, value))
        || OB_FAIL(config->add("dimensions", value))) {
      LOG_WARN("failed to create embedding config", K(ret));
    }
  }
  return ret;
}

int ObExprAIEmbed::eval_ai_embed(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res)
{
  int ret = OB_SUCCESS;
  ObDatum *model_arg = nullptr;
  ObDatum *content_arg = nullptr;
  ObDatum *dim_arg = nullptr;
  if (expr.arg_cnt_ == 3
      ? OB_FAIL(expr.eval_param_value(ctx, model_arg, content_arg, dim_arg))
      : OB_FAIL(expr.eval_param_value(ctx, model_arg, content_arg))) {
    LOG_WARN("failed to evaluate embedding arguments", K(ret));
  } else if (model_arg->is_null() || content_arg->is_null()) {
    res.set_null();
  } else if (OB_NOT_NULL(dim_arg) && (dim_arg->is_null() || dim_arg->get_int() <= 0)) {
    ret = OB_INVALID_ARGUMENT;
    LOG_USER_ERROR(OB_INVALID_ARGUMENT, "dimension must be a positive integer");
  } else {
    ObEvalCtx::TempAllocGuard guard(ctx);
    MultimodeAlloctor allocator(guard.get_allocator());
    ObString model_id;
    ObString content;
    ObAIFuncExprInfo *info = nullptr;
    share::ObAiModelEndpointInfo resolved_endpoint;
    query::ObIAiEndpointResolver *service =
        share::server_service<query::ObIAiEndpointResolver>();
    ObJsonObject *config = nullptr;
    if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *model_arg,
            expr.args_[MODEL_IDX]->datum_meta_, expr.args_[MODEL_IDX]->obj_meta_.has_lob_header(), model_id))
        || OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *content_arg,
            expr.args_[CONTENT_IDX]->datum_meta_, expr.args_[CONTENT_IDX]->obj_meta_.has_lob_header(), content))
        || OB_FAIL(make_embed_config(allocator, nullptr == dim_arg
            ? query::AiColumnExecutionGuard::embedding_dimension() : dim_arg->get_int(), config))
        || OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, model_id, info))) {
      LOG_WARN("failed to prepare embedding request", K(ret));
    } else if (OB_ISNULL(service)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(service->resolve_by_model_name(model_id, allocator, resolved_endpoint))) {
      LOG_WARN("failed to get embedding endpoint", K(ret));
    } else {
      ObAIFuncModel model(allocator, *info, resolved_endpoint);
      ObString result;
      if (OB_FAIL(model.call_dense_embedding(content, config, result))
          || OB_FAIL(ObAIFuncUtils::set_string_result(expr, ctx, res, result))) {
        LOG_WARN("failed to evaluate embedding", K(ret));
      }
    }
  }
  return ret;
}


int ObExprAIEmbed::eval_ai_embed_batch(const ObExpr &expr, ObEvalCtx &ctx,
                                      const ObBitVector &skip, int64_t batch_size)
{
  int ret = OB_SUCCESS;
  ObEvalCtx::BatchInfoScopeGuard batch_guard(ctx);
  batch_guard.set_batch_size(batch_size);
  for (int64_t i = 0; OB_SUCC(ret) && i < expr.arg_cnt_; ++i) {
    ret = expr.args_[i]->eval_batch(ctx, skip, batch_size);
  }
  ObEvalCtx::TempAllocGuard guard(ctx);
  MultimodeAlloctor allocator(guard.get_allocator());
  ObBitVector &flags = expr.get_evaluated_flags(ctx);
  ObDatum *result = expr.locate_batch_datums(ctx);
  ObArray<ObString> models;
  ObArray<ObString> contents;
  ObArray<int64_t> dimensions;
  ObArray<int64_t> row_ids;
  ObArray<bool> done;
  ObArray<ObString> outputs;
  ObArray<int64_t> null_rows;
  for (int64_t row = 0; OB_SUCC(ret) && row < batch_size; ++row) {
    if (skip.at(row) || flags.at(row)) {
      continue;
    }
    ObDatum *model = expr.args_[MODEL_IDX]->locate_expr_datumvector(ctx).at(row);
    ObDatum *content = expr.args_[CONTENT_IDX]->locate_expr_datumvector(ctx).at(row);
    ObDatum *dim = expr.arg_cnt_ > DIM_IDX
        ? expr.args_[DIM_IDX]->locate_expr_datumvector(ctx).at(row) : nullptr;
    ObString model_id;
    ObString text;
    int64_t dimension = query::AiColumnExecutionGuard::embedding_dimension();
    if (model->is_null() || content->is_null()) {
      ret = null_rows.push_back(row);
    } else if (OB_NOT_NULL(dim) && (dim->is_null() || (dimension = dim->get_int()) <= 0)) {
      ret = OB_INVALID_ARGUMENT;
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "dimension must be a positive integer");
    } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *model,
            expr.args_[MODEL_IDX]->datum_meta_, expr.args_[MODEL_IDX]->obj_meta_.has_lob_header(), model_id))
        || OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *content,
            expr.args_[CONTENT_IDX]->datum_meta_, expr.args_[CONTENT_IDX]->obj_meta_.has_lob_header(), text))) {
      LOG_WARN("failed to read embedding batch input", K(ret));
    } else if (model_id.empty() || text.empty()) {
      ret = OB_INVALID_ARGUMENT;
    } else if (OB_FAIL(models.push_back(model_id))
        || OB_FAIL(contents.push_back(text))
        || OB_FAIL(dimensions.push_back(dimension))
        || OB_FAIL(row_ids.push_back(row))
        || OB_FAIL(done.push_back(false))
        || OB_FAIL(outputs.push_back(ObString()))) {
      LOG_WARN("failed to collect embedding batch", K(ret));
    }
  }

  query::ObIAiEndpointResolver *resolver =
      share::server_service<query::ObIAiEndpointResolver>();
  for (int64_t first = 0; OB_SUCC(ret) && first < contents.count(); ++first) {
    if (done.at(first)) {
      continue;
    }
    ObArray<ObString> inputs;
    ObArray<int64_t> positions;
    for (int64_t i = first; OB_SUCC(ret) && i < contents.count(); ++i) {
      if (!done.at(i) && models.at(i) == models.at(first) && dimensions.at(i) == dimensions.at(first)) {
        if (OB_FAIL(inputs.push_back(contents.at(i))) || OB_FAIL(positions.push_back(i))) {
          LOG_WARN("failed to group embedding inputs", K(ret));
        } else {
          done.at(i) = true;
        }
      }
    }
    ObAIFuncExprInfo *info = nullptr;
    share::ObAiModelEndpointInfo endpoint;
    ObJsonObject *config = nullptr;
    if (OB_FAIL(ret)) {
    } else if (OB_ISNULL(resolver)) {
      ret = OB_ERR_UNEXPECTED;
    } else if (OB_FAIL(make_embed_config(allocator, dimensions.at(first), config))
        || OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, models.at(first), info))
        || OB_FAIL(resolver->resolve_by_model_name(models.at(first), allocator, endpoint))) {
      LOG_WARN("failed to resolve embedding batch", K(ret));
    } else {
      ObAIFuncModel model(allocator, *info, endpoint);
      ObArray<ObString> values;
      if (OB_FAIL(model.call_dense_embedding_vector_v2(inputs, config, values))) {
        LOG_WARN("failed to evaluate embedding batch", K(ret));
      } else if (values.count() != positions.count()) {
        ret = OB_INVALID_DATA;
      } else {
        for (int64_t i = 0; i < values.count(); ++i) {
          outputs.at(positions.at(i)) = values.at(i);
        }
      }
    }
  }
  // Keep input positions explicit: NULL/filtered rows never consume a response.
  // Do not publish flags or values until all model requests have succeeded.
  for (int64_t i = 0; OB_SUCC(ret) && i < row_ids.count(); ++i) {
    const int64_t row = row_ids.at(i);
    batch_guard.set_batch_idx(row);
    if (OB_FAIL(ObAIFuncUtils::set_string_result(expr, ctx, result[row], outputs.at(i)))) {
      LOG_WARN("failed to publish embedding", K(ret));
    }
  }
  if (OB_SUCC(ret)) {
    for (int64_t i = 0; i < null_rows.count(); ++i) {
      result[null_rows.at(i)].set_null();
      flags.set(null_rows.at(i));
    }
    for (int64_t i = 0; i < row_ids.count(); ++i) {
      flags.set(row_ids.at(i));
    }
  }
  return ret;
}

int ObExprAIEmbed::cg_expr(ObExprCGCtx &expr_cg_ctx, 
                           const ObRawExpr &raw_expr,
                           ObExpr &rt_expr) const 
{
  int ret = OB_SUCCESS;
  UNUSED(expr_cg_ctx);
  UNUSED(raw_expr);
  rt_expr.eval_func_ = ObExprAIEmbed::eval_ai_embed;
  rt_expr.eval_batch_func_ = ObExprAIEmbed::eval_ai_embed_batch;
  return ret;
}

} // namespace sql
} // namespace oceanbase
