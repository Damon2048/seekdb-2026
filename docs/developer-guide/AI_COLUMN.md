# 异步 AI COLUMN

MySQL 模式可在建表或加列时声明 `AI COLUMN`。结果通过已有的 AI 函数生成，由内核工作线程在业务事务提交后异步计算。无需应用轮询并写回结果。

```sql
CREATE TABLE docs (
  id BIGINT PRIMARY KEY,
  title VARCHAR(100),
  content TEXT,
  tags JSON AI COLUMN (
    AI_COMPLETE('text_model', CONCAT('提取标签: ', content))
  ) WITH (sync_mode='async', max_retries=2),
  emb VECTOR(4) AI COLUMN (
    AI_EMBED('embed_model', content)
  ) WITH (sync_mode='async', max_retries=2)
);
SHOW CREATE TABLE docs;
SHOW AI COLUMNS FROM docs;

INSERT INTO docs(id, content) VALUES (1, '数据库文本检索');
UPDATE docs SET content='新的正文' WHERE id=1;
ALTER TABLE docs RETRY AI COLUMN tags WHERE status='FAILED';
ALTER TABLE docs RETRY AI COLUMN tags WHERE id=1;
SET SESSION ai_column_strict_read=ON;
```

模型和 Endpoint 仍使用 `dbms_ai_service` 注册。`AI_COMPLETE` 支持字符串、JSON 和数值结果列；`AI_EMBED` 对应 VECTOR。结果列必须允许 NULL，不能作为主键，也不能由业务 INSERT/UPDATE/LOAD DATA 直接赋值。隐式 INSERT 列表不包含 AI 结果列。

只支持 `sync_mode='async'`；省略时仍为 async。`max_retries` 默认 2，必须为非负整数，表示初次尝试后的重试次数。表达式顶层须为 `AI_COMPLETE` 或 `AI_EMBED`，模型名为非空字符串常量；输入可以组合确定性标量表达式及普通列。禁止子查询、不确定性函数、AI 列或生成列依赖、嵌套模型调用和自引用。省略 `AI_EMBED` 的维度时，AI 列使用目标 VECTOR 的维度。显式指定的维度必须与目标 VECTOR 一致，写入时还会验证实际返回维度。

同类型 AI 列可通过 MODIFY 修改规则；修改现有 AI 列的结果类型暂不支持。普通列与 AI 列之间不能通过 MODIFY 转换，应使用 ADD COLUMN。定义生成规则还需要创建者具有 ACCESS AI MODEL 权限；后台系统连接不能用来绕过该检查。没有实现 AI 列之间的链式依赖。

## 事务与执行

任务采用行内持久化 outbox：每张表有隐藏的 `__ai_column_state`，每个 AI 列另有一个同类型隐藏暂存列。它们与业务行使用相同的存储、日志、事务和删除路径。不存在独立于业务事务提前提交的内存任务队列。

- INSERT 的 NULL 状态即持久化待处理任务。工作线程只读取已提交数据，ROLLBACK 不留下任务，也不调用模型。
- UPDATE 检查实际变化的依赖列及主键，使用原生 DML 在同一事务内将相关结果和暂存值失效，并移除旧请求归属。字符串采用字节比较，避免大小写或重音不敏感排序规则掩盖模型输入变化。无关更新及相同值更新不重新计算。
- 自动更新时间列的变化也参与依赖分析；内部领取、暂存、发布和条件重试不会触发业务 `ON UPDATE` 时间戳。
- DELETE 删除行及其行内任务。工作线程只进行带条件 UPDATE，不会通过 INSERT 恢复已删除行。
- 四个工作线程通过带条件的 UPDATE 领取任务。租约、随机 owner、服务进程实例标识、表 ID 和 schema version 共同约束请求归属；重启后可立即回收旧实例的在途任务。
- 模型调用使用已有 AI 函数的 SQL 执行路径。HTTP 期间不持有业务事务或行锁。工作线程内关闭 AI 客户端的额外隐式重试，以持久化 attempts 为准；普通 AI 函数保留原行为。
- 成功结果先严格转换到隐藏暂存列；转换失败与网络、响应错误一样计入有限重试。成功暂存会持久化，后续尝试和进程恢复复用该结果。
- 同行同次变更的一组 AI 列全部达到终态后，通过一个原生 UPDATE 事务发布结果与状态。成功列 READY，耗尽重试的列 FAILED；发布前可见结果均为 NULL。
- 所有后台写回均再次验证 owner 和当前表定义。依赖更新、主键更新、删除或规则变化使旧请求失去归属，迟到响应不能覆盖新结果。

JSON 及数值列在 Completion 的系统消息中携带目标 SQL 类型和输出格式。原始 Prompt 渲染结果继续作为用户消息，Embedding 输入保持原样。暂存、失效和发布通过原生列赋值维护向量索引，因而与数据一起提交或回滚。

外部服务不参与数据库事务，发生“上游完成但响应丢失”或进程在响应暂存前中断时，重试可能重复调用上游；这里提供结果一致性及成功暂存复用，不承诺外部推理 exactly-once。

## 状态、重试和严格读取

NULL 结果不代表任务状态：NULL 输入的 Embedding 可以是 READY；PENDING 和 FAILED 结果也为 NULL。状态存放在 `__ai_column_state` 的 `columns.<column_id>.status`，缺少该列条目视为 PENDING。`SHOW AI COLUMNS` 返回表达式、异步配置和定义信息。可通过系统表查询列 ID 后查看诊断状态，例如：

```sql
SELECT column_id FROM oceanbase.__all_column
WHERE table_id = <table_id> AND column_name = 'tags';
SELECT id, JSON_EXTRACT(__ai_column_state, '$.columns."<column_id>".status')
FROM docs;
```

系统用户可查询 `oceanbase.__all_ai_column` 和 `oceanbase.__all_ai_column_task`。前者从表 Schema 展示列定义和隐藏列 ID，后者在当前事务的快照中展开待处理任务。任务完成、业务行删除或事务回滚后，相应任务会随行内状态从目录中消失。

`RETRY AI COLUMN` 是原生事务性 UPDATE，允许对 READY 行重新生成，也支持零行命中。只失效指定列及选中行。WHERE 中未引用的 `status` 是该 AI 列状态伪列；反引号引用的 `` `status` `` 是业务列。只读 AI 结果和内部暂存列的赋值权限由内核上下文控制，没有可供 SQL 用户开启的维护权限开关。

`ai_column_strict_read` 为会话变量。打开后，语句引用的每个 AI 列只要有任意一行未 READY，就在执行主计划前报错，包括查询条件只命中 READY 行或优化为零行的情况。只读取普通列或另一全部 READY 的 AI 列不受影响。SELECT、UPDATE、DELETE 和预备语句都使用相同检查。

引用列集合保存在物理计划中；检查在每次执行时读取会话开关。检查使用调用者的事务和主语句的 MVCC 快照，能看到事务内未提交的失效，也不会因检查与主查询快照不同而读到未就绪结果。

## 测试

已有 CMake 单元测试发现机制会编译新增的 parser、resolver 和 schema 测试。运行：

```bash
cmake --build build_release --target seekdb sql_tests share_tests storage_tests -j2
./build_release/unittest/run_tests.sh \
  -R '^(sql|share|storage)_tests_shard_' --output-on-failure
```

五个 Mysqltest 分别使用 19120～19124 端口的确定性 Mock，不需要真实模型凭据。在专用测试环境先启动：

```bash
for port in 19120 19121 19122 19123 19124; do
  python3 tools/deploy/mysql_test/test_suite/ai_function/include/ai_column_mock.py \
    --port "$port" >"/tmp/ai-column-mock-$port.log" 2>&1 &
done
```

按顺序运行 `ai_column_ddl`、`ai_column_t1_dml`、`ai_column_worker`、`ai_column_retry_strict`、`ai_column_vector_index`，使用仓库 Mysqltest 框架或兼容客户端的 mysqltest。运行前须设置 `MYSQL_TEST_DIR` 为 `tools/deploy/mysql_test` 的绝对路径，并设置 `@mysqltest_mode='mysql'`。结果文件位于 `test_suite/ai_function/r/mysql/`。每次独立运行前等待对应 Mock 的 `/stats.active` 为 0，再 POST `/control` 重置统计和规则：

```bash
curl -fsS -H 'Content-Type: application/json' \
  -d '{"reset":true,"rules":[]}' http://127.0.0.1:19122/control
```

Mock 提供 `/health`、`/control` 和 `/stats`；规则支持文本/路由选择、延迟、429/5xx、先失败若干次、非法响应、错误维度、强制文本及响应丢失。统计记录每次实际上游到达、尝试次数、结束时间和并发峰值。测试断言包含实际调用次数，不以入队代替模型完成。

`unittest/sql/ai_column/test_ai_column_recovery.py` 是额外的 Linux 集成测试：显式核对调用者提供的 PID、可执行文件、实例目录和端口后 SIGKILL 专用实例，再使用相同参数重启。它会验证暂存结果恢复、180 秒旧租约的立即回收、两列原子发布以及已成功列不被重复调用。仅对可中断的专用实例运行，执行环境须具有启动 seekdb 所需的动态库路径：

```bash
python3 unittest/sql/ai_column/test_ai_column_recovery.py \
  --pid <owned_test_server_pid> --server "$PWD/build_release/src/observer/seekdb" \
  --base-dir <absolute_dedicated_instance_dir> --port <test_sql_port> \
  --mysql <absolute_obclient_path> --restart-log /tmp/ai-column-restart.log
```

测试打印重启后的 PID，即使后续断言失败也可据此清理。重启后保留实例进程供后续测试使用。认证通过客户端原有环境配置，例如 MYSQL_PWD；不要把真实凭据写入测试。

## 当前验证范围与限制

本地使用 RelWithDebInfo 原生构建、专用 seekdb 实例及上述 Mock，覆盖 DDL、DML 回滚、条件重试、严格读取、故障转换、分组发布、迟到响应和 HNSW/VSAG 索引。官方 Q2.3 测试及评测网关原本不在当前分支，本次增加的是可复现的本地回归，不能据此宣称官方分数。

调度目前扫描 AI 表中的待处理状态，尚未增加独立待处理索引；大表下轮询成本仍需正式性能评测。模型请求使用四个工作线程；没有跨 Endpoint 同 URL 的统一并发配额或自适应限流。自动重试按行内持久化次数执行。AI 定义与业务触发器、依赖列重命名/删除等复杂 DDL 组合尚未纳入本次回归，后续扩展应补充专门验证。

### 本地验证记录（2026-10-27）

| 验证 | 结果 |
| --- | --- |
| RelWithDebInfo 原生构建 | seekdb、sql_tests、share_tests 构建成功；storage_tests 参与回归 |
| C++ 单元测试 | SQL 43 项、Schema 2 项、Storage 6 项通过；含原有 AI 函数及全文相关回归 |
| 五组 Mysqltest | DDL、DML、worker、retry/strict、vector/index 全部通过 |
| 网络与转换故障 | 429/503、非法响应、非法 JSON/数值、字符串超长、向量维度错误、响应丢失通过 |
| 中断恢复 | 最终产物 SIGKILL 后约 1.81 秒恢复完成；文本实际调用 1 次，向量实际调用 2 次（含中断请求） |
| 代码清单检查 | SQL 源文件、SQL 头文件及依赖方向、Share 头文件归属检查通过 |

上述恢复时间是本机单个故障场景的观测值，包含重启过程，不是统一评测环境的完成延迟或性能成绩。测试均使用 Mock，没有调用真实模型。
