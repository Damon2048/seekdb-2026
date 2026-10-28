--disable_query_log
--disable_result_log
SET SESSION enable_file_sql=@file_sql_old_enable;
SET GLOBAL secure_file_priv=@file_sql_old_secure;
--exec python3 "$MYSQL_TEST_DIR/test_suite/file_sql/include/deploy_file_sql.py" --target "$file_sql_fixture" --cleanup
--enable_query_log
--enable_result_log
