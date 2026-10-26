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
#include "ob_expr_ai_rerank.h"
#include "lib/utility/utility.h"
#include "common/json_type/ob_json_common.h"
#include "query/ai/ob_ai_endpoint_resolver.h"
#include "share/rc/ob_server_runtime.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

namespace oceanbase
{
namespace sql
{

ObExprAIRerank::ObExprAIRerank(common::ObIAllocator &alloc)
: ObFuncExprOperator(alloc,
                    T_FUN_SYS_AI_RERANK,
                    N_AI_RERANK,
                    MORE_THAN_ZERO,
                    NOT_VALID_FOR_GENERATED_COL,
                    NOT_ROW_DIMENSION)
{
}

ObExprAIRerank::~ObExprAIRerank()
{
}

int ObExprAIRerank::calc_result_typeN(ObExprResType &type,
                                    ObExprResType *types_stack,
                                    int64_t param_num,
                                    common::ObExprTypeCtx &type_ctx) const {
  UNUSED(type_ctx);
  UNUSED(types_stack);
  int ret = OB_SUCCESS;
  if (OB_UNLIKELY(param_num < 3 || param_num > 4)) {
    ObString func_name_(get_name());
    ret = OB_ERR_PARAM_SIZE;
    LOG_USER_ERROR(OB_ERR_PARAM_SIZE, func_name_.length(), func_name_.ptr());
  } else {
    if (!ob_is_string_type(types_stack[MODEL_IDX].get_type())) {
      ret = OB_INVALID_ARGUMENT;
      LOG_WARN("invalid param type", K(ret), K(types_stack[MODEL_IDX]));
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "model key must be string type");
    } else if (!ob_is_string_type(types_stack[QUERY_IDX].get_type())) {
      ret = OB_INVALID_ARGUMENT;
      LOG_WARN("invalid param type", K(ret), K(types_stack[QUERY_IDX]));
      LOG_USER_ERROR(OB_INVALID_ARGUMENT, "query must be string type");
    } else {
      types_stack[MODEL_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
      types_stack[QUERY_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
    }
    ObObjType in_type = types_stack[DOCUMENTS_IDX].get_type();
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(ObJsonExprHelper::is_valid_for_json(types_stack, DOCUMENTS_IDX, N_AI_RERANK))) {
      LOG_WARN("wrong type for json config.", K(ret), K(types_stack[DOCUMENTS_IDX].get_type()));
    } else if (ob_is_string_type(in_type) && types_stack[DOCUMENTS_IDX].get_collation_type() != CS_TYPE_BINARY) {
      if (types_stack[DOCUMENTS_IDX].get_charset_type() != CHARSET_UTF8MB4) {
        types_stack[DOCUMENTS_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
      }
    }
    if (OB_FAIL(ret)) {
    } else if (param_num == 4) {
      ObObjType doc_key_type = types_stack[DOC_KEY_IDX].get_type();
      if (doc_key_type == ObNullType || doc_key_type == ObJsonType) {
      } else if (ob_is_string_type(doc_key_type)) {
        types_stack[DOC_KEY_IDX].set_calc_collation_type(CS_TYPE_UTF8MB4_BIN);
      } else {
        ret = OB_INVALID_ARGUMENT;
        LOG_WARN("invalid param type", K(ret), K(types_stack[DOC_KEY_IDX]));
        LOG_USER_ERROR(OB_INVALID_ARGUMENT, "doc key must be string type");
      }
    }

    if (OB_SUCC(ret)) {
      type.set_json();
      type.set_length((ObAccuracy::DDL_DEFAULT_ACCURACY[ObJsonType]).get_length());
    }
  }
  return ret;
}


int ObExprAIRerank::eval_ai_rerank(const ObExpr &expr, ObEvalCtx &ctx, ObDatum &res)
{
  int ret = OB_SUCCESS;
  ObDatum *model_arg = nullptr;
  ObDatum *query_arg = nullptr;
  ObDatum *documents_arg = nullptr;
  ObDatum *key_arg = nullptr;
  if (OB_FAIL(expr.eval_param_value(ctx, model_arg, query_arg, documents_arg, key_arg))) {
    LOG_WARN("failed to evaluate rerank arguments", K(ret));
  } else if (model_arg->is_null() || query_arg->is_null() || documents_arg->is_null()) {
    ret = OB_INVALID_ARGUMENT;
  } else {
    ObEvalCtx::TempAllocGuard guard(ctx);
    MultimodeAlloctor allocator(guard.get_allocator());
    ObString model_id;
    ObString query;
    ObString doc_key;
    ObIJsonBase *documents = nullptr;
    bool is_null = false;
    ObJsonArray *texts = nullptr;
    ObJsonArray *original = nullptr;
    ObJsonArray *results = nullptr;
    ObAIFuncExprInfo *info = nullptr;
    const share::ObAiModelEndpointInfo *endpoint = nullptr;
    share::ObAiModelEndpointInfo resolved_endpoint;
    query::ObIAiEndpointResolver *service =
        share::server_service<query::ObIAiEndpointResolver>();
    ObArray<ObString> headers;
    bool with_key = OB_NOT_NULL(key_arg) && !key_arg->is_null();
    if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *model_arg,
            expr.args_[MODEL_IDX]->datum_meta_, expr.args_[MODEL_IDX]->obj_meta_.has_lob_header(), model_id))
        || OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *query_arg,
            expr.args_[QUERY_IDX]->datum_meta_, expr.args_[QUERY_IDX]->obj_meta_.has_lob_header(), query))
        || OB_FAIL(ObJsonExprHelper::get_json_doc(expr, ctx, allocator, DOCUMENTS_IDX, documents, is_null))) {
      LOG_WARN("failed to read rerank inputs", K(ret));
    } else if (is_null || OB_ISNULL(documents) || documents->json_type() != ObJsonNodeType::J_ARRAY
               || model_id.empty() || query.empty()) {
      ret = OB_INVALID_ARGUMENT;
    } else {
      original = static_cast<ObJsonArray *>(documents);
      if (original->element_count() == 0) {
        ret = OB_INVALID_ARGUMENT;
      } else if (with_key) {
        if (ob_is_json(expr.args_[DOC_KEY_IDX]->datum_meta_.type_)) {
          ObIJsonBase *key_json = nullptr;
          bool key_is_null = false;
          if (OB_FAIL(ObJsonExprHelper::get_json_doc(expr, ctx, allocator,
              DOC_KEY_IDX, key_json, key_is_null))) {
            LOG_WARN("failed to read JSON document key", K(ret));
          } else if (key_is_null || OB_ISNULL(key_json)
                     || key_json->json_type() != ObJsonNodeType::J_STRING) {
            ret = OB_INVALID_ARGUMENT;
          } else {
            doc_key.assign_ptr(key_json->get_data(), key_json->get_data_length());
          }
        } else if (OB_FAIL(ObTextStringHelper::read_real_string_data(ctx.exec_ctx_, allocator, *key_arg,
            expr.args_[DOC_KEY_IDX]->datum_meta_, expr.args_[DOC_KEY_IDX]->obj_meta_.has_lob_header(), doc_key))) {
          LOG_WARN("failed to read document key", K(ret));
        }
        if (OB_SUCC(ret) && OB_FAIL(get_doc_array_from_documents_array_with_key(allocator, original, doc_key, texts))) {
          LOG_WARN("failed to select document text field", K(ret));
        }
      } else if (!ObAIFuncJsonUtils::ob_is_json_array_all_str(original)) {
        ret = OB_INVALID_ARGUMENT;
      } else {
        texts = original;
      }
    }
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, results))) {
      LOG_WARN("failed to allocate rerank results", K(ret));
    } else if (texts->element_count() > 0) {
      if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(allocator, model_id, info))) {
        LOG_WARN("failed to get rerank model", K(ret));
      } else if (OB_ISNULL(service)) {
        ret = OB_ERR_UNEXPECTED;
      } else if (OB_FAIL(service->resolve_by_model_name(model_id, allocator, resolved_endpoint))
          || OB_FAIL(ObAIFuncUtils::check_info_type_rerank(info))) {
        LOG_WARN("failed to get rerank endpoint", K(ret));
      } else if (FALSE_IT(endpoint = &resolved_endpoint)) {
      } else if (OB_FAIL(ObAIFuncUtils::get_header(allocator, *info, *endpoint, headers))) {
        LOG_WARN("failed to prepare rerank headers", K(ret));
      }
      ObString score_key(SCORE_KEY);
      const int64_t batch_size = 20;
      for (int64_t start = 0; OB_SUCC(ret) && start < texts->element_count(); start += batch_size) {
        ObJsonArray *batch = nullptr;
        ObJsonArray *response = nullptr;
        ObJsonArray *normalized = nullptr;
        ObJsonArray *merged = nullptr;
        int64_t end = MIN(start + batch_size, static_cast<int64_t>(texts->element_count()));
        if (OB_FAIL(construct_batch_document_array(allocator, texts, start, end, batch))
            || OB_FAIL(inner_eval_ai_rerank(allocator, *info, *endpoint, headers, query, batch, response))
            || OB_FAIL(ObAIFuncUtils::normalize_rerank_result(allocator, response, end - start, start, normalized))
            || OB_FAIL(compact_json_array_by_key(allocator, results, normalized, score_key, merged))) {
          LOG_WARN("failed to evaluate rerank batch", K(ret));
        } else {
          results = merged;
        }
      }
    }
    if (OB_SUCC(ret) && with_key) {
      ObJsonArray *sorted = nullptr;
      if (OB_FAIL(sort_document_array_by_model_result(allocator, original, results, sorted))) {
        LOG_WARN("failed to map ranked documents", K(ret));
      } else {
        results = sorted;
      }
    }
    if (OB_SUCC(ret)) {
      ObString raw;
      if (OB_FAIL(results->get_raw_binary(raw, &allocator))
          || OB_FAIL(ObJsonExprHelper::pack_json_str_res(expr, ctx, res, raw))) {
        LOG_WARN("failed to pack rerank result", K(ret));
      }
    }
  }
  return ret;
}

int ObExprAIRerank::get_doc_array_from_documents_array_with_key(ObIAllocator &allocator, ObJsonArray *document_object_array, ObString &doc_key, ObJsonArray *&doc_array)
{
  INIT_SUCC(ret);
  if (OB_ISNULL(document_object_array)) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("document_object_array is null", K(ret));
  } else if (doc_key.empty()) {
    ret = OB_INVALID_ARGUMENT;
    LOG_WARN("doc_key is empty", K(ret));
  } else {
    ObJsonArray *doc_array_obj = nullptr;
    if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, doc_array_obj))) {
      LOG_WARN("fail to get json array", K(ret));
    } else {
      int64_t count = document_object_array->element_count();
      ObJsonNode *doc_node = nullptr;
      ObJsonNode *doc_value_node = nullptr;
      ObJsonObject *doc_obj = nullptr;
      for (int64_t i = 0; OB_SUCC(ret) && i < count; i++) {
        doc_node = document_object_array->get_value(i);
        if (OB_ISNULL(doc_node)) {
          ret = OB_INVALID_ARGUMENT;
          LOG_WARN("doc_node is null", K(ret));
          LOG_USER_ERROR (OB_INVALID_ARGUMENT, "ai_rerank, document_array element is null");
        } else if (doc_node->json_type() != ObJsonNodeType::J_OBJECT) {
          ret = OB_INVALID_ARGUMENT;
          LOG_WARN("doc_node is not object", K(ret));
          LOG_USER_ERROR (OB_INVALID_ARGUMENT, "ai_rerank, document_array element is not object");
        } else {
          doc_obj = static_cast<ObJsonObject *>(doc_node);
          doc_value_node = doc_obj->get_value(doc_key);
          if (OB_ISNULL(doc_value_node)) {
            ret = OB_INVALID_ARGUMENT;
            LOG_WARN("doc_value_node is null", K(ret));
            LOG_USER_ERROR (OB_INVALID_ARGUMENT, "ai_rerank, the value for given doc key is null");
          } else if (doc_value_node->json_type() != ObJsonNodeType::J_STRING) {
            ret = OB_INVALID_ARGUMENT;
            LOG_WARN("doc_value_node is not string", K(ret));
            LOG_USER_ERROR (OB_INVALID_ARGUMENT, "ai_rerank, the value for given doc key is not string");
          } else if (OB_FAIL(doc_array_obj->append(doc_value_node))) {
            LOG_WARN("fail to append", K(ret));
          }
        }
      }
    }
    if (OB_SUCC(ret)) {
      doc_array = doc_array_obj;
    }
  }
  return ret;
}

int ObExprAIRerank::sort_document_array_by_model_result(ObIAllocator &allocator, ObJsonArray *document_array, ObJsonArray *model_result_array, ObJsonArray *&sorted_document_array)
{
  INIT_SUCC(ret);
  ObJsonArray *sorted_document_array_obj = nullptr;
  if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, sorted_document_array_obj))) {
    LOG_WARN("fail to get json array", K(ret));
  } else {
    int64_t count = model_result_array->element_count();
    for (int64_t i = 0; OB_SUCC(ret) && i < count; i++) {
      ObJsonObject *model_result_obj = static_cast<ObJsonObject *>(model_result_array->get_value(i));
      if (OB_ISNULL(model_result_obj)) {
        ret = OB_ERR_UNEXPECTED;
        LOG_WARN("model_result_obj is null", K(ret));
      } else {
        ObJsonInt *index_value = static_cast<ObJsonInt *>(model_result_obj->get_value(INDEX_KEY));
        ObJsonNode *score_value = model_result_obj->get_value(SCORE_KEY);
        if (OB_ISNULL(index_value) || OB_ISNULL(score_value)) {
          ret = OB_ERR_UNEXPECTED;
          LOG_WARN("index_value or score_value is null", K(ret));
        } else {
          int64_t index = index_value->value();
          ObJsonObject *origin_obj = index < 0 || index >= document_array->element_count()
              ? nullptr : static_cast<ObJsonObject *>(document_array->get_value(index));
          ObJsonObject *new_obj = nullptr;
          if (OB_ISNULL(origin_obj)) {
            ret = OB_ERR_UNEXPECTED;
            LOG_WARN("origin_obj is null", K(ret));
          } else if (OB_ISNULL(new_obj = static_cast<ObJsonObject *>(origin_obj->clone(&allocator, true)))) {
            ret = OB_ERR_UNEXPECTED;
            LOG_WARN("new_obj is null", K(ret));
          } else if (OB_FAIL(new_obj->add(MODEL_SCORE_KEY, score_value))) {
            LOG_WARN("fail to add model_score", K(ret));
          } else if (OB_FAIL(sorted_document_array_obj->append(new_obj))) {
            LOG_WARN("fail to append", K(ret));
          }
        }
      }
    }
  }
  if (OB_SUCC(ret)) {
    sorted_document_array = sorted_document_array_obj;
  }
  return ret;
}

int ObExprAIRerank::construct_batch_document_array(ObIAllocator &allocator, ObJsonArray *document_array, int64_t start_idx, int64_t end_idx, ObJsonArray *&batch_document_array)
{
  INIT_SUCC(ret);
  ObJsonArray *result_array = nullptr;
  if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, result_array))) {
    LOG_WARN("fail to get json array", K(ret));
  } else {
    for (int64_t i = start_idx; i < end_idx; i++) {
      if (OB_FAIL(result_array->append(document_array->get_value(i)))) {
        LOG_WARN("fail to append", K(ret));
      }
    }
  }
  if (OB_SUCC(ret)) {
    batch_document_array = result_array;
  }
  return ret;
}

int ObExprAIRerank::inner_eval_ai_rerank(ObIAllocator &allocator,
                                          const ObAIFuncExprInfo &info,
                                          const share::ObAiModelEndpointInfo &endpoint_info,
                                          ObArray<ObString> &header_array,
                                          ObString &query,
                                          ObJsonArray *document_array,
                                          ObJsonArray *&result_array)
{
  INIT_SUCC(ret);
  ObJsonArray *res = nullptr;
  ObJsonObject *config_json = nullptr;
  ObJsonObject *body = nullptr;
  ObJsonObject *http_response = nullptr;
  ObIJsonBase *response = nullptr;
  ObAIFuncClient ai_client;
  ObJsonInt *top_n = nullptr;
  if (OB_FAIL(ObAIFuncJsonUtils::get_json_object(allocator, config_json))
      || OB_FAIL(ObAIFuncJsonUtils::get_json_int(allocator, document_array->element_count(), top_n))
      || OB_FAIL(config_json->add("top_n", top_n))) {
    LOG_WARN("failed to request the complete rerank batch", K(ret));
  } else if (OB_FAIL(ObAIFuncUtils::get_rerank_body(allocator, info, endpoint_info, query, document_array, config_json, body))) {
    LOG_WARN("fail to get body", K(ret));
  } else if (OB_FAIL(ai_client.send_post(allocator, endpoint_info.get_url(), header_array, body, http_response))) {
    LOG_WARN("fail to send post", K(ret));
  } else if (OB_FAIL(ObAIFuncUtils::parse_rerank_output(allocator, endpoint_info, http_response, response))) {
    LOG_WARN("fail to parse response", K(ret));
  } else if (OB_ISNULL(response) || response->json_type() != ObJsonNodeType::J_ARRAY) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("response is not array", K(ret));
  } else if (OB_ISNULL(res = static_cast<ObJsonArray *>(response))) {
    ret = OB_ERR_UNEXPECTED;
    LOG_WARN("res is null", K(ret));
  } else {
    result_array = res;
  }
  return ret;
}

int ObExprAIRerank::compact_json_array_by_key(ObIAllocator &allocator, ObJsonArray *array1,
    ObJsonArray *array2, ObString &score_key, ObJsonArray *&compact_array)
{
  int ret = OB_SUCCESS;
  ObJsonArray *output = nullptr;
  if (OB_ISNULL(array1) || OB_ISNULL(array2)) {
    ret = OB_INVALID_ARGUMENT;
  } else if (OB_FAIL(ObAIFuncJsonUtils::get_json_array(allocator, output))) {
    LOG_WARN("failed to allocate merged ranking", K(ret));
  } else {
    int64_t i = 0;
    int64_t j = 0;
    while (OB_SUCC(ret) && i < array1->element_count() && j < array2->element_count()) {
      ObJsonObject *left = static_cast<ObJsonObject *>(array1->get_value(i));
      ObJsonObject *right = static_cast<ObJsonObject *>(array2->get_value(j));
      double left_score = 0;
      double right_score = 0;
      if (OB_FAIL(left->get_value(score_key)->to_double(left_score))
          || OB_FAIL(right->get_value(score_key)->to_double(right_score))) {
        LOG_WARN("failed to read ranking score", K(ret));
      } else if (left_score >= right_score) {
        // Earlier batches precede later batches when scores tie.
        ret = output->append(left);
        ++i;
      } else {
        ret = output->append(right);
        ++j;
      }
    }
    while (OB_SUCC(ret) && i < array1->element_count()) {
      ret = output->append(array1->get_value(i++));
    }
    while (OB_SUCC(ret) && j < array2->element_count()) {
      ret = output->append(array2->get_value(j++));
    }
    if (OB_SUCC(ret)) {
      compact_array = output;
    }
  }
  return ret;
}

int ObExprAIRerank::cg_expr(ObExprCGCtx &expr_cg_ctx,
                        const ObRawExpr &raw_expr,
                        ObExpr &rt_expr) const
{
  int ret = OB_SUCCESS;
  // TODO: support schema version match in plan cache for ai func
  // const ObRawExpr *model_key = raw_expr.get_param_expr(0);
  // if (OB_NOT_NULL(model_key)
  //     && (model_key->is_static_scalar_const_expr() || model_key->is_const_expr())
  //     && model_key->get_expr_type() != T_OP_GET_USER_VAR &&
  //     OB_NOT_NULL(expr_cg_ctx.schema_guard_)) {
  //   ObIAllocator *allocator = expr_cg_ctx.allocator_;
  //   ObExecContext *exec_ctx = expr_cg_ctx.session_->get_cur_exec_ctx();
  //   bool got_data = false;
  //   ObObj const_data;
  //   ObAIFuncExprInfo *info = nullptr;
  //   if (OB_ISNULL(allocator)) {
  //     ret = OB_ERR_UNEXPECTED;
  //     LOG_WARN("allocator is null", K(ret));
  //   } else if (OB_FAIL(ObSQLUtils::calc_const_or_calculable_expr(exec_ctx,
  //                                                         model_key,
  //                                                         const_data,
  //                                                         got_data,
  //                                                         *allocator))) {
  //     LOG_WARN("failed to calc offset expr", K(ret));
  //   } else if (!got_data || const_data.is_null()) {
  //   } else {
  //     ObAIFuncExprInfo *info = OB_NEWx(ObAIFuncExprInfo, allocator, *allocator, T_FUN_SYS_AI_RERANK);
  //     if (OB_ISNULL(info)) {
  //       ret = OB_ALLOCATE_MEMORY_FAILED;
  //       LOG_WARN("failed to allocate memory for ai rerank info", K(ret));
  //     } else if (OB_FAIL(ObAIFuncUtils::get_ai_func_info(*allocator, const_data.get_string(), *expr_cg_ctx.schema_guard_, info))) {
  //       LOG_WARN("failed to get ai func info", K(ret), K(const_data.get_string()));
  //     } else {
  //       rt_expr.extra_info_ = info;
  //     }
  //   }
  // }
  if (OB_SUCC(ret)) {
    rt_expr.eval_func_ = ObExprAIRerank::eval_ai_rerank;
  }
  return ret;
}

} // namespace sql
} // namespace oceanbase
