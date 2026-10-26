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

#include <gtest/gtest.h>
#include <string>
#define USING_LOG_PREFIX SQL_ENG
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_utils.h"


using namespace oceanbase::common;
using namespace oceanbase::sql;

class ObAIPromptTest: public ::testing::Test
{
public:
  ObAIPromptTest();
  virtual ~ObAIPromptTest();
  virtual void SetUp();
  virtual void TearDown();
private:
  // disallow copy
  ObAIPromptTest(const ObAIPromptTest &other);
  ObAIPromptTest& operator=(const ObAIPromptTest &other);
protected:
  // data members
};

ObAIPromptTest::ObAIPromptTest()
{
}

ObAIPromptTest::~ObAIPromptTest()
{
}

void ObAIPromptTest::SetUp()
{
}

void ObAIPromptTest::TearDown()
{
}

TEST_F(ObAIPromptTest, test_ob_is_vaild_prompt_object)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObString a("a");
  ObJsonString a_str(a);
  ObString raw_str("{\"template\": \"{0}+{1}={2} 吗？请回答true或false\", \"args\": [\"1\", \"2\", \"3\"]}");
  ObJsonObject *prompt_object = NULL;
  ObString prompt_str;
  ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw_str, prompt_object);
  ASSERT_TRUE(ObAIFuncPromptObjectUtils::is_valid_prompt_object(prompt_object));
  prompt_object->add("a",&a_str);
  ASSERT_FALSE(ObAIFuncPromptObjectUtils::is_valid_prompt_object(prompt_object));
}

TEST_F(ObAIPromptTest, test_replace_all_str_args_in_template)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObString a("a");
  ObJsonString a_str(a);
  ObString raw_str("{\"template\": \"{0}+{1}={2} 吗？请回答true或false\", \"args\": [\"1\", \"2\", \"3\"]}");
  ObJsonObject *prompt_object = NULL;
  ObString prompt_str;
  ObString result_str;
  ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw_str, prompt_object);
  ASSERT_TRUE(ObAIFuncPromptObjectUtils::is_valid_prompt_object(prompt_object));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(allocator, prompt_object, prompt_str));
  ob_write_string(allocator, prompt_str, result_str,true);
  ASSERT_EQ(result_str, "1+2=3 吗？请回答true或false");
  // std::cout << "prompt_str: " << prompt_str.ptr() << std::endl;
  // std::cout << "result_str: " << result_str.ptr() << std::endl;
}



TEST_F(ObAIPromptTest, repeated_placeholders_grow_output)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  std::string argument(2048, 'x');
  ObString text("{0}{0}{0}{0}{0}{0}");
  ObString value(argument.size(), argument.data());
  ObJsonArray *args = nullptr;
  ObJsonString *arg = nullptr;
  ObJsonObject *object = nullptr;
  ObString rendered;
  ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_array(allocator, args));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_string(allocator, value, arg));
  ASSERT_EQ(OB_SUCCESS, args->append(arg));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncPromptObjectUtils::construct_prompt_object(allocator, text, args, object));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(allocator, object, rendered));
  ASSERT_EQ(6 * argument.size(), rendered.length());
  ASSERT_EQ(std::string(6 * argument.size(), 'x'), std::string(rendered.ptr(), rendered.length()));
}

TEST_F(ObAIPromptTest, json_array_and_object_arguments)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  const char *cases[] = {
    "{\"template\":\"{0}\",\"args\":[[1,{\"name\":\"雪\"}]]}",
    "{\"template\":\"{0}\",\"args\":[{\"name\":\"雪\",\"items\":[1,2]}]}"
  };
  for (const char *input : cases) {
    ObString raw(input);
    ObJsonObject *object = nullptr;
    ObString rendered;
    ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw, object));
    ASSERT_TRUE(ObAIFuncPromptObjectUtils::is_valid_prompt_object(object));
    ASSERT_EQ(OB_SUCCESS, ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(allocator, object, rendered));
    ObIJsonBase *parsed = nullptr;
    ASSERT_EQ(OB_SUCCESS, ObJsonBaseFactory::get_json_base(&allocator, rendered,
        ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, parsed));
    ASSERT_TRUE(parsed->json_type() == ObJsonNodeType::J_ARRAY || parsed->json_type() == ObJsonNodeType::J_OBJECT);
  }
}

TEST_F(ObAIPromptTest, nested_unicode_prompt_and_literal_braces)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObString raw("{\"template\":\"{{0}} {0}/{0}\",\"args\":["
               "{\"template\":\"你好，{0}\\n\\\"雪\\\"\",\"args\":[\"世界\"]}]}");
  ObJsonObject *object = nullptr;
  ObString rendered;
  ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw, object));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(allocator, object, rendered));
  ASSERT_EQ(ObString("{0} 你好，世界\n\"雪\"/你好，世界\n\"雪\""), rendered);
}

TEST_F(ObAIPromptTest, invalid_and_overflowing_indices)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  const char *cases[] = {
    "{\"template\":\"{1}\",\"args\":[\"x\"]}",
    "{\"template\":\"{-1}\",\"args\":[\"x\"]}",
    "{\"template\":\"{18446744073709551616}\",\"args\":[\"x\"]}",
    "{\"template\":[],\"args\":[\"x\"]}",
    "{\"template\":\"{0}\",\"args\":{}}"
  };
  for (const char *input : cases) {
    ObString raw(input);
    ObJsonObject *object = nullptr;
    ObString rendered;
    ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw, object));
    ASSERT_EQ(OB_INVALID_ARGUMENT,
        ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(allocator, object, rendered));
  }
}

TEST_F(ObAIPromptTest, substitution_does_not_reinterpret_argument_placeholders)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObString raw("{\"template\":\"{0} {1}\",\"args\":[\"{1}\",\"value\"]}");
  ObJsonObject *object = nullptr;
  ObString rendered;
  ASSERT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw, object));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncPromptObjectUtils::replace_all_str_args_in_template(allocator, object, rendered));
  ASSERT_EQ(ObString("{1} value"), rendered);
}
