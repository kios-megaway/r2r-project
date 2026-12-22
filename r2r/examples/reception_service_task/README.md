# Service 方式的迎宾接待 Task

持续语音输入、条件追问、Intent 切换与恢复的完整示例见 [动态迎宾接待仲裁任务](../reception_arbitration/README.md)。本例保留 service 调用与固定分支的基础写法。

本例使用一份 Task 组织“到门口迎接、VLA 按门铃、询问来意、回到前台、询问饮品、准备饮品、参观展厅并返回”。服务实例与编排步骤分开声明：Task 启动时创建 Dialogue、Intent、VLA、Robot 四个服务 owner，后续每个 `service` step 传入本次请求。同一 Task 内重复调用会复用对应模型或适配器实例。

## 动态请求

Dialogue 服务模拟语音提示与 ASR 转录；Intent 服务把转录归一化为固定结果通道，包括 `outcome`、`intent`、`slots`、`confidence`、`missing_slots` 和澄清问题。示例中的 mock parser 使用少量中英文关键词，方便离线验证，不是生产级语言理解器。

生产解析器应按同一结果契约调用 VLM/LLM 或 NLU 模型，并在原语侧校验 JSON Schema、置信度和允许值。它只输出结构化意图和槽位，不生成 Task YAML、原语名或设备命令。Task 的显式分支只接受预定义的 `coffee`、`beverage`、`none` 等枚举。来意或饮品最多澄清一次，仍不明确就进入人工接管路径；未确认的意图不会被猜测成机器人动作。

Intent 服务按 `visitor_id` 暂存已确认来意，供后续 `purpose_summary` 请求取回。当前一个 Task 对应一个访客会话，owner 在 Task 结束时清理状态；不要将这类访客状态放进跨访客共享的模型全局变量。

## 服务与设备边界

- Dialogue 负责提示和转录；真实实现可接入 TTS、麦克风及 ASR。
- Intent 负责语义归一化和槽位确认；真实实现可加载共享 VLM/LLM。
- VLA 只产生 allowlist 内的动作计划，不直接操作机器人。
- Robot 服务执行导航或 VLA 命令。每个调用 step 声明所需 `devices`，Robot 返回与本次 activation 关联的停止回执。

原语的同步结果使用 `result_channels` 声明。`request_id`、Task session 和 activation 用于区分请求、访客流程和物理动作；不能用 `visitor_id` 代替设备授权身份。设备失败不会自动重放，未知停止状态也不能按超时直接解锁。

四个请求服务均声明 `request_schema`，固定请求对象拒绝未知字段，模型权重和报告路径保留在初始化 `args`。本例用 `rejected` 和 `status: failed` 表示供 Task 显式分支的模拟业务结论，因此它们仍是成功返回的数据。真实驱动无法完成请求时，应使用 `context.result(success=False, ...)` 或抛出异常，使失败进入运行报告；任务据此选择后续路径。完整说明见[业务状态与运行结果](../../../docs/developer-guide/primitives/ai-authoring.md#业务状态与运行结果)。

## 异常路径

`reception_service` 覆盖以下路径：

- 含糊饮品请求进入一次澄清，随后选择咖啡、现成饮料或不需要饮品。
- 来意两次仍不明确时通知人工；不进入饮品、参观或额外移动动作。
- 导航、开门、VLA 拒绝或设备执行失败时进入人工接管，不派发依赖该动作的后续步骤，也不在位置未知时自动返程。
- `reception_visitor_left` 模拟访客离开。阶段中断当前带设备授权的导航调用，等待服务返回停止回执后才执行离开提示。
- 服务请求有 `request_timeout_ms`。超时或取消不意味着硬件已经停止；真实控制器必须实现协作取消、停止确认和必要的设备核对。

## 运行

将 `primitives/` 加入 Python 原语目录，在节点 Manifest 注册五个 `R2R.Example.Reception*` 能力，将本目录的 `tasks.yaml` 合并到工程任务列表。启动 Daemon 后运行：

```bash
r2r run reception_service
```

默认 mock 转录、报告路径和设备 ID 可在 `tasks.yaml` 的 `input` 中调整。报告写入 `/tmp/r2r-reception-demo/`。离开中断场景可单独运行 `reception_visitor_left`。

仓库 E2E 测试会启动真实 Daemon、Python Worker 和设备授权账本，运行 VLA 普通/service 对照，以及本例的正常分支、澄清、人工接管、动作失败和访客离开路径：

```bash
R2R_TEST_BUILD=r2r/build R2R_TEST_PYTHON_HOME=/usr/local \
  python3 r2r/r2r_core/tests/test_device_authority_e2e.py
```

这里的 Task 服务是 Task 范围的实例，不会自动跨不同访客 Task 共享模型。若部署需要不同访客会话之间复用权重，需要后续的 Daemon 级共享服务及会话隔离机制。
