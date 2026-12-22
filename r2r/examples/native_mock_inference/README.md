# C++ mock 推理与外部动态库

这是一个可运行的有状态 C++ 原语示例。算法结果是确定性 mock，不加载真实神经网络，也不需要 GPU、OpenCV 或 ROS。

最值得先看的文件是 [primitive.cpp](primitive.cpp)：它使用 `init / execute / cleanup` 管理模型，通过一个与 R2R 无关的模型 SDK 做检测。需要声明哪些参数和端口放在 [r2r_package.yaml](r2r_package.yaml)；动态库依赖放在 [CMakeLists.txt](CMakeLists.txt)。

## 示例包含什么

- 初始化：选择 `model_id`、`seed` 和模拟加载耗时，创建模型句柄。
- 状态复用：返回 `load_id`、Worker PID、请求数、帧数、失败数和取消次数。
- 批量处理：支持最多 128 帧、置信度阈值和每帧耗时，返回归一化检测框。
- 两种输入：内置合成帧，或从 RPC `frame` 端口读取原始二进制 Blob。
- 两种输出：JSON 执行结果，或同时在 RPC `report` 端口返回 JSON 文件内容的 Blob。
- 故障与取消：指定帧注入失败；长批次检查取消标志并返回已完成帧数。
- 动态库：原语直接依赖模型库，模型库再依赖评分库；两层依赖都随包部署。

```text
Native Worker
  └── lib/primitive.so
        └── libmock_engine.so.1     模拟外部模型 SDK
              └── libmock_score.so.1   模拟间接依赖
```

两份 mock 库的源码在 `vendor/`，只是为了让示例无需安装真实供应商 SDK。它们分别编译为独立共享库，公共接口没有 R2R 类型。接入真实库时可以换成 `find_package` 或 CMake `IMPORTED` target；原语的生命周期结构保持一致。

## 编译与安装

从 `r2r/` 目录运行：

```bash
./build/bin/r2r_cli build ./examples/native_mock_inference
./build/bin/r2r_cli pack ./examples/native_mock_inference --out /tmp/native-mock.tar.gz
./build/bin/r2r_cli install /tmp/native-mock.tar.gz \
  --config ./examples/native_mock_inference/config/node.yaml
```

安装目录为 `examples/native_mock_inference/work/cpp/R2R_Example_NativeMockInference/`。包内形态：

```text
r2r_package.yaml
native-build.json
runtime-libraries.txt
lib/
  primitive.so
  libmock_engine.so.1
  libmock_engine.so.1.2.0
  libmock_score.so.1
  libmock_score.so.1.2.0
```

SONAME 名和完整版本名是普通文件副本；部署不依赖软链接。RPC Blob 示例显式使用 `depends_on` 等待生产步骤完成，数据连线本身不代替这条执行依赖。可以用 `--build-dir DIR` 在其他目录构建，打包时传同一个选项。

CMake 中只有两种声明需要区分：

```cmake
r2r_add_primitive(NativeMockInference
    SOURCES primitive.cpp
    MANIFEST r2r_package.yaml
    LIBRARIES mock_engine
    RUNTIME_LIBRARIES mock_engine mock_score)
```

`LIBRARIES` 是业务链接依赖；`RUNTIME_LIBRARIES` 是需要复制进包的共享库 target。SDK 不自动遍历所有系统库，间接依赖需要显式列出。系统运行库、驱动库与私有算法库应分别管理。

原语和自建私有库使用 `$ORIGIN` 查找相邻库。预编译 IMPORTED 库只会复制，不会被 SDK 自动修改；需要供应商提供正确的搜索路径，或在分发副本上设置合适的路径。`LD_LIBRARY_PATH` 中的开发机目录不应成为包能正常运行的前提。

## 运行任务

先启动示例自己的 daemon（端口 17447 / 31928，socket 单独命名）：

```bash
./build/bin/r2r_daemon ./examples/native_mock_inference/config/node.yaml
```

另一个终端运行：

```bash
# 两批推理后查询统计；固定一个 Worker，便于观察模型复用。
./build/bin/r2r_cli --socket /tmp/r2r_native_mock.sock run native_mock_batch --wait

# 第一步生成二进制报告；第二步把报告当作 mock 输入帧，演示 RPC Blob 路由。
./build/bin/r2r_cli --socket /tmp/r2r_native_mock.sock run native_mock_blob --wait

# 约 12.8 秒的长批次，可在执行期间取消。
./build/bin/r2r_cli --socket /tmp/r2r_native_mock.sock run native_mock_cancel
./build/bin/r2r_cli --socket /tmp/r2r_native_mock.sock cancel SESSION_ID
```

第一、第二批的 `runtime.load_id` 应相同，最后的统计应有 `requests: 2`、`frames: 5`。进程池的实例缓存是尽力复用：这个示例固定一个 Worker；实际多 Worker 场景各自持有实例，换出空闲 Worker 后也会重新初始化模型。

单次 `infer` 的结果结构：

```json
{
  "mock": true,
  "request_id": "batch-1",
  "status": "completed",
  "requested_frames": 3,
  "completed_frames": 3,
  "results": [
    {
      "frame_index": 0,
      "input_bytes": 256,
      "detections": [
        {"class_id": 0, "score": 0.75, "bbox": [0.05, 0.1, 0.15, 0.2]}
      ]
    }
  ],
  "runtime": {
    "model_id": "mock-detector-v1",
    "engine": "mock-engine/1.0 (no real inference)",
    "load_id": "<worker-pid>-<load-time>",
    "pid": 12345,
    "requests": 1,
    "frames": 3,
    "failures": 0,
    "cancellations": 0
  },
  "elapsed_ms": 60
}
```

上面仅展示结构，检测项已节选，分数与耗时是说明值。检测结果由输入字节、seed 和阈值确定；不会依据 request ID 或执行次数随机变化。

## 修改参数观察行为

| 字段 | 所在位置 | 用途 |
| --- | --- | --- |
| `model_id` / `seed` | `preload` 初始化配置 | 改变模型身份/确定性结果；配置变化会重建实例 |
| `load_delay_ms` | `preload` 初始化配置 | 模拟耗时加载，范围 0–2000 |
| `action: stats` | `params` | 只查询缓存实例的计数，不触发推理 |
| `source` | `params` | `synthetic` 或 `blob`；后者需要连接 RPC `frame` 输入 |
| `batch_size` | `params` | 每次请求 1–128 帧 |
| `score_threshold` | `params` | 0–1；设为 1 时无检测项 |
| `frame_delay_ms` | `params` | 每帧模拟耗时 0–1000 ms，分片等待以响应取消 |
| `return_blob` | `params` | 同时在 `report` 输出端口返回 JSON 报告 Blob |
| `inject_failure_at` | `params` | 从 0 起的帧序号；默认 -1 表示不注入故障 |

整个请求先校验再更新计数。处理途中故障会记录已经处理的帧，并增加失败计数；后续请求仍可复用已加载模型。主动取消会尽快结束批次，运行时任务状态仍按会话取消语义处理。

## 验证

```bash
ctest --test-dir build -R native_mock_inference_e2e --output-on-failure
```

或直接运行：

```bash
python3 examples/native_mock_inference/tests/run_e2e.py \
  --build build --python-home /usr/local
```

测试会编译、打包，然后移走源码和构建目录，确认安装包独立运行；同时验证版本化 SONAME 普通文件、两层依赖、IMPORTED 库、缺失间接依赖的报错、模型缓存/配置变化、失败恢复、Blob 收发、命名任务和取消。使用独立临时目录、随机端口，仅清理自己启动的进程。
