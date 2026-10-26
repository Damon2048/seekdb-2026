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
#include <limits>
#define USING_LOG_PREFIX SQL_ENG
#include "sql/engine/expr/ob_expr_ai/ob_ai_func_utils.h"
#include "share/ai_service/ob_ai_service_struct.h"

using namespace oceanbase::common;
using namespace oceanbase::sql;

class ObOpenAIUtilsTest: public ::testing::Test
{
public:
    ObOpenAIUtilsTest();
    virtual ~ObOpenAIUtilsTest();
    virtual void SetUp();
    virtual void TearDown();
private:
    // disallow copy
    ObOpenAIUtilsTest(const ObOpenAIUtilsTest &other);
    ObOpenAIUtilsTest& operator=(const ObOpenAIUtilsTest &other);
protected:
    // data members
};

ObOpenAIUtilsTest::ObOpenAIUtilsTest()
{
}

ObOpenAIUtilsTest::~ObOpenAIUtilsTest()
{
}

void ObOpenAIUtilsTest::SetUp()
{
}

void ObOpenAIUtilsTest::TearDown()
{
}

TEST_F(ObOpenAIUtilsTest, test_complete_get_header)
{
    ObArray<ObString> headers;
    ObString api_key("sk-1234567890");
    ObString authorization("Authorization: Bearer sk-1234567890");
    ObString content_type("Content-Type: application/json");
    ObArenaAllocator allocator(ObModIds::TEST);
    ObOpenAIUtils::ObOpenAIComplete completion;
    ASSERT_EQ(OB_SUCCESS, completion.get_header(allocator, api_key, headers));
    ASSERT_EQ(2, headers.count());
    ASSERT_EQ(authorization, headers[0]);
    ASSERT_EQ(content_type, headers[1]);
}

TEST_F(ObOpenAIUtilsTest, test_complete_get_body)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString model("gpt-4o-mini");
    ObString prompt("You are a helpful assistant.");
    ObString content("oceanbase is a distributed database");
    ObString messages("[{\"role\": \"system\", \"content\": \"You are a helpful assistant.\"}, {\"role\": \"user\", \"content\": \"what is oceanbase?\"}]");
    ObOpenAIUtils::ObOpenAIComplete completion;
    ObJsonObject *body = nullptr;
    ObJsonObject *config = nullptr;
    ASSERT_EQ(OB_SUCCESS, completion.get_body(allocator, model, prompt, content, config, body));
    ObJsonNode *model_node = body->get_value("model");
    ObStringBuffer model_buf(&allocator);
    model_node->print(model_buf, 0);
    ASSERT_EQ(model, model_buf.string());

    ObJsonNode *messages_node = body->get_value("messages");
    ObJsonArray *messages_array = static_cast<ObJsonArray *>(messages_node);
    ASSERT_EQ(2, messages_array->element_count());

    ObJsonNode *message_node1 = messages_array->get_value(0);
    ObJsonObject *message_obj1 = static_cast<ObJsonObject *>(message_node1);
    ObJsonNode *prompt_node = message_obj1->get_value("content");
    ObStringBuffer prompt_buf(&allocator);
    prompt_node->print(prompt_buf, 0);
    ASSERT_EQ(prompt, prompt_buf.string());

    ObJsonNode *message_node2 = messages_array->get_value(1);
    ObJsonObject *message_obj2 = static_cast<ObJsonObject *>(message_node2);
    ObJsonNode *content_node = message_obj2->get_value("content");
    ObStringBuffer content_buf(&allocator);
    content_node->print(content_buf, 0);
    ASSERT_EQ(content, content_buf.string());
}

TEST_F(ObOpenAIUtilsTest, test_complete_parse_output)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString content("天气真好。");
    ObString response(
        "{"
        "\"choices\": [ "
            "{"
                "\"message\": {"
                    "\"role\": \"assistant\","
                    "\"content\": \"天气真好。\""
                "},"
                "\"finish_reason\": \"stop\","
                "\"index\": 0,"
                "\"logprobs\": null"
            "}"
        "],"
        "\"object\": \"chat.completion\","
        "\"usage\": {"
            "\"prompt_tokens\": 3019,"
            "\"completion_tokens\": 104,"
            "\"total_tokens\": 3123,"
            "\"prompt_tokens_details\": {"
                "\"cached_tokens\": 2048"
            "}"
        "},"
        "\"created\": 1735120033,"
        "\"system_fingerprint\": null,"
        "\"model\": \"qwen-plus\","
        "\"id\": \"chatcmpl-6ada9ed2-7f33-9de2-8bb0-78bd4035025a\""
    "}"
    );
    ObOpenAIUtils::ObOpenAIComplete completion;
    ObIJsonBase *j_base = nullptr;
    ASSERT_EQ(OB_SUCCESS, ObJsonBaseFactory::get_json_base(&allocator, response, ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, j_base));
    ObJsonObject *http_response = static_cast<ObJsonObject *>(j_base);
    ObIJsonBase *result = nullptr;
    ASSERT_EQ(OB_SUCCESS, completion.parse_output(allocator, http_response, result));
    ObStringBuffer content_buf(&allocator);
    result->print(content_buf, 0);
    ASSERT_EQ(content, content_buf.string());
}

TEST_F(ObOpenAIUtilsTest, test_complete_parse_output_empty)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString content("天气真好。");
    ObString response(
        "{"
        "\"choices\": [ "
            "{"
                "\"message\": {"
                    "\"role\": \"assistant\""

                "},"
                "\"finish_reason\": \"stop\","
                "\"index\": 0,"
                "\"logprobs\": null"
            "}"
        "],"
        "\"object\": \"chat.completion\","
        "\"usage\": {"
            "\"prompt_tokens\": 3019,"
            "\"completion_tokens\": 104,"
            "\"total_tokens\": 3123,"
            "\"prompt_tokens_details\": {"
                "\"cached_tokens\": 2048"
            "}"
        "},"
        "\"created\": 1735120033,"
        "\"system_fingerprint\": null,"
        "\"model\": \"qwen-plus\","
        "\"id\": \"chatcmpl-6ada9ed2-7f33-9de2-8bb0-78bd4035025a\""
    "}"
    );
    ObOpenAIUtils::ObOpenAIComplete completion;
    ObIJsonBase *j_base = nullptr;
    ASSERT_EQ(OB_SUCCESS, ObJsonBaseFactory::get_json_base(&allocator, response, ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, j_base));
    ObJsonObject *http_response = static_cast<ObJsonObject *>(j_base);
    ObIJsonBase *result = nullptr;
    ASSERT_EQ(OB_INVALID_DATA, completion.parse_output(allocator, http_response, result));
}

TEST_F(ObOpenAIUtilsTest, test_embedding_get_header)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString api_key("sk-1234567890");
    ObString authorization("Authorization: Bearer sk-1234567890");
    ObString content_type("Content-Type: application/json");
    ObOpenAIUtils::ObOpenAIEmbed embedding;
    ObArray<ObString> headers;
    ASSERT_EQ(OB_SUCCESS, embedding.get_header(allocator, api_key, headers));
    ASSERT_EQ(2, headers.count());
    ASSERT_EQ(authorization, headers[0]);
    ASSERT_EQ(content_type, headers[1]);
}

TEST_F(ObOpenAIUtilsTest, test_embedding_get_body)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString model("text-embedding-3-small");
    ObString input("oceanbase is a distributed database");
    ObArray<ObString> input_array;
    input_array.push_back(input);
    ObOpenAIUtils::ObOpenAIEmbed embedding;
    ObJsonObject *body = nullptr;
    ObJsonObject *config = nullptr;
    ASSERT_EQ(OB_SUCCESS, embedding.get_body(allocator, model, input_array, config, body));

    ObJsonNode *model_node = body->get_value("model");
    ObStringBuffer model_buf(&allocator);
    model_node->print(model_buf, 0);
    ASSERT_EQ(model, model_buf.string());

    ObJsonNode *input_node = body->get_value("input");
    ObJsonArray *input_array_node = static_cast<ObJsonArray *>(input_node);
    ASSERT_EQ(1, input_array_node->element_count());
    ObJsonNode *input_node2 = input_array_node->get_value(0);
    ObStringBuffer input_buf(&allocator);
    input_node2->print(input_buf, 0);
    ASSERT_EQ(input, input_buf.string());
}

TEST_F(ObOpenAIUtilsTest, test_embedding_parse_output)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString content("[0.0023064255, -0.009327292, -0.0028842222]");
    ObString response(
        "{"
            "\"data\": ["
                "{"
                    "\"embedding\": [0.0023064255, -0.009327292, -0.0028842222],"
                    "\"index\": 0,"
                    "\"object\": \"embedding\""
                "}"
            "],"
            "\"model\":\"text-embedding-v4\","
            "\"object\":\"list\","
            "\"usage\":{\"prompt_tokens\":23,\"total_tokens\":23},"
            "\"id\":\"f62c2ae7-0906-9758-ab34-47c5764f07e2\""
        "}"
    );
    ObOpenAIUtils::ObOpenAIEmbed embedding;
    ObIJsonBase *j_base = nullptr;
    ASSERT_EQ(OB_SUCCESS, ObJsonBaseFactory::get_json_base(&allocator, response, ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, j_base));
    ObJsonObject *http_response = static_cast<ObJsonObject *>(j_base);
    ObIJsonBase *result = nullptr;
    ASSERT_EQ(OB_SUCCESS, embedding.parse_output(allocator, http_response, result));

    ObJsonArray *embeddings_array = static_cast<ObJsonArray *>(result);
    ASSERT_EQ(1, embeddings_array->element_count());

    ObJsonNode *embedding_node = embeddings_array->get_value(0);
    ObJsonArray *embedding_array = static_cast<ObJsonArray *>(embedding_node);
    ObStringBuffer embedding_buf(&allocator);
    embedding_array->print(embedding_buf, 0);
    ASSERT_EQ(content, embedding_buf.string());
}

TEST_F(ObOpenAIUtilsTest, test_embedding_parse_output_empty)
{
    ObArenaAllocator allocator(ObModIds::TEST);
    ObString content("[0.0023064255, -0.009327292, -0.0028842222]");
    ObString response(
        "{"
            "\"data\": ["
                "{"
                    "\"index\": 0,"
                    "\"object\": \"embedding\""
                "}"
            "],"
            "\"model\":\"text-embedding-v4\","
            "\"object\":\"list\","
            "\"usage\":{\"prompt_tokens\":23,\"total_tokens\":23},"
            "\"id\":\"f62c2ae7-0906-9758-ab34-47c5764f07e2\""
        "}"
    );
    ObOpenAIUtils::ObOpenAIEmbed embedding;
    ObIJsonBase *j_base = nullptr;
    ASSERT_EQ(OB_SUCCESS, ObJsonBaseFactory::get_json_base(&allocator, response, ObJsonInType::JSON_TREE, ObJsonInType::JSON_TREE, j_base));
    ObJsonObject *http_response = static_cast<ObJsonObject *>(j_base);
    ObIJsonBase *result = nullptr;
    ASSERT_EQ(OB_INVALID_DATA, embedding.parse_output(allocator, http_response, result));
}



static ObJsonObject *parse_ai_response(ObIAllocator &allocator, const char *text)
{
  ObString raw(text);
  ObJsonObject *object = nullptr;
  EXPECT_EQ(OB_SUCCESS, ObAIFuncJsonUtils::get_json_object_form_str(allocator, raw, object));
  return object;
}

TEST_F(ObOpenAIUtilsTest, embedding_response_order_and_dimension)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObOpenAIUtils::ObOpenAIEmbed provider;
  ObJsonObject *response = parse_ai_response(allocator,
      "{\"data\":[{\"index\":1,\"embedding\":[2,3]},{\"index\":0,\"embedding\":[0,1]}]}");
  ObIJsonBase *result = nullptr;
  ASSERT_EQ(OB_SUCCESS, provider.parse_output(allocator, response, result));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncUtils::validate_embeddings(result, 2, 2));
  ASSERT_EQ(OB_INVALID_ARGUMENT, ObAIFuncUtils::validate_embeddings(result, 2, 3));
  ASSERT_NE(OB_SUCCESS, ObAIFuncUtils::validate_embeddings(result, 1, 2));
  ObJsonArray *array = static_cast<ObJsonArray *>(result);
  ASSERT_EQ(0, static_cast<ObJsonArray *>(array->get_value(0))->get_value(0)->get_int());
  ASSERT_EQ(2, static_cast<ObJsonArray *>(array->get_value(1))->get_value(0)->get_int());
}

TEST_F(ObOpenAIUtilsTest, binary_json_embeddings_are_validated)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObString raw("[[1,2],[3,4]]");
  ObIJsonBase *binary = nullptr;
  ASSERT_EQ(OB_SUCCESS, ObJsonBaseFactory::get_json_base(&allocator, raw,
      ObJsonInType::JSON_TREE, ObJsonInType::JSON_BIN, binary));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncUtils::validate_embeddings(binary, 2, 2));
  ASSERT_EQ(OB_INVALID_ARGUMENT, ObAIFuncUtils::validate_embeddings(binary, 2, 3));
}

TEST_F(ObOpenAIUtilsTest, malformed_embeddings_are_rejected)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObOpenAIUtils::ObOpenAIEmbed provider;
  const char *cases[] = {
    "{\"data\":{}}", "{\"data\":[]}", "{\"data\":[null]}",
    "{\"data\":[{\"index\":0,\"embedding\":null}]}",
    "{\"data\":[{\"index\":0,\"embedding\":[]}]}",
    "{\"data\":[{\"index\":0,\"embedding\":[\"1\"]}]}",
    "{\"data\":[{\"index\":0,\"embedding\":[true]}]}",
    "{\"data\":[{\"index\":-1,\"embedding\":[1]}]}",
    "{\"data\":[{\"index\":1,\"embedding\":[1]}]}",
    "{\"data\":[{\"index\":0.5,\"embedding\":[1]}]}",
    "{\"data\":[{\"embedding\":[1]}]}",
    "{\"data\":[{\"index\":0,\"embedding\":[1]},{\"index\":0,\"embedding\":[2]}]}",
    "{\"data\":[{\"index\":0,\"embedding\":[1]},{\"index\":1,\"embedding\":[2,3]}]}"
  };
  for (const char *text : cases) {
    ObIJsonBase *result = nullptr;
    ASSERT_NE(OB_SUCCESS, provider.parse_output(allocator, parse_ai_response(allocator, text), result)) << text;
  }
  for (double invalid : {std::numeric_limits<double>::infinity(),
                         std::numeric_limits<double>::quiet_NaN()}) {
    ObJsonDouble number(invalid);
    ObJsonArray vector(&allocator);
    ObJsonArray vectors(&allocator);
    ASSERT_EQ(OB_SUCCESS, vector.append(&number));
    ASSERT_EQ(OB_SUCCESS, vectors.append(&vector));
    ASSERT_EQ(OB_INVALID_DATA, ObAIFuncUtils::validate_embeddings(&vectors, 1, 1));
  }
}

TEST_F(ObOpenAIUtilsTest, completion_requires_nonempty_string)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObOpenAIUtils::ObOpenAIComplete provider;
  const char *cases[] = {
    "{\"choices\":[]}", "{\"choices\":{}}",
    "{\"choices\":[{\"message\":{\"content\":\"\"}}]}",
    "{\"choices\":[{\"message\":{\"content\":\" \\n\\t\"}}]}",
    "{\"choices\":[{\"message\":{\"content\":null}}]}",
    "{\"choices\":[{\"message\":{\"content\":[]}}]}",
    "{\"choices\":[{\"message\":{\"content\":42}}]}"
  };
  for (const char *text : cases) {
    ObIJsonBase *result = nullptr;
    ASSERT_NE(OB_SUCCESS, provider.parse_output(allocator, parse_ai_response(allocator, text), result)) << text;
  }
}

TEST_F(ObOpenAIUtilsTest, ollama_native_requests_and_responses)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObAIFuncIComplete *complete = nullptr;
  ObAIFuncIEmbed *embed = nullptr;
  ASSERT_EQ(OB_SUCCESS, ObAIFuncUtils::get_complete_provider(allocator, ObString("oLlAmA"), complete));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncUtils::get_embed_provider(allocator, ObString("ollama"), embed));
  ObArray<ObString> headers;
  ObString key;
  ASSERT_EQ(OB_SUCCESS, complete->get_header(allocator, key, headers));
  ASSERT_EQ(1, headers.count());
  ObString model("native-model"), system("system text"), prompt("你好");
  ObJsonObject *body = nullptr;
  ASSERT_EQ(OB_SUCCESS, complete->get_body(allocator, model, system, prompt, nullptr, body));
  ASSERT_EQ(ObJsonNodeType::J_BOOLEAN, body->get_value("stream")->json_type());
  ASSERT_FALSE(body->get_value("stream")->get_boolean());
  ASSERT_EQ(system, static_cast<ObJsonString *>(body->get_value("system"))->get_str());
  ASSERT_EQ(prompt, static_cast<ObJsonString *>(body->get_value("prompt"))->get_str());
  ObIJsonBase *result = nullptr;
  ASSERT_EQ(OB_SUCCESS, complete->parse_output(allocator, parse_ai_response(allocator, "{\"response\":\"完成\"}"), result));
  ASSERT_NE(OB_SUCCESS, complete->parse_output(allocator, parse_ai_response(allocator, "{\"response\":\"\"}"), result));
  ObArray<ObString> inputs;
  ASSERT_EQ(OB_SUCCESS, inputs.push_back(prompt));
  ASSERT_EQ(OB_SUCCESS, inputs.push_back(system));
  ASSERT_EQ(OB_SUCCESS, embed->get_body(allocator, model, inputs, nullptr, body));
  ASSERT_EQ(2, body->get_value("input")->element_count());
  ASSERT_EQ(OB_SUCCESS, embed->parse_output(allocator,
      parse_ai_response(allocator, "{\"embeddings\":[[1,2],[3,4]]}"), result));
  ASSERT_EQ(OB_SUCCESS, ObAIFuncUtils::validate_embeddings(result, 2, 2));
  ASSERT_NE(OB_SUCCESS, embed->parse_output(allocator,
      parse_ai_response(allocator, "{\"embeddings\":[[1],{}]}"), result));
}

TEST_F(ObOpenAIUtilsTest, ollama_endpoint_accepts_missing_or_empty_key)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  const char *cases[] = {
    "{\"ai_model_name\":\"model\",\"provider\":\"oLlAmA\",\"url\":\"http://localhost/api/generate\"}",
    "{\"ai_model_name\":\"model\",\"provider\":\"OLLAMA\",\"url\":\"http://localhost/api/generate\",\"access_key\":\"\"}"
  };
  for (const char *text : cases) {
    oceanbase::share::ObAiModelEndpointInfo endpoint;
    ASSERT_EQ(OB_SUCCESS, endpoint.parse_from_json_base(allocator, ObString("endpoint"),
        *parse_ai_response(allocator, text)));
    ObString key;
    ASSERT_EQ(OB_SUCCESS, endpoint.get_unencrypted_access_key(allocator, key));
    ASSERT_TRUE(key.empty());
    ObJsonObject *change = parse_ai_response(allocator, "{\"provider\":\"OPENAI\"}");
    ASSERT_EQ(OB_AI_FUNC_PARAM_EMPTY, endpoint.merge_delta_endpoint(allocator, *change));
  }
}

TEST_F(ObOpenAIUtilsTest, rerank_global_indices_and_stable_ties)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  ObJsonObject *wrapper = parse_ai_response(allocator,
      "{\"results\":[{\"index\":2,\"relevance_score\":1},"
      "{\"index\":0,\"relevance_score\":0.5},{\"index\":1,\"relevance_score\":1}]}");
  ObJsonArray *result = nullptr;
  ASSERT_EQ(OB_SUCCESS, ObAIFuncUtils::normalize_rerank_result(allocator,
      wrapper->get_value("results"), 3, 20, result));
  const int64_t expected[] = {21, 22, 20};
  for (int64_t i = 0; i < 3; ++i) {
    ASSERT_EQ(expected[i], static_cast<ObJsonObject *>(result->get_value(i))->get_value("index")->get_int());
  }
}

TEST_F(ObOpenAIUtilsTest, rerank_rejects_invalid_counts_indices_and_scores)
{
  ObArenaAllocator allocator(ObModIds::TEST);
  const char *cases[] = {
    "{\"results\":{}}", "{\"results\":[]}",
    "{\"results\":[{\"index\":0,\"relevance_score\":\"high\"}]}",
    "{\"results\":[{\"index\":-1,\"relevance_score\":1}]}",
    "{\"results\":[{\"index\":1,\"relevance_score\":1}]}",
    "{\"results\":[{\"index\":0.5,\"relevance_score\":1}]}",
    "{\"results\":[null]}"
  };
  for (const char *text : cases) {
    ObJsonObject *wrapper = parse_ai_response(allocator, text);
    ObJsonArray *result = nullptr;
    ASSERT_NE(OB_SUCCESS, ObAIFuncUtils::normalize_rerank_result(allocator,
        wrapper->get_value("results"), 1, 0, result)) << text;
  }
  ObJsonObject *wrapper = parse_ai_response(allocator,
      "{\"results\":[{\"index\":0,\"relevance_score\":1},{\"index\":0,\"relevance_score\":2}]}");
  ObJsonArray *result = nullptr;
  ASSERT_NE(OB_SUCCESS, ObAIFuncUtils::normalize_rerank_result(allocator,
      wrapper->get_value("results"), 2, 0, result));
}
