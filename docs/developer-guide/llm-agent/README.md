# LLM 规划层集成

需要在运行时之外分解业务目标、记录过程或引入人工审核时，可以独立部署源码中的 `llm_agent`。它先向 Daemon 查询能力，再把工具契约交给模型，并将生成的计划提交校验。通过校验后，由 Daemon 进行节点竞价和实际派发，规划工具继续观察执行结果。

## 规划与仲裁

外部 Sidecar 负责生成或提交计划；Task 仲裁原语则在已有任务内部，根据事件和活动状态选择、切换或恢复意图子流程。两种接入方式的作用层次不同，可按应用需要选择。

需要持续接待、阶段切换和异常恢复时，从[Task 仲裁](../tasks/arbitration.md)及[完整接待示例](../../../r2r/examples/reception_arbitration/README.md)开始。需要接入既有外部规划循环时，继续使用 Sidecar 的能力查询、计划校验与会话接口；生成的计划应遵守当前[步骤图规则](../tasks/step-graphs.md)，包括版本 2 的 `depends_on` 和结果引用。

## 模块资料

| 文档 | 内容 |
| --- | --- |
| [Sidecar 说明](../../../r2r/llm_agent/README.md) | 安装、模型连接、agent loop、校验与执行 |
| [请求代理](../../../r2r/llm_agent/REQUEST_AGENT.md) | 目标请求接入与身份关联 |
| [数据格式](../../../r2r/llm_agent/DATA_FORMAT.md) | 轨迹、标注和训练样本组织 |
| [业务记录](../../../r2r/llm_agent/BUSINESS_RECORDS.md) | 结构化业务记录与采集 |
| [Flow 资产](../../../r2r/llm_agent/FLOW_ASSETS.md) | 定义版本与来源归因 |

模型服务地址、令牌、模型名称和部署资源由实际环境配置。接入参数与命令在模块源码说明中维护，本手册集中说明其与 Task 的关系。外部应用的通用查询与管理入口见[开发接口](../api/README.md)。


## 统一契约与执行证据

Sidecar 通过 `capability_catalog` 分页读取与 Task 仲裁一致的原语契约，模型提示与工具枚举使用同一版本化 `primitive_reference`。`AgentLoopConfig.collect_trace=True` 可在终态后按固定日志水位读取元数据轨迹，并随 transcript 保存；默认关闭，轨迹查询错误与任务结果分别保存。能力目录、Daemon 命令及本地离线断言见 [Harness](../api/harness.md)。

出现传输错误、节点失联、执行超时、结果未确认或停止确认未完成时，Sidecar 将尝试标记为 `execution_uncertain` 并停止自动重规划；失败会话取不到终态事件时同样停止。已知会话状态与诊断证据继续保留，调用方核实执行结果后再决定后续任务。
