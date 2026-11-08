# 文件 SQL

本功能面向单进程、本地只读文件，默认关闭。查询通过 seekdb 原生表函数算子、优化器和执行器完成；不创建用户表，不导入数据，不调用外部查询引擎。

功能关闭时，文件读取、发现、DESCRIBE 和 COPY 返回 MySQL 错误 1235（SQLSTATE 0A000）。

```sql
-- secure_file_priv 需要通过本机 Unix Socket 连接配置。
SET GLOBAL secure_file_priv='/absolute/allowed/data';
SET SESSION enable_file_sql=ON;

SELECT id, name, amount * 2 AS doubled
FROM read_csv('/absolute/allowed/data/sales.csv', header=true, sample_size=-1)
WHERE amount > 0 ORDER BY amount DESC LIMIT 10;

SELECT active, COUNT(*), SUM(amount), AVG(amount), MIN(amount), MAX(amount)
FROM read_csv('/absolute/allowed/data/sales.csv')
GROUP BY active HAVING SUM(amount)>10;

SELECT c.id, j.category
FROM read_csv('/absolute/allowed/data/sales.csv') c
LEFT JOIN read_ndjson('/absolute/allowed/data/categories.jsonl') j ON c.id=j.id;

SELECT id, label FROM read_parquet('/absolute/allowed/data/events.parquet');
DESCRIBE SELECT * FROM read_json('/absolute/allowed/data/categories.jsonl');
SELECT file FROM glob('/absolute/allowed/data/*.csv');

COPY (SELECT id,name FROM read_csv('/absolute/allowed/data/sales.csv'))
TO '/absolute/allowed/data/result.csv'
(FORMAT CSV, HEADER true, DELIMITER ';', QUOTE '"', ESCAPE '"', NULL 'NULL');
SELECT * FROM read_csv('/absolute/allowed/data/result.csv', delimiter=';', nullstr='NULL');
```

`COPY table TO ...` 同样支持。目标必须不存在，导出先写同目录的独占临时文件。查询成功后会复查源文件、目标目录身份和当前的 `secure_file_priv`，然后使用不覆盖已有文件的原子链接发布。失败时清理临时文件。

## 接口与类型

- `read_csv(path [, name=value ...])`：支持 `header`（默认 true）、`delimiter`／`delim`／`sep`、`quote`、`escape`、`nullstr`／`null`／`null_text` 和 `sample_size`。也支持 `name => value`。路径后的参数须具名，额外的位置参数返回语法错误 1064。重复或未知选项会被拒绝。
- CSV 默认 UTF-8、逗号分隔、双引号包围、双引号重复转义，未加引号的空字段为 NULL。加引号的空字符串及 NULL 文本保持字符串。支持 LF、CRLF、引号内换行、UTF-8 BOM；无表头时生成 `column0`、`column1` 等列名。
- CSV 表头按 ASCII 大小写不敏感的规则识别重名。保留首次出现的列名，后续同名列使用 `__2`、`__3` 等后缀，跳过所有原始列名和已分配的名字。例如 `id,id,id__2` 生成 `id,id__3,id__2`，列顺序保持不变。
- `read_json` 与 `read_ndjson` 等价，接受 `format='newline_delimited'`，读取逐行扁平 JSON 对象。全量扫描建立字段并集；缺少的字段及 JSON null 输出 NULL。JSON 字符串保持字符串，合法日期／时间字符串可推断为对应 SQL 类型。拒绝对象或数组嵌套，错误包含文件、记录及行号。
- CSV／JSONL 必须全量推断，只支持 `sample_size=-1`。其他采样大小返回 1235。推断时只保留 Schema 和当前记录，后续执行重新流式扫描同一文件。`DESCRIBE SELECT` 输出列名、推断类型及可空性。
- 类型包括 BIGINT、DOUBLE、BOOLEAN（SQL MySQL 结果类型为 TINYINT）、VARCHAR、DATE、DATETIME 和 NULL。类型宽化与行顺序无关：NULL 不改变其他类型；整数与小数合并为 DOUBLE；DATE 与 DATETIME 合并为 DATETIME；不兼容类型合并为 VARCHAR。超出 int64 范围的整数保留为 VARCHAR，避免静默溢出或舍入；日期按实际月份和闰年校验。
- Parquet 从 Footer 推断平坦 Schema，支持多 Row Group、可空列、BOOLEAN／INT32／INT64／INT96／FLOAT／DOUBLE，以及 UTF-8 BYTE_ARRAY／FIXED_LEN_BYTE_ARRAY，以及 DATE 和毫秒／微秒／纳秒 TIMESTAMP。支持 Data Page V1/V2、PLAIN、字典编码、RLE、无压缩及 Snappy；有 CRC 时验证 CRC。嵌套、重复字段、外部 Column Chunk、加密文件及其他压缩／编码明确报错。
- Parquet 只为实际引用的列建立页面解码器；`COUNT(*)` 可以只使用行数，无需解码无关列。全 NULL 列仍保留独立状态与 NULL 类型。
- `glob(pattern)` 只发现文件，返回一列 `file`，路径排序以保证确定性。不跟随目录符号链接，不扫描文件内容，不自动合并文件。`read_*` 的 glob 路径必须恰好发现一个文件。
- 文件路径及选项必须为字面量；不接受变量、相关列或运行时参数改变动态 Schema。别名、表达式、过滤、排序、LIMIT、分组、HAVING 和 JOIN 继续使用 seekdb SQL 语义。

## 安全与生命周期

开关和 `secure_file_priv` 在绑定及每次执行时检查，缓存计划和预备语句不能绕过检查。空／NULL 的安全目录拒绝访问。路径先做词法边界检查，再解析真实路径并校验边界；使用允许目录的文件描述符逐级 `openat`，以 `O_NOFOLLOW` 防止检查后的目录替换或符号链接跳转。只接受普通文件，以非阻塞方式打开，拒绝设备、FIFO 等输入。

Schema 推断、扫描、重扫、扫描关闭及 COPY 发布前核对设备、inode、大小、纳秒级 mtime/ctime 和路径身份；变化时报错并使缓存计划失效。扫描器和导出器使用 RAII 释放文件描述符及临时文件；执行上下文销毁也覆盖资源清理。批量字符串内存只保持到当前批次结束，导出 LOB 使用逐行重置的分配器，不把整文件或整个查询结果留在内存。

明确资源上限：单字段 1 MiB，CSV／JSONL 单记录 8 MiB，1024 列，Parquet Footer／页面 16 MiB，投影页面工作集 64 MiB，glob 最多 10,000 个条目，文件最大 1 TiB。大文件不会因行数增加而增加读取器内存；原生 JOIN、排序和聚合仍使用数据库自己的内存与落盘机制。全量推断定期检查语句取消／超时。

## 回归测试

- `unittest/sql/parser/test_file_sql_parser.cpp`：读函数、别名、命名参数、JOIN、DESCRIBE、COPY 和普通 SQL 标识符。
- `unittest/sql/engine/basic/test_file_scan_utils.cpp`：全量推断、数值边界、日期、UTF-8、CSV 转义／换行／NULL、JSONL 字段并集、坏行、文件变化、路径逃逸、原子导出及 Parquet 页面。
- `tools/deploy/mysql_test/test_suite/file_sql/t/file_sql_basic.test`：三种格式、动态列、聚合、发现、COPY 导出读回。
- `tools/deploy/mysql_test/test_suite/file_sql/t/file_sql_join_security.test`：跨格式 INNER／LEFT JOIN、重扫、非法选项、路径边界、预备语句开关与文件变化、COPY 失败清理。
- `tools/deploy/mysql_test/test_suite/file_sql/t/file_sql_contract.test`：默认关闭、各入口错误码、重复键与 NULL 键 JOIN、空集聚合和仅有表头的导出。

测试数据在 `test_suite/file_sql/data/`；CSV／JSONL 可直接查看。Parquet 二进制夹具由 PyArrow 26.0.0 独立生成，包含 plain、Snappy 字典、V2、CRC、多页面及多 Row Group。另有一个未投影列采用暂不支持编码的文件，用来证明列裁剪真实生效。PyArrow 仅用于生成测试夹具，数据库运行和测试执行不依赖它。

```bash
cmake --build build_release --target seekdb sql_tests share_tests storage_tests -j2
./build_release/unittest/run_tests.sh \
  -R '^(sql|share|storage)_tests_shard_' --output-on-failure
```

Mysqltest 使用专用实例及本机 Unix Socket。设置 `MYSQL_TEST_DIR` 为 `tools/deploy/mysql_test` 的绝对路径后运行上述测试。include 脚本在 `var/file_sql_<port>/` 部署并清理带标记的专用目录，并恢复安全目录和功能开关。部署脚本拒绝删除未标记目录。测试不能在使用业务数据的实例上运行。

Parquet 实现依据 [Apache Parquet 格式定义](https://github.com/apache/parquet-format/blob/master/src/main/thrift/parquet.thrift) 和 [官方编码说明](https://parquet.apache.org/docs/file-format/data-pages/encodings/)。本实现解码文件存储结构，不引入外部 SQL 执行能力。

## 本地验证记录（2026-10-28）

- 原生 RelWithDebInfo 构建成功；SQL／Schema／Storage 共 63 项 C++ 测试通过，其中新增文件读取与语法测试 12 项。
- `file_sql_basic` 和 `file_sql_join_security` 均按固定期望结果比较通过，未使用真实模型或外部查询引擎。
- `unittest/sql/engine/basic/test_file_sql_streaming.py` 验证 200,000 行、103,888,901 字节 CSV 的扫描、原生聚合、COPY 和读回；本机实例 RSS 增量 18,356 KiB。该数值用于检查流式内存行为，不是官方性能或得分。

大文件验证脚本需要一个独占的测试实例、实例 PID、Unix Socket、客户端路径和可写工作目录；它核对 PID 与实例目录，只创建自己的临时目录，结束时恢复 `secure_file_priv`：

```bash
python3 unittest/sql/engine/basic/test_file_sql_streaming.py \
  --mysql <absolute_obclient_path> --socket <absolute_instance_socket> \
  --pid <owned_instance_pid> --workdir <absolute_test_workdir>
```

当前未运行官方隐藏评测，不宣称比赛分数。Windows 本地文件 API、远程输入、嵌套 Parquet、多文件自动合并和未列出的 Parquet 编码／压缩不在本次支持范围；不支持的格式明确返回错误。官方要求的单进程本地读取走原生执行器，已有普通表及 AI 函数路径保留原行为。
