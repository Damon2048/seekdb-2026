# Q3-v2：全文索引调优

本轮在已有 Q3 优化上减少文档分词与查询分词的同步开销、词典区间查找和停用词检查成本。没有修改分词规则、排序规则、查询评分、索引格式、构建并行度或编译选项。

## 瓶颈依据与实现

已有 `q3-fts-tuning.md` 记录了分词采样。本轮进一步检查实际调用链：

- TOKENIZE、索引构建、优化器提取查询词及执行期查询分词，都在调用栈内创建词频表，同步完成解析和消费；原 `ObFTWordMap` 每次查找、累计及清空仍走桶锁。改用 `NoPthreadDefendMode`，所有调用点统一使用类型别名。共享词典与停用词集合的同步机制保留。
- `ObFTParseHelper::segment` 对刚创建的空表也调用 `reuse()`，逐桶清理没有节点的表。现在只在表非空时清理；重复使用非空表的语义保留。
- `find_first_char_range` 对每个字符线性遍历词典区间。安装缓存时检查区间有序且不重叠，满足条件时二分定位，再检查区间结束边界。无序、重叠、异常边界使用原来的首个匹配线性路径。
- `check_stopword` 对同字符集输入仍创建临时分配器并调用通用转码。相同字符集直接使用原字节，但仍按停用词表的 `UTF8MB4_GENERAL_CI` 比较，保留大小写、重音及尾随空格等价性。其他输入保留转换及错误路径。

本轮没有对每项修改进行独立消融实验，不能把整体计时变化分别归因给上述各项。

## 正式基准来源

`tools/benchmark/fts_large_bench*` 五个文件原样取自官方提交
`5bce9e06d1281347ad61344e4b01fab9158c58a2`，下载时校验 Git blob，验证后再次校验 SHA-256。脚本、SQL、生成数据、固定基线、计时与评分逻辑均未修改。原始文件哈希在 `q3-v2-measurements.json`。

## 正确性验证

- Release Unity 的 `seekdb`、`storage_tests` 构建通过。
- `storage_tests` 的 8 项测试全部通过；既有耗时微基准仍默认禁用。
- 新回归覆盖二分区间的端点、间隙、空表、Unicode，以及重叠区间线性回退；停用词覆盖启用的 UTF8MB4/binary 输入、大写、重音、尾随空格和不支持的排序规则错误。
- Mysqltest 的 `fts_hot_paths`、`tokenize_function`、`cn_word` 均按已有期望结果通过。专用实例创建了测试所需的 admin 账户。
- 与保存的旧二进制逐字节比较 IK/BENG 分词输出，以及完整 9,333 个匹配文档 ID；各轮重建数据后再次比较，均一致。
- 四轮正式脚本的命中数均为 8001 / 11000 / 7332 / 20。

## 本地计时与限制

测试在 WSL2、Clang 17、RelWithDebInfo/Unity 下进行，实例设置 `cpu_count=2`、`memory_budget=2G`、`datafile_size=128M`、`log_disk_size=2G`。专用实例目录位于 `build_release/q3-v2-validation/instance`，仅包含测试数据。测试不与编译或采样并行运行。

默认参数完整执行：20,000 行、每批 500 行、分词 3,000 次、查询 200 次、三组采样、预热 30 次、`SKIP_LOAD=0`。稳定轮次按 A/B/B/A 执行，A 为保存的旧二进制，B 为本轮二进制。下表是两轮 A 与两轮 B 各自的算术平均；提升率按题目定义计算，退化项保留。

最初的计时出现负耗时。诊断记录发现 WSL 自动校时约每 32 秒将 realtime 回拨 1.38 秒，这组报告不用于收益计算。随后仅在稳定四轮执行期间临时停止 `systemd-timesyncd`，每 100 ms 对比 realtime 与 monotonic，未发现超过 50 ms 的跳变；结束后已经恢复服务并确认 active。未改动基准脚本。受影响的原始报告和时钟诊断也保存在 JSON 中，没有隐藏。

**对比来源限制：** A 是任务开始时保存的已有构建，并非重新从 HEAD 全量编译的对照版本。其生成版本标记为 `b975d324b`，本轮构建生成版本标记为 `32f6c86a6`；这些生成文件可能滞后于源码。已核对旧标记与起始 HEAD 的相关 FTS 源码无差异，但不能排除其他模块或构建产物差异。因此以下是这两个本地二进制的比较，不是严格隔离所有因素后的单独代码收益证明。重复次数有限，也不能消除所有系统波动。

| 指标（构建为秒，其余为毫秒） | A 平均 | B 平均 | 耗时下降 |
| --- | ---: | ---: | ---: |
| `build_ik_all_sec` | 8.67300 | 8.30700 | +4.22% |
| `build_ik_content_sec` | 6.47000 | 5.96000 | +7.88% |
| `build_beng_en_sec` | 3.66500 | 3.34950 | +8.61% |
| `tokenize_ik_avg_ms` | 0.44565 | 0.42415 | +4.82% |
| `tokenize_beng_avg_ms` | 0.39170 | 0.36600 | +6.56% |
| `query_cn_avg_ms` | 2.49955 | 2.62315 | -4.94% |
| `query_beng_avg_ms` | 3.43705 | 3.40160 | +1.03% |
| `query_mixed_avg_ms` | 2.74185 | 2.66405 | +2.84% |
| `query_limit_avg_ms` | 3.40260 | 2.99030 | +12.12% |

构建类别下降 6.90%，分词类别下降 5.69%，查询类别下降 2.76%；三类等权综合下降 **5.12%**。没有宣称本轮达到综合耗时下降 50% 的目标。

四轮直接使用固定 CI 基线换算均为 100/100。这同时发生在 A 和 B 上，说明该数值不能用于证明本轮满分或改善幅度；正式成绩仍需统一 CI 环境评测。本报告以同机 A/B 相对结果为主要参考。

## 复现

```bash
./build.sh release --make -j4
cmake --build build_release --target storage_tests -j2
./build_release/unittest/run_tests.sh -R '^storage_tests_shard_' --output-on-failure
```

测试运行需要仓库依赖库可被动态加载器找到。专用实例启动后按 Q3.md 设置 MYSQL 和 MYSQL_VERBOSE，分别保存各轮报告：

```bash
LABEL=local SKIP_LOAD=0 OUTPUT=/tmp/q3-report.txt bash tools/benchmark/fts_large_bench.sh
python3 tools/benchmark/fts_large_bench_score.py /tmp/q3-report.txt
```

每轮使用新报告文件。脚本会删除并重建 `fts_large_bench` 数据库，只能在专用测试实例运行。本机启动/停止测试实例时收到 SIGTERM 后退出码为 -9；未将其记为正常关闭验证通过。

原始稳定报告、受时钟干扰的报告、逐项数值、配置、哈希和汇总计算见 `q3-v2-measurements.json`。参考研究包括公开 PR #2057、#1645、#2111、#2302；本轮实现基于当前仓库独立修改，没有直接合并这些 PR。
