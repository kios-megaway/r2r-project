# 从执行记录改进 Flow

候选功能复用现有 Flow lock、请求 Episode 和 Studio Bridge。原语开发者不需要增加接口，
也不需要向新 Stream 写消息。默认不启用、不执行任务、不覆盖已有配置。

## 1. 启用候选存储

沿用 [RUNTIME.md](RUNTIME.md) 的 Bridge 令牌与 daemon 连接配置，增加：

```bash
python3 studio/runtime_bridge.py \
  --port 4186 --daemon-url ws://127.0.0.1:30928 \
  --evidence-root /absolute/path/to/source/artifacts \
  --candidate-db "$HOME/.local/share/r2r-studio/candidates.sqlite" \
  --test-environments /absolute/path/to/studio-test-environments.yaml
```

`--test-environments` 可省略：仍可创建、编辑、对比和导出候选，但不能向任何环境运行测试。
这不是自动启动 daemon 的入口。数据库不放在 `web/dist` 或任何静态服务目录中。
只用**一个 Bridge 进程**管理一个候选数据库；此版本不是多实例业务后端。
数据库含任务配置与本地证据引用，请限制目录权限，并在停机后备份。

### 测试环境白名单

配置文件只由运维修改，可使用 YAML 或 JSON。令牌通过环境变量提供，**不写入配置文件**：

```yaml
- id: local_sim
  label: 本机隔离模拟环境
  kind: simulation
  daemon_url: ws://127.0.0.1:30929
  token_env: R2R_SIM_DAEMON_TOKEN
  evidence_root: /absolute/path/to/sim/artifacts
```

`kind` 只允许 `simulation` 或 `hardware`。页面只接收环境 ID、名称和类型，不能提交地址或令牌。
环境类型是运维声明，不是沙箱证明：请使用独立 daemon、受控原语目录和正确的设备权限；
不能把真实机器人标成 simulation 后当作安全模拟环境。

修改目标配置后，旧测试记录仍保留，但不能用新配置查询旧请求。需恢复原配置后查询，
避免把另一个 daemon 上碰巧相同的 ID 当成原请求。环境记录不证明代码、模型或硬件未变化。

## 2. 用户操作

### 从运行记录创建

1. 在 Studio 导入与原运行对应的 **单个 locked JSON plan**，保留原文。
   可用既有 `flow_assets.py plan` 工具生成。普通未版本化 YAML 不能反推出历史 revision。
2. 进入 **运行**，连接 Bridge，关联原会话，点击 **刷新请求记录**。
3. 打开 **改进候选**，勾选一至二十条请求，点击 **创建改进候选**。
4. Bridge 重新读取运行报告，核对 session、request、Flow revision 和内容锁，然后复制配置。
   页面不会用当前改过的画布冒充原运行版本。第一版只支持同一会话、同一 revision 的请求。

原会话不需要停止。成功、失败、结果不完整的记录都可以成为人工改进的来源，
来源记录的状态与完整性会保留；创建候选不表示已经找到改进方案。

### 编辑与对比

- 编辑候选中的 YAML：参数、`operations.steps` 顺序、独立校验步骤的参数和引用。
- 点击 **保存为新 revision**。原始版本及已保存版本不可覆盖，旧报告仍绑定原测试版本。
- 切换 **相对原版 / 相对上一版** 查看差异。忽略对象键的排版顺序，但保留数组顺序、
  整数与浮点类型差异。只改注释/空白不会生成内容 revision。
- 使用捕获的原语接口契约，不增加原语开发协议。首版不允许加入原版本未捕获的新原语；
  新的接口/原语集合应先按已有 Flow 工具重新捕获，不从前端伪造能力声明。
- YAML 含语法问题、重复键、别名、凭据或不支持结构时，保存会失败。
  保存成功仍不是静态校验通过，更不是模型或动作正确性证明。

### 验证候选

1. 选择一个**服务端配置的测试环境**，点击 **静态检查**。这是 daemon 的计划/接口/内容锁检查，
   不启动 Worker 或提交业务需求。
2. 静态检查通过后，点击 **启动测试环境中的任务**并确认。Bridge 再次校验，然后仅启动一次。
3. 点击 **查询测试结果**，看到 **资源已就绪**后，填写测试需求，再点击 **提交一次测试需求**并确认。
4. 查询结果并展开 **检查结果与证据**。也可以导出整份候选验证报告。

测试启动可能初始化资源，提交需求可能触发实际动作。两个按钮都不是演示动画。
候选测试不会自动复制来源请求的业务内容，请显式输入本次测试需求。
关闭面板、断开浏览器**不会停止**已启动会话。Bridge 不提供全局取消接口；
请由测试环境运维按已有运行时方式管理常驻资源。

## 3. 报告如何判定

静态检查与运行测试分别汇总，并按版本保存全部 attempt：

| 显示 | 含义 |
|---|---|
| 未测试 | 该版本尚无对应类型的验证记录；静态通过不会消除运行“未测试” |
| 进行中 | 测试正在等待 READY、显式提交需求或请求终态 |
| 结果待确认 | 启动/提交/查询超时、身份无法核对、事件链或证据不完整 |
| 通过 | 静态：daemon 明确返回 valid；运行：本 request 成功、revision 一致、事件链完整，且配置的 Milestone 均有 PASS 与可用证据 |
| 失败 | 校验不通过、请求失败/取消/拒绝，或 Milestone 明确失败 |

汇总保留历史失败：同一版本先失败再通过，不会抹去失败记录。可展开逐次测试判断原因。
未配置 Milestone 的任务只证明配置的操作链执行完成，不证明商品正确、业务目标实现或实机安全。

报告包含来源 request/证据索引、原版与候选锁、版本差异、每次静态结果、环境声明摘要、
context/session/request 身份、需求摘要（不是正文）以及本次测试证据索引。
下载走服务端原文导出，保留锁中 `1.0` / `1` / 负零的类型，避免 JavaScript 重写导致锁失效。
图像仍保留在受控证据目录中；报告不内嵌图片，也不保证外部证据永远留存。

## 4. 断线与边界

- 发送 start/submit **之前**，先将身份与 UNKNOWN 状态写入 SQLite。
- 查询只使用原 context / session / request，不自动再次 start/submit。
- 同一测试环境存在未结束或 UNKNOWN attempt 时，阻止启动另一次候选测试。
  浏览器重开后可从候选列表查询原 attempt；无法核对时由运维确认，不自动清除未知状态。
- 导出的是验证报告，不是审批、发布包或端侧部署操作。候选不会自动晋升为生产版本。
- 第一版支持已版本化的简洁 `operations` 任务；不扩展 foreach、跨节点调度、分布式锁、
  自动恢复或发布回退。对原有 DAG、原语生命周期和 SDK 不作修改。
- 本机 Bridge 的鉴权边界不等于企业多用户权限、不可篡改审计或不可信代码沙箱。

## 5. 测试入口

```bash
python3 -m unittest discover -s studio/tests -v
cd studio/web
npm run build
npm test
STUDIO_TEST_PORT=4407 CI=1 npm run test:e2e
```

隔离的真实 daemon/Worker/HTTP/Chrome 集成：

```bash
# 从 R2R 子仓；报告目录必须不存在。沿用已有 E2E 环境依赖。
python3 llm_agent/tests/e2e/run_studio_candidates.py --report-dir /absolute/new/report
```

该集成中的相机、动作和 VLM 都是模拟实现，不是实机或真实模型能力验收。
