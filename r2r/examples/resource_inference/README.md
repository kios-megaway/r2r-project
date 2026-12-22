# 通用资源层示例

本例以确定性模拟策略展示标准资源开发流程，同时提供 Python 和 C++ 实现。它不加载真实 VLA、不使用 GPU，也不执行机器人动作。

资源包包含 `general`、`precision` 两组策略权重和配置，标定 JSON 是独立资源。请求的 `model` 明确选择策略，`episode_id` 标识本次抓取；输出包含实际内容指纹、缓存 key、加载实例 ID 和加载/卸载计数。

| 路径 | 内容 |
|---|---|
| `primitives/python/R2R_Example_ResourceInference__demo/` | Python 原语、加载器和资源文件 |
| `native/` | 同一行为的独立 C++ SDK 原语 |
| `config/tasks.yaml` | 同任务中 general → precision → general 的编排 |
| `tests/test_inference.py` | 实例生命周期、模型复用和淘汰验证 |
| `tests/run_workers.py` | 独立 SDK 构建、打包安装、真实 Worker 验收 |

从 `r2r/` 源码目录运行：

```bash
python3 -m unittest discover -s examples/resource_inference/tests -p test_inference.py -v
python3 examples/resource_inference/tests/run_workers.py --build build
```

如果本机 Worker 使用 `/usr/local` 的 Python，后一条命令追加 `--python-home /usr/local`。

独立构建 C++ 示例：

```bash
./build/bin/r2r_cli build examples/resource_inference/native --sdk build/sdk
```

Python 和 C++ 的初始化配置均支持 `max_entries` 和 `budget`。默认 `3` 个条目、预算 `5`，两组策略各占成本 `2`，标定占 `1`，所以三次请求复用两组模型。预算改为 `3` 时，旧策略在切换中被淘汰，返回时重新加载。成本是示例设定的估算单位。

普通任务步骤可能分配到不同 Worker；任务文件为每步显式提供初始化配置，不把缓存命中作为正确性前提。需要在连续推理中持有模型时，可在常驻原语中为一次操作或会话持有资源句柄。

完整接入流程、资源描述和错误语义见开发手册的 `primitives/resources.md`。部署大型权重时可将描述中的 URI 改为 `file:///...`，Python 示例通过 `preload.catalog` 接受外部资源描述；后端加载行为通过显式注册加载器扩展。
