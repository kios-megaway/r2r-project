# 数据通信

验证任务能按步骤依赖运行后，可以为真实输入选择数据接口。从消费方的需要出发，确定它读取一次调用结果、持续接收数据，还是按事件触发。接口选定后再声明类型并连接生产者和消费者，具体传输层由部署拓扑和连接方式决定。基础步骤见[应用开发实践](../development-workflow.md)。

## 接口选择

| 数据用途 | 接口 | 配置与读取 | 文档 |
| --- | --- | --- | --- |
| 一次调用的结构化结果 | 命名结果通道 | `result_channels`，通过 `steps.<id>.result.<通道>` 引用 | [子流程与调用接口](../tasks/interfaces.md) |
| 完成通知和条件判断 | Signal | `emits`、`waits` 与信号表达式 | [信号与同步](../primitives/signals-and-sync.md) |
| 共享语音事件或相机快照 | 数据源 | `data_sources` 与 `sources.*` 绑定 | [共享数据源](../tasks/composed-services.md#内部数据源组件) |
| 连续相机、音频或遥测 | Stream 端口 | spec `method: stream`，任务 `inputs/outputs` | [Stream](stream-communication.md) |
| 一次性二进制结果 | Blob 端口 | spec `method: rpc`，按端口生产／读取 | [Blob](blob-transfer.md) |
| 按 Topic 动态广播与订阅 | Pub/Sub | 原语使用 topic 发布和订阅 | [Pub/Sub](pubsub.md) |
| 节点间安装文件或资源目录 | 文件传输与资源安装 | CLI `transfer`，再导入资源包 | [大文件与资源分发](large-data-transfer.md) |

同一业务可以通过端口传输图像等载荷，经结果通道返回结构化字段，再用数据源将需要共享的事件或快照交给各消费者。端口、结果通道和数据源分别按各自的生命周期管理。

## 开发顺序

1. 阅读[机制概览](overview.md)，确定结果引用、数据源或原语数据端口的使用位置。
2. 声明[端口类型](port-types.md)，使用当前 ROS 2 `.msg` 类型和对应消息 API。
3. 按[原语通信开发](primitive-guide.md)实现读写，再按[任务端口配置](task-configuration.md)连接两端。
4. 在目标拓扑下验证收到的数据、帧序号、丢弃情况和实际传输方式；需要排查队列与复制时阅读[传输层](transport-layers.md)。

## 示例与扩展

如果要验证连续生产与消费，可先运行同节点的 Stream 示例。需要并行采集并在推理步骤汇合时，可参考 VLA 示例中的结果通道。接入 ROS 2 时，则从桥接说明查看消息类型与网络接入的对应关系。见[简单 Stream 示例](examples/simple-stream.md)、[VLA 示例](../../../r2r/examples/vla_task/README.md)和[ROS 2 桥接](ros2-bridge.md)。

新应用使用本目录的端口类型与消息接口。选定任务内的数据路径之后，再通过应用接口接入启动、查询和外部交互。见[应用接口](../api/README.md)。
