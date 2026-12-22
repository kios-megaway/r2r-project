# R2R.Example.ResourceInference__demo

通用资源层的确定性推理示例。原语通过 `model` 选择 `general` 或 `precision` 策略资源，同时读取独立的标定 JSON，不使用 GPU 或机器人。

`init(config)` 创建资源管理器并注册 `mock-policy` 加载器；`execute()` 在作用域内持有策略和标定资源句柄，Worker 在实例退出时关闭资源管理器。加载器与描述构造见 `loaders.py`、`primitive.py`。

执行参数：`model`、`episode_id` 必填，`feature` 默认 `0.25`。初始化配置支持 `max_entries`（默认 `3`）、`budget`（默认 `5`）和可选 `catalog` 资源描述字典。每组策略成本 `2`，标定成本 `1`；预算为 `3` 时切换策略会淘汰旧策略。

输出记录实际 `fingerprint`、`resource_key`、`load_id` 与加载/卸载计数。每次请求独立提供 `episode_id`，模型缓存不保存抓取历史。完整标准流程见 R2R 开发手册 `primitives/resources.md`。
