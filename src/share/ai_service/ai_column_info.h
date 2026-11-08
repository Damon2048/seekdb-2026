/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#pragma once

#include "common/json_type/ob_json_base.h"
#include "common/json_type/ob_json_tree.h"
#include "common/object/ob_obj_type.h"
#include "lib/container/ob_se_array.h"
#include "lib/string/ob_string_buffer.h"
#include "lib/string/ob_sql_string.h"

namespace oceanbase { namespace share {

inline const char *ai_column_result_instruction(common::ObObjType type)
{
  if (type == common::ObJsonType) {
    return "Return exactly one valid JSON value, with no markdown or explanation.";
  } else if (common::ob_is_integer_type(type)) {
    return "Return exactly one base-10 integer, with no markdown or explanation.";
  } else if (common::ob_is_numeric_type(type)) {
    return "Return exactly one valid number, with no markdown or explanation.";
  } else {
    return "Return only plain text, with no markdown or explanation.";
  }
}

// Owned by the caller's arena when decoded. The column schema owns the encoded copy.
struct AiColumnInfo
{
  common::ObString expression_;
  common::ObString stage_name_;
  common::ObSEArray<uint64_t, 4> dependencies_;
  int64_t max_retries_ = 2;
  int64_t dimension_ = 0;

  int request_column_name(common::ObSqlString &name) const
  {
    return name.append_fmt("%.*s_req", stage_name_.length(), stage_name_.ptr());
  }

  int encode(common::ObIAllocator &allocator, common::ObString &encoded) const
  {
    using namespace common;
    int ret = OB_SUCCESS;
    ObJsonObject object(&allocator);
    ObJsonArray dependencies(&allocator);
    ObJsonString expression(expression_), stage_name(stage_name_), mode(ObString("async"));
    ObJsonInt retries(max_retries_), dimension(dimension_);
    for (int64_t i = 0; OB_SUCC(ret) && i < dependencies_.count(); ++i) {
      ObJsonUint *id = OB_NEWx(ObJsonUint, &allocator, dependencies_.at(i));
      if (OB_ISNULL(id)) { ret = OB_ALLOCATE_MEMORY_FAILED; }
      else if (OB_FAIL(dependencies.append(id))) {}
    }
    if (OB_FAIL(ret)) {
    } else if (OB_FAIL(object.add("expression", &expression))) {
    } else if (OB_FAIL(object.add("sync_mode", &mode))) {
    } else if (OB_FAIL(object.add("stage_name", &stage_name))) {
    } else if (OB_FAIL(object.add("dependencies", &dependencies))) {
    } else if (OB_FAIL(object.add("max_retries", &retries))) {
    } else if (OB_FAIL(object.add("dimension", &dimension))) {
    } else {
      ObJsonBuffer buffer(&allocator);
      if (OB_FAIL(object.print(buffer, false))) {}
      else { ret = ob_write_string(allocator, ObString(buffer.length(), buffer.ptr()), encoded); }
    }
    return ret;
  }

  int decode(common::ObIAllocator &allocator, const common::ObString &encoded)
  {
    using namespace common;
    int ret = OB_SUCCESS;
    ObIJsonBase *base = nullptr;
    dependencies_.reset();
    if (OB_FAIL(ObJsonBaseFactory::get_json_base(&allocator, encoded,
        ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, base))) {
    } else if (OB_ISNULL(base) || base->json_type() != ObJsonNodeType::J_OBJECT) {
      ret = OB_INVALID_DATA;
    } else {
      auto &object = *static_cast<ObJsonObject *>(base);
      ObJsonNode *expression = object.get_value("expression");
      ObJsonNode *dependencies = object.get_value("dependencies");
      ObJsonNode *stage_name = object.get_value("stage_name");
      ObJsonNode *retries = object.get_value("max_retries");
      ObJsonNode *dimension = object.get_value("dimension");
      if (OB_ISNULL(expression) || expression->json_type() != ObJsonNodeType::J_STRING
          || OB_ISNULL(stage_name) || stage_name->json_type() != ObJsonNodeType::J_STRING
          || OB_ISNULL(dependencies) || dependencies->json_type() != ObJsonNodeType::J_ARRAY
          || OB_ISNULL(retries) || retries->json_type() != ObJsonNodeType::J_INT
          || OB_ISNULL(dimension) || dimension->json_type() != ObJsonNodeType::J_INT) {
        ret = OB_INVALID_DATA;
      } else {
        expression_ = static_cast<ObJsonString *>(expression)->value();
        stage_name_ = static_cast<ObJsonString *>(stage_name)->value();
        max_retries_ = retries->get_int();
        dimension_ = dimension->get_int();
        if (expression_.empty() || max_retries_ < 0 || max_retries_ > INT32_MAX || dimension_ < 0) {
          ret = OB_INVALID_DATA;
        }
        for (uint64_t i = 0; OB_SUCC(ret) && i < dependencies->element_count(); ++i) {
          ObJsonNode *id = dependencies->get_value(i);
          if (OB_ISNULL(id) || (id->json_type() != ObJsonNodeType::J_UINT && id->json_type() != ObJsonNodeType::J_INT)) {
            ret = OB_INVALID_DATA;
          } else if (id->json_type() == ObJsonNodeType::J_INT && id->get_int() <= 0) {
            ret = OB_INVALID_DATA;
          } else {
            const uint64_t column_id = id->json_type() == ObJsonNodeType::J_INT
                ? static_cast<uint64_t>(id->get_int()) : id->get_uint();
            ret = column_id == 0 ? OB_INVALID_DATA : dependencies_.push_back(column_id);
          }
        }
      }
    }
    return ret;
  }
};

} } // namespace oceanbase::share
