--disable_query_log
--disable_result_log
SET NAMES utf8mb4;
SET @file_sql_old_secure=@@GLOBAL.secure_file_priv;
SET @file_sql_old_enable=@@SESSION.enable_file_sql;
let $file_sql_port=`SELECT @@port`;
let $file_sql_fixture=$MYSQL_TEST_DIR/var/file_sql_$file_sql_port;
let $file_sql_dir=$file_sql_fixture/input;
--exec python3 "$MYSQL_TEST_DIR/test_suite/file_sql/include/deploy_file_sql.py" --source "$MYSQL_TEST_DIR/test_suite/file_sql/data" --target "$file_sql_fixture"
eval SET GLOBAL secure_file_priv='$file_sql_dir';
SET SESSION enable_file_sql=ON;
SET ob_query_timeout=60000000;
--replace_result $file_sql_dir FILE_SQL_DATA $file_sql_fixture FILE_SQL_FIXTURE
--enable_query_log
--enable_result_log
