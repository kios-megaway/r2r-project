# 扩展编排接口

新应用可用 Task 的普通步骤、服务调用、子流程和仲裁组织业务。已有应用若依赖 Operation 或独立 Workflow 的专用契约，可分别按下文接入对应模块。Task 开发入口见[任务编排](../tasks/README.md)。

## Operation 适配

Operation 提供面向目标的应用接入和线性执行链，`OperationEndpoint`／`OperationService` 复用常驻原语处理请求。它与 Task `services` 有协议复用，但协调入口与生命周期归属不同；Task 不在同一计划中同时声明两套入口。

已有应用的 READY、目标提交、单次结果和里程碑规则见[常驻操作手册](../../../r2r/config/resident-operations/README.md)。新增 Task 服务原语可按[服务开发](../tasks/services.md)实现，通过 Task 服务直接复用模型。

## 独立 Workflow 模块

源码中的 `r2r/workflow/` 提供独立的流程定义、能力适配、事件等待、控制节点、持久化记录和受管动作机制。该模块采用独立的定义与部署契约，面向其专门的流程集成。普通或仲裁 Task 使用任务内 `steps` 子流程组织业务，开发路径见[任务编排](../tasks/README.md)。

模块入口、CLI 和运行边界见 [Workflow 手册](../../../r2r/workflow/README.md)，事件与控制节点见[控制节点](../../../r2r/workflow/CONTROL_NODES.md)，受管 Worker 接入见[服务开发](../../../r2r/workflow/SERVICE.md)。这些资料供相应模块的集成使用，Task 的字段与状态接口仍按当前开发者手册维护。
