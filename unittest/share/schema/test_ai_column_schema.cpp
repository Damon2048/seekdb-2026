/* Copyright (c) 2026 OceanBase. Licensed under the Apache License, Version 2.0. */
#include <gtest/gtest.h>
#include <vector>
#include "share/schema/ob_column_schema.h"
#include "share/ai_service/ai_column_info.h"

using namespace oceanbase::common;
using namespace oceanbase::share;
using namespace oceanbase::share::schema;
namespace {
int init_column(ObIAllocator &allocator, ObColumnSchemaV2 &column)
{
  AiColumnInfo info;
  info.expression_ = "AI_EMBED('model', `content`)";
  info.stage_name_ = "__ai_stage_test";
  info.dimension_ = 4;
  int ret = info.dependencies_.push_back(17);
  ObString encoded;
  if (OB_SUCC(ret)) { ret = info.encode(allocator, encoded); }
  if (OB_SUCC(ret)) { ret = column.set_ai_column_info(encoded); }
  if (OB_SUCC(ret)) { ret = column.set_column_name("embedding"); }
  column.set_column_id(18);
  column.set_column_flags(AI_COLUMN_FLAG);
  column.set_data_type(ObCollectionSQLType);
  ObSEArray<ObString, 1> extended;
  if (OB_SUCC(ret)) { ret = extended.push_back("VECTOR(4,FLOAT)"); }
  if (OB_SUCC(ret)) { ret = column.set_extended_type_info(extended); }
  return ret;
}
}
TEST(AiColumnSchema, copy_and_serialization_preserve_owned_metadata)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObColumnSchemaV2 original;
  ASSERT_EQ(OB_SUCCESS, init_column(allocator, original));
  ObColumnSchemaV2 copied;
  ASSERT_EQ(OB_SUCCESS, copied.assign(original));
  ASSERT_NE(original.get_ai_column_info().ptr(), copied.get_ai_column_info().ptr());
  std::vector<char> bytes(original.get_serialize_size());
  int64_t pos = 0;
  ASSERT_EQ(OB_SUCCESS, original.serialize(bytes.data(), bytes.size(), pos));
  ASSERT_EQ(bytes.size(), pos);
  ObColumnSchemaV2 restored;
  pos = 0;
  ASSERT_EQ(OB_SUCCESS, restored.deserialize(bytes.data(), bytes.size(), pos));
  ASSERT_TRUE(restored.is_ai_column());
  ASSERT_EQ(original.get_ai_column_info(), restored.get_ai_column_info());
  ASSERT_EQ(1, restored.get_extended_type_info().count());
  original.reset();
  AiColumnInfo info;
  ASSERT_EQ(OB_SUCCESS, info.decode(allocator, copied.get_ai_column_info()));
  ASSERT_EQ(4, info.dimension_);
  ASSERT_EQ(ObString("__ai_stage_test"), info.stage_name_);
}

TEST(AiColumnSchema, catalog_payload_and_column_id_remapping)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObColumnSchemaV2 column;
  ASSERT_EQ(OB_SUCCESS, init_column(allocator, column));
  hash::ObHashMap<uint64_t, uint64_t> ids;
  ASSERT_EQ(OB_SUCCESS, ids.create(7,"AiColumnTest"));
  ASSERT_EQ(OB_SUCCESS, ids.set_refactored(17, 27));
  ASSERT_EQ(OB_SUCCESS, ids.set_refactored(18, 28));
  ASSERT_EQ(OB_SUCCESS, column.convert_column_id(ids));
  ASSERT_EQ(28, column.get_column_id());
  AiColumnInfo info;
  ASSERT_EQ(OB_SUCCESS, info.decode(allocator, column.get_ai_column_info()));
  ASSERT_EQ(27, info.dependencies_.at(0));
  char buffer[4096];
  int64_t pos = 0;
  ASSERT_EQ(OB_SUCCESS, column.serialize_extended_type_info(buffer, sizeof(buffer), pos));
  ObColumnSchemaV2 loaded;
  loaded.set_column_flags(AI_COLUMN_FLAG);
  int64_t read_pos = 0;
  ASSERT_EQ(OB_SUCCESS, loaded.deserialize_extended_type_info(buffer, pos, read_pos));
  ASSERT_EQ(pos, read_pos);
  ASSERT_EQ(column.get_ai_column_info(), loaded.get_ai_column_info());
  ASSERT_EQ(1, loaded.get_extended_type_info().count());
  ASSERT_EQ(OB_SUCCESS, loaded.set_ai_column_info(ObString()));
  loaded.set_column_flags(AI_COLUMN_STATE_FLAG);
  loaded.set_is_hidden(true);
  ASSERT_TRUE(loaded.is_ai_state_column());
  ASSERT_FALSE(loaded.is_ai_column());
}
