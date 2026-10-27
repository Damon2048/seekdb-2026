# Q3：全文索引调优验证报告

本次优化集中在数据库内核的分词热路径，供 TOKENIZE、全文索引构建及查询词解析共用。
保留词典、分词规则、停用词、词频、排序和检索语义；没有修改公共排序或存储实现。

当前分支没有题目描述的官方 `fts_large_bench` 脚本和固定基线。以下使用仓库内新增的
`unittest/sql/benchmarks/fts_pipeline_bench.py` 做补充实验，不能据此计算比赛正式分数，
也不能声称达到综合耗时下降 50% 的目标。

## 瓶颈依据和修改

1. **重复词聚合**：原 `ObAddWord::groupby_word` 每次先查询哈希表，再覆盖写入。
   `ObHashTable::set_refactored` 的覆盖分支分配新节点、复制、替换并释放旧节点。
   改为现有 `set_or_update` 接口，在桶写锁内一次查找并原地累计，重复词无需替换节点。
   回调同时更新键，保持排序规则等价词的最后一次拼写，例如 `Café`、`CAFE`。
   首次计数仍为 1，后续按 `word_freq` 累加，与原行为相同。
2. **字符分类**：`ObFTCharUtil::do_classify` 只解码一次 Unicode 码点，按原顺序检查类别。
   UTF-8 和 UTF-16 代理项处理的区别及错误传播保持原样。
3. **IK 处理器分发**：`process_next_batch` 已取得当前字符及类别，直接将其传给各处理器的
   `do_process`，省去各处理器再次访问上下文的步骤。四种处理器不会改变当前字符位置。
4. **词典范围选择**：范围边界和查找键都是一个有效 UTF-8 字符，用 `ObString::compare`
   比较字节，省去反复进行的 UTF8MB4_BIN 排序规则分发。有效单字符的字节顺序与该排序规则相同。
   该替换只用于词典的首字符范围定位，不用于一般 SQL 字符串比较。

在完成前三项后的独立 `perf` 分词采样中，共取得 1,376 个用户态样本。
`ObCharset::strcmp`、`get_charset`、`is_argument_valid`、二进制比较分别占自身样本
5.16%、5.01%、3.12%、3.05%，`find_first_char_range` 占 2.98%。这些函数也有其他调用者，
不能把这些百分比全部当作本次优化可以消除的开销；采样用于定位第四项修改。
查询聚合采样共 1,082 个样本，主要热点是行解码、KV cache 和预取，说明该实验中的
查询耗时很大一部分来自取回主表数据，分词优化对它的影响有限。采样与正式计时分开运行。

## 实验条件与复现

- 原版代码：`d03a634997603e0cad59ac56ed2e88a6d5e54cfd`，修改前保存原生可执行文件及共享库。
- 优化版：本提交的四个内核文件修改；原版和优化版均使用同一个增量构建目录及配置。
- AMD Ryzen 7 6800H，WSL2 Linux 6.18.33.2；WSL 内存约 7.3 GiB。
- Clang 17，CMake `RelWithDebInfo`，`-O2 -g -DNDEBUG`，Unity build。
- seekdb 单个专用实例：`cpu_count=2`、`memory_budget=2G`、`datafile_size=128M`、
  `log_disk_size=2G`、`syslog_disk_size=256M`。原版和优化版顺序启动，复用相同实例目录。
- 2026-10-27 按原版、优化版、原版、优化版的顺序各运行两轮完整实验。
  每轮重新导入 20,000 篇混合语言文档及 20,000 篇英文文档，每批 500 行。
  分词每组 3,000 次，查询每组 200 次，各采样三组、预热 30 次；计时期间不并行构建或采样。
  汇总包含当日原版和最终优化版的全部完整实验；前一日和开发中间版本的实验不纳入。
- 数据生成种子固定为 20261026；数据 SHA-256：
  `a3a65cd87cc3684294ea14b0a4f2578e437f4163002d65b05a13e6a0d072b03a`。
- 实验脚本 SHA-256：
  `cd5774ef264d37a9cbff36e9b47fc52729ba6d54f99c381c233ae5d78e0e8c7b`。
  两版本使用完全相同的脚本、SQL 和参数。

在专用实例上分别运行原版及优化版：

```bash
python3 unittest/sql/benchmarks/fts_pipeline_bench.py \
  --client 'path/to/obclient --no-defaults -h127.0.0.1 -P2883 -uroot' \
  --label before --output /tmp/q3-before.json
```

切换到优化版后更换 `--label` 和 `--output`，保留默认参数，再完整重复一组。
脚本会删除并重建专用的 `q3_fts_bench` 数据库。构建指标计时完整 ALTER TABLE；分词通过
SQL BENCHMARK 重复执行；查询通过存储过程重复执行，并计算 COUNT 和 SUM(id)，包括取回数据的开销。
各组计时包含客户端启动及连接开销，不能与官方不同 SQL、数据集或计时方法的基线直接比较。

## 性能结果

最终数值和逐轮原始采样保存在同目录的 `q3-fts-measurements.json`，比较两轮完整报告的算术平均值。
改善率为 `(原版耗时 - 优化版耗时) / 原版耗时`，负数表示变慢，全部九项均保留。

| 指标 | 原版平均 | 优化版平均 | 耗时改善 |
| --- | ---: | ---: | ---: |
| `build_ik_all_sec` | 10.902041 s | 10.293537 s | +5.58% |
| `build_ik_content_sec` | 10.576897 s | 9.818039 s | +7.17% |
| `build_beng_en_sec` | 8.412852 s | 8.718757 s | -3.64% |
| `tokenize_ik_avg_ms` | 0.081032 ms | 0.066325 ms | +18.15% |
| `tokenize_beng_avg_ms` | 0.042652 ms | 0.035515 ms | +16.73% |
| `query_cn_avg_ms` | 25.778843 ms | 27.012653 ms | -4.79% |
| `query_beng_avg_ms` | 36.861726 ms | 38.977230 ms | -5.74% |
| `query_mixed_avg_ms` | 33.951408 ms | 33.536096 ms | +1.22% |
| `query_limit_avg_ms` | 2.370203 ms | 2.425531 ms | -2.33% |

分词结果显示明确收益；构建和查询包含退化项。两轮数据不足以把波动与这些阶段的真实变化完全分开，因此不据此宣称全面加速。

| 逐轮构建耗时（s） | 原版第 1 轮 | 优化版第 1 轮 | 原版第 2 轮 | 优化版第 2 轮 |
| --- | ---: | ---: | ---: | ---: |
| `build_ik_all_sec` | 11.110387 | 10.187641 | 10.693696 | 10.399433 |
| `build_ik_content_sec` | 10.174230 | 9.871224 | 10.979563 | 9.764855 |
| `build_beng_en_sec` | 8.363347 | 9.784014 | 8.462356 | 7.653500 |

单独的重复词聚合微基准使用同一个 `storage_tests` 可执行文件，分别装载保存的原版共享库和
优化版共享库，三次各处理 1,000,000 个重复词，并验证最终词频。字符上下文微基准同时保留，
但其小幅变化可能属于噪声，不作为独立收益承诺。该测试默认禁用，不设耗时通过阈值：

```bash
LD_LIBRARY_PATH=/path/to/original-library:/path/to/runtime-libraries \
  build_release/unittest/storage/storage_tests \
  --gtest_also_run_disabled_tests \
  --gtest_filter=FtsHotPaths.DISABLED_measure_hot_paths --gtest_repeat=3
```

| 微基准（三次中位数） | 原版 | 优化版 | 耗时改善 |
| --- | ---: | ---: | ---: |
| `character_context_ns_per_char` | 19.445 ns | 17.714 ns | +8.90% |
| `aggregation_ns_per_word` | 263.327 ns | 125.771 ns | +52.24% |

## 正确性与构建验证

- 原生 seekdb、`storage_tests`、`sql_tests` 构建成功。
- CTest 两个测试分片通过：6 个新增全文热路径单元测试、40 个已有 SQL 单元测试。
  覆盖 Unicode 边界、无效字节及不支持的字符集、单字符比较、排序规则等价词、哈希碰撞、
  重复计数、跨文档复用和错误返回。
- Mysqltest `fts_hot_paths`、已有 `tokenize_function`、已有 `cn_word` 均通过。
  新用例的期望结果先在原版内核记录并验证，再在优化版核对，覆盖 smart/max_word IK、BENG、
  space/ngram、全角和多语言字符、超过 IK 批次边界的长文本、自然语言/布尔查询、LIMIT、
  原表建索引以及更新、删除、插入后的 ID 和相关性分数。
- 每轮基准保存 8 种文本的完整 IK/BENG TOKENIZE 输出，以及四类查询的完整 ID/分数结果。
  对四份报告逐字节比较这些结果，不只检查命中数；汇总 JSON 保留其 SHA-256 和比较结果。

全部完整报告和采样日志位于本地忽略目录 `build_release/q3-validation/`。提交中的汇总保留
每次实验的全部计分同名指标、所有分词/查询采样、完整正确性快照的摘要以及实验脚本摘要，
用于复核；正式成绩仍需在补齐官方文件后由统一 CI 验证。
