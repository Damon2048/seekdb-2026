--disable_query_log
--disable_result_log
SET @q23_tags=(SELECT c.column_id FROM oceanbase.__all_column c JOIN oceanbase.__all_table t ON c.table_id=t.table_id JOIN oceanbase.__all_database d ON t.database_id=d.database_id WHERE d.database_name=DATABASE() AND t.table_name='q23_docs' AND c.column_name='tags');
SET @q23_emb=(SELECT c.column_id FROM oceanbase.__all_column c JOIN oceanbase.__all_table t ON c.table_id=t.table_id JOIN oceanbase.__all_database d ON t.database_id=d.database_id WHERE d.database_name=DATABASE() AND t.table_name='q23_docs' AND c.column_name='emb');
SET @q23_tags_path=CONCAT('$.columns."',@q23_tags,'".status');
SET @q23_emb_path=CONCAT('$.columns."',@q23_emb,'".status');
--enable_query_log
--enable_result_log
