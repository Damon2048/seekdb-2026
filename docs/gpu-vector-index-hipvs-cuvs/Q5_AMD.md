# Q5：AMD

## 基线

本分支直接基于官方 V5 冻结 Tag，未合入其他赛题的功能。
[官方分支](https://github.com/zihaomu/seekdb/tree/amd-oceanbase-official-contest-base-v5)
与 Tag `amd-cagra-contest-baseline-v5` 实际指向：

```text
634888d9b037153fa143d2c913ba4b25503e1d62
```

题面中的 `634888d9b837153fa143d2c913ba4b25503e1d62` 与上述引用不同，无法拉取。
提交前检查实际冻结点的祖先关系：

```bash
git merge-base --is-ancestor 634888d9b037153fa143d2c913ba4b25503e1d62 HEAD
```

## 实现

所有输入、SQL、FP32/L2 数据与主键语义保持不变；没有修改 hipVS/cuVS。
构建和搜索仍调用固定 hipVS 的 CAGRA 实现。

- 构建使用 NN-Descent，输出图度 32、中间图度 64、迭代上限 10。相较 V5 的
  128/256/100，减少局部近邻更新、裁剪和持久化工作。
- 单行查询使用 hipVS `MULTI_CTA`，`itopk_size=max(default,32768,4*k)`，
  `search_width=4`，用更宽的并行搜索补足较小图的召回。真正的多查询批次保持
  `AUTO` 和原有 `max(default,512,4*k)` 预算。选择只取决于调用的查询数，
  不识别数据集、评测阶段或查询内容。
- 复用同步的 32 MiB 大栈工作线程；每个索引复用搜索参数、显存与 pinned host
  查询工作区。在 hipVS 的同一 stream 上传、搜索、下载，最终同步后才发布结果。
  超过 64 MiB 的临时查询工作区在调用结束后释放；索引释放时清理其全部资源。
  GPU 句柄析构也在该线程执行，避免定时清理线程的小栈进入 HIP；替换图时的嵌套
  释放直接在当前 GPU 工作线程完成，防止自等待。
- `OBCUVS03` 快照只在 hipVS 图文件中保存一次完整原始 FP32 数据，外层保存
  ID 映射。重载后直接在 GPU 上查询，只有后续变更/过滤兼容路径需要时才通过
  `cuvsCagraIndexGetDataset` / `cuvsMatrixCopy` 恢复额外的 CPU 副本。图和全部
  GPU 查询数据均在首条查询前准备完成。仍可读取 V5 的 `OBCUVS02` 快照。
- `lib=vsag` 保持 CPU 建表、建索引和查询路径。没有为只读 `lib=cuvs` 索引额外
  构建 VSAG 图，没有跨轮图、索引文件或查询结果缓存。

参数必须联合验证。仅缩小图并保留较小搜索预算时，256 维高斯压力测试出现明显
召回退化，未采用该组合。最终参数的质量、时间及资源记录见下文测量报告。

### 关键调用链

`src/observer/vector_index/ob_plugin_vector_index_adaptor.cpp` 按 `lib=cuvs` 标记
索引句柄；`src/oblib/lib/vector/ob_vsag_adaptor.cpp` 收集向量/VID，并在
`fserialize → ob_cuvs_serialize` 中完成离线 GPU 建图。查询入口使用
`ob_cuvs_try_search`，bridge 返回的行偏移通过 VID 映射交还原有 SQL 主键处理链。
因此必须一起测量扫描、建图、快照、重载与首查询。

```mermaid
flowchart LR
  A[离线 CREATE VECTOR INDEX] --> B[扫描并 add_index 收集 FP32 与 VID]
  B --> C[fserialize：大栈线程调用 GPU CAGRA build]
  C --> D[持久化图、FP32 数据与 VID]
  D --> E[fdeserialize：重载 GPU 图]
  E --> F[单条近似 SQL：GPU CAGRA search]
  F --> G[行偏移转 VID，再映射 SQL 主键]
```

## 统一编译

不新增生产依赖，原样使用组织方命令和冻结依赖环境：

```bash
HIPVS_ROOT=/opt/hipvs ROCM_ROOT=/opt/rocm \
  tools/hipvs_bridge/build.sh /work/q5-bridge/libseekdb_cuvs_bridge.so

cmake -S . -B build_release -G "Unix Makefiles" \
  -DCMAKE_BUILD_TYPE=RelWithDebInfo \
  -DOB_ENABLE_UNITY=ON \
  -DOB_USE_LLD=ON \
  -DOB_BUILD_CUVS=ON \
  -DOB_BUILD_CUVS_TRACE=OFF \
  -DCUVS_BRIDGE_LIB=/work/q5-bridge/libseekdb_cuvs_bridge.so

cmake --build build_release --target seekdb
```

基线先从源码完整编译并保留独立可执行文件与 bridge，随后在同一源码构建目录
应用候选修改并增量编译。两个运行版本使用各自的动态库目录；候选来自源码编译。
设置 `CARGO_NET_OFFLINE=true` 验证离线 Rust 依赖；编译并发通过 `MAKEFLAGS=-j8`
限制，没有追加或修改上面的 CMake 选项。

## 测试入口

以下测试不需要 GPU；bridge 测试替身只存在于 `unittest/`，不参与生产链接：

```bash
python3 unittest/oblib/lib/vector/test_cuvs_bridge.py -v
python3 unittest/oblib/lib/vector/test_q5_benchmark.py -v
mkdir -p build_release/q5-validation
g++ -std=c++17 -pthread -Isrc/oblib \
  -Ideps/3rd/usr/local/oceanbase/deps/devel/include \
  unittest/oblib/lib/vector/test_cuvs_worker.cpp \
  deps/3rd/usr/local/oceanbase/deps/devel/lib/libgtest.a \
  deps/3rd/usr/local/oceanbase/deps/devel/lib/libgtest_main.a \
  -o build_release/q5-validation/test_cuvs_worker
build_release/q5-validation/test_cuvs_worker
python3 tools/module_check/module_layer_check.py
```

真实 GPU bridge 的保存、重载、形状校验和 FP32 数据逐字节恢复：

```bash
g++ -std=c++17 tools/hipvs_bridge/test_persistence.cpp -Itools/hipvs_bridge \
  -L/work/q5-bridge -lseekdb_cuvs_bridge -Wl,-rpath,/work/q5-bridge \
  -o /work/test_persistence
/work/test_persistence write /work/q5-index.bin
/work/test_persistence read /work/q5-index.bin
```

SQL 生命周期测试使用随机专用数据库，包含 CPU/GPU 离线 DDL、负数及非连续主键、
Top-10/100 完整性、重启后结果一致性，以及删除/插入后的兼容路径。两阶段之间必须
正常停止并用相同数据目录重启候选服务。DROP 后再持续查询 20 秒，覆盖异步清理：

```bash
python3 unittest/oblib/lib/vector/q5_lifecycle.py --phase before \
  --mysql /path/to/mysql --port 2881 --state /work/lifecycle.json
# 正常停止并重启该测试实例，然后：
python3 unittest/oblib/lib/vector/q5_lifecycle.py --phase after \
  --mysql /path/to/mysql --port 2881 --state /work/lifecycle.json
```

## 数据与计时复现

`q5_benchmark.py` 的 prepare 阶段需要 NumPy；运行和比较阶段仅依赖 Python 标准库及
MySQL CLI。准备数据、精确 Ground Truth、导入和服务启动均在计时外。

公开 SIFT 来自 [ANN-Benchmarks 的 SIFT 文件](https://ann-benchmarks.com/sift-128-euclidean.hdf5)，
下载文件 SHA-256：

```text
dd6f0a6ed6b7ebb8934680f861a33ed01ff33991eaee4fd60914d854a0ca5984
```

取 `train[:250000]` 和 `test[:4096]`，重新针对这 250K 行计算精确 Top-100，不能
直接使用原始 1M 数据集的 Ground Truth。FP32 raw 与 fvecs 均可输入：

```bash
python3 unittest/oblib/lib/vector/q5_benchmark.py prepare \
  --name SIFT250K-public-prefix --dim 128 --format raw \
  --base /work/data/sift250k.raw --queries /work/data/sift4096.raw \
  --output /work/q5-data/sift
```

256 维数据独立生成，完全无关 Hidden250K；脚本同时支持聚类和高斯分布，并生成
唯一、非连续、含负数的 int64 主键。固定种子和 NumPy 版本记录在 generation.json：

```bash
python3 unittest/oblib/lib/vector/generate_q5_synthetic.py \
  --output /work/raw256 --distribution gaussian --queries 512 --extend-queries 4096
python3 unittest/oblib/lib/vector/q5_benchmark.py prepare \
  --name Gaussian256-250K-independent --dim 256 --format raw \
  --base /work/raw256/base.raw --queries /work/raw256/queries4096.raw \
  --ids /work/raw256/ids.txt --output /work/q5-data/gaussian256
```

实测高斯查询集的前 512 条先用于诊断，随后以第二个固定种子 20261106 补齐至
4096 条，主键映射保持原样。精确输入摘要均保存于测量 JSON，不把合成数据称为
正式隐藏数据。所有文本向量用 9 位有效数字输出，往返保持原始 FP32 值。

另外以 `generate_q5_synthetic.py --distribution gaussian --query-mode independent
--queries 512` 生成独立随机查询，按同样的 prepare 方法计算 Ground Truth，再用
`q5_bridge_probe.py --nq 512` 分别测量冻结 bridge 和候选 bridge。该组仅用于质量
压力诊断，不参与 4096 条 SQL 的吞吐门槛或加权性能计算。

每个版本从独立空实例开始，保持完全相同的配置；每次测量新建随机
`q5_bench_<uuid>` 数据库，导入无索引的新表，结束后只删除自己的数据库。
本报告使用下列服务参数，`/work/run` 必须是该次运行独占的新目录；基线和候选
分别设置对应的二进制、bridge 动态库路径。两次运行之间正常停止前一个服务：

```bash
export OMP_NUM_THREADS=16 OPENBLAS_NUM_THREADS=16
export LD_LIBRARY_PATH=/work/q5-bridge:/opt/hipvs/lib:/opt/rocm/lib
ulimit -n 65535
/work/seekdb --nodaemon --port 2881 --base-dir /work/run --data-dir /work/run/store \
  --parameter memory_budget=8G --parameter cpu_count=16 --parameter datafile_size=4G \
  --parameter log_disk_size=4G --parameter syslog_disk_size=256M \
  --parameter local_ip=127.0.0.1
```

```bash
python3 unittest/oblib/lib/vector/q5_benchmark.py run \
  --dataset /work/q5-data/sift --output /work/results/baseline-sift \
  --label baseline --library cuvs --mysql /path/to/mysql --port 2881 \
  --source-root /work/baseline-source --pid SERVER_PID \
  --vram-path /sys/class/drm/card1/device/mem_info_vram_used
```

候选换成其二进制、bridge、源码目录和 `--label candidate`。CPU 对比使用候选
二进制与 `--library vsag`。密码可通过 MySQL 自身的环境/配置机制提供，不写入脚本。

构建从固定 CREATE VECTOR INDEX 开始，到首条 Top-10 SQL 完成结束。随后分别执行
4096 条单行 Top-10/100 SQL，**不使用 batch_knn**。一条持久 MySQL CLI 连接通过额外
sentinel SELECT 确认请求边界；这一次额外往返计入所有版本的本地耗时。因此绝对
QPS 不应直接等同官方驱动结果。

输出包括输入/源码摘要、完整返回 ID、构建/首查询时间、Recall、QPS、近似 P95，
以及每 20 ms 采样的 RSS 和 GPU 总显存。GPU 必须独占；采样峰值不代替官方资源检查。
SIFT 按 baseline→candidate，256 维数据按 candidate→baseline 配对运行。

比较器检查逐数据集相对/绝对 Recall、查询吞吐及采集到的资源限制，计算加权几何
平均与条件性能分，始终不输出官方得分。传入合成数据时，输出保留其真实名称：

```bash
python3 unittest/oblib/lib/vector/q5_benchmark.py compare \
  --sift-baseline /work/results/baseline-sift/measurement.json \
  --sift-candidate /work/results/candidate-sift/measurement.json \
  --hidden-baseline /work/results/baseline-gaussian/measurement.json \
  --hidden-candidate /work/results/candidate-gaussian/measurement.json \
  --output /work/results/local-comparison.json
```

## 测量报告

正式 Hidden250K 未公开，其 Recall、配对加速及总分只能由组织方评测确认。
本报告不声称通过正式隐藏数据门槛。

### 最终 GPU 配对结果

2026-11-06 在新 AMD 实例上测量。GPU 为 gfx1100，PCI ID `0x744b`，可见显存
51,522,830,336 字节；容器限额为 **16 核 / 55 GiB**，低于正式评测的 24 核 / 96 GB。
ROCm 7.2.4、系统 GCC 13.3、CMake 3.31.10、Rust 1.97.1、NumPy 2.4.6。
项目 CMake 按默认逻辑使用冻结依赖自带的 Clang 17.0.6。
每个数据集、每个版本各一次，均为 250K FP32 向量、4096 条单行查询。

| 数据集 | 版本 | 构建含首查询（秒） | QPS Top-10 / 100 | Recall@10 / 100 |
|---|---|---:|---:|---:|
| SIFT 128 维 | 冻结 GPU 基线 | 20.183 | 141.00 / 135.70 | 0.999951 / 0.999963 |
| SIFT 128 维 | GPU 候选 | 5.414 | 868.27 / 667.54 | 0.999951 / 0.999985 |
| 独立 Gaussian 256 维 | 冻结 GPU 基线 | 22.056 | 125.39 / 122.75 | 0.983350 / 0.947739 |
| 独立 Gaussian 256 维 | GPU 候选 | 7.077 | 585.78 / 535.16 | 0.998706 / 0.996084 |

SIFT 构建加速 **3.728×**，Gaussian 构建加速 **3.117×**。将这两组本地数据按
40%/60% 加权，构建加速 **3.348×**，查询加速 **4.886×**，达到本地代理测试的
3.0× / 1.5× 目标。这里第二项是独立生成的 Gaussian 数据，不能据此宣称正式满分。

候选采样显存峰值分别为 640,311,296 / 768,868,352 字节，约为同轮基线的
69.1% / 83.0%；候选 RSS 峰值分别为 1,716,629,504 / 2,971,561,984 字节。
本地已采集的 ID、Recall、相对吞吐及资源检查无失败；完整 P95、输入与源码摘要、
条件性能分计算见 [机器可读记录](q5_amd_results/)。

独立随机查询的额外 512 条 bridge 诊断中，基线 Recall@10/100 为
0.945898 / 0.898750，候选为 0.997656 / 0.996172。该诊断不计入上表吞吐或加速比。

测量发生在最终 Git 提交前，候选记录中的 `dirty=true` 如实保留；报告生成时逐一
验证候选生产源码 SHA-256 与当前文件一致。较早的参数探索轮次未混入本表。

### CPU / GPU 构建对照

CPU 行使用同一候选二进制的 `lib=vsag`，其他 SQL 参数保持相同，计时同样包含首查询。

| 数据集 | CPU 构建（秒） | GPU 候选构建（秒） | CPU/GPU 耗时比 | CPU Recall@10 / 100 |
|---|---:|---:|---:|---:|
| SIFT 128 维 | 81.647 | 5.414 | 15.08× | 0.980981 / 0.949775 |
| 独立 Gaussian 256 维 | 178.520 | 7.077 | 25.23× | 0.389282 / 0.322959 |

两条路径的 Recall 不同，CPU/GPU 耗时比需要结合质量解读。CPU 建表、离线建索引、
查询及重启均可用；其 QPS/P95 也保存在测量 JSON 中。正式性能分仍按冻结 GPU
基线配对计算。

### 验证范围

- 无 GPU 的 20 项测试通过：5 项工作线程测试、9 项 bridge 生命周期/stream/错误
  注入测试、6 项测量与门槛计算测试；模块分层检查无新增违规。
- 在 AMD GPU 上，bridge 保存/重载及完整 FP32 逐字节恢复通过；SQL 的 CPU/GPU
  建索引、重启查询、删除/插入及 DROP 后持续 30 秒查询通过。
- 从冻结 V5 创建的 `OBCUVS02` 快照，换用候选服务重启、查询和变更亦通过。
- `rocprofv3` 的 bridge trace 记录到 10 次 NN-Descent local-join、GPU 图裁剪和
  `multi_cta_search` kernel。直接包裹 SQL 服务时，冻结基线也在 `ObTimer::init`
  阶段退出；运行后 attach 被容器拒绝 `PTRACE_SEIZE`（Operation not permitted）。
  因此没有声称完成本机 SQL 全链路 profiler 抽检；官方 `gpu_path` 仍须云端确认。
- OBLib terminal 检查未通过：本机缺少 Bazel 8.2.1，冻结基线自身的 header inventory
  已过期，另有既存的 Rust protocol 依赖/物理头文件检查问题。独立检出冻结点后，
  inventory 检查仍失败；本次仅登记新增私有头文件，没有重写无关的生成清单。
