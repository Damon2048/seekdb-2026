# Run ai_column_mock.py on $q23_port before this test (see AI_COLUMN.md).
--disable_query_log
--disable_result_log
SET NAMES utf8mb4;
SET SESSION ai_column_strict_read=OFF;
SET ob_query_timeout=60000000;
--disable_warnings
DROP TABLE IF EXISTS q23_docs;
--enable_warnings
--error 0,11112
CALL dbms_ai_service.drop_ai_model_endpoint('q23_text_ep');
--error 0,11112
CALL dbms_ai_service.drop_ai_model_endpoint('q23_embed_ep');
--error 0,11118
CALL dbms_ai_service.drop_ai_model('q23_text');
--error 0,11118
CALL dbms_ai_service.drop_ai_model('q23_embed');
CALL dbms_ai_service.create_ai_model('q23_text','{"type":"completion","model_name":"mock-text"}');
CALL dbms_ai_service.create_ai_model('q23_embed','{"type":"dense_embedding","model_name":"mock-vector"}');
eval CALL dbms_ai_service.create_ai_model_endpoint('q23_text_ep','{"ai_model_name":"q23_text","scope":"ALL","url":"http://127.0.0.1:$q23_port/v1/chat/completions","access_key":"mock-key","provider":"openai"}');
eval CALL dbms_ai_service.create_ai_model_endpoint('q23_embed_ep','{"ai_model_name":"q23_embed","scope":"ALL","url":"http://127.0.0.1:$q23_port/v1/embeddings","access_key":"mock-key","provider":"openai"}');
--enable_query_log
--enable_result_log
