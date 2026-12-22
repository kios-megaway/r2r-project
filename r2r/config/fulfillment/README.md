# 单次动态目标抓取/打包示例

**可运行的模拟样例，不是真实机器人驱动。** 一次运行只处理一个目标，本次没有新增
DAG 循环、目标队列、任务自动重注入或失败重试。下一件商品需要明确启动下一次 task。

## 已实现

- `R2R.FC.Goal.WebSocket`：真实 WebSocket 服务端、令牌认证、会话绑定、一次目标冻结、
  重复请求幂等、冲突/busy 拒绝、断线重连、周期性目标 Stream 广播。
- `R2R.FC.Camera.Capture`：模拟三路 PNG 相机流，每路独立端口和 source/epoch/frame 标识。
- `R2R.FC.Joint.Read`：模拟关节状态 Stream。
- `R2R.FC.VLA.Grasp` / `R2R.FC.VLA.Pack`：输出模拟动作命令并等待反馈，不直接执行关节动作。
- `R2R.FC.Joint.Control`：pose模式做预设收臂，stream模式常驻消费VLA命令并发布执行反馈；导航保持独立。
- `milestone.context_inputs.goal`：编译器接入目标 Stream，gate 有界等待目标，将目标
  放入外部 VLM 请求与 evaluation/trace；不使用 Blob。

现有目录扫描只认 `R2R_` 模块前缀，因此能力 ID 采用 `R2R.FC.*`，对应文件为
`R2R_FC_*.py`，不是早期设计中的 `FC.*`。

## 最快复现：全自动隔离测试

在 `r2r/` 目录，使用已经构建的 Python 3.10 daemon/Worker：

```bash
/usr/bin/cmake --build build-e2e --target r2r_daemon r2r_worker test_milestone_plan -j4
# websockets 需在驱动与 Worker 的 Python 3.10 环境可用；不要覆盖用户 site-packages。
/usr/bin/python3 -m pip install --target /tmp/r2r-fc-deps -r config/fulfillment/requirements.txt
PYTHONPATH=/tmp/r2r-fc-deps /usr/bin/python3 llm_agent/tests/e2e/run_fulfillment.py \
  --report-dir ../test_reports/2026-09-15_fulfillment-dynamic-goal/new-run
```

runner 自动使用独立端口、socket、状态目录、配置和进程组；报告目录必须不存在。
启动真实 daemon/Worker、WebSocket 服务和外部 HTTP 模型替身。测试逐次显式提交5次
有限 task，**Python 测试循环不代表新增了 DAG 循环能力**。

报告包括 summary/cases、各次 session、目标接收结果、模拟世界 state、动作/流日志、
模型请求、Milestone 图像/trace/evaluation。模型替身检查帧内的模拟状态与目标匹配，
不是根据图片进行真实视觉推理，也不是训练或准确率评测。

## 手动连接用户需求

### 1. 配置与依赖

- `FC_GOAL_CONFIG` 指向 `goal.example.yaml` 的绝对路径。
- `FC_ROBOT_CONFIG` 指向 `robot.example.yaml` 的绝对路径。
- `FC_GOAL_TOKEN` 在 daemon 启动环境和客户端环境设置为相同的随机令牌，至少16字符。
  不写 task、命令行参数或日志；示例只从环境读，不提供默认令牌。
- `robot.example.yaml` 必须显式 `mode: simulation`；填 `real` 会失败，不会假装接通硬件。
- `evidence_dir` 为本机绝对目录，每个 session 单独存储模拟状态。
- VLM 沿用全局 `~/.config/r2r/milestone.json`；手动运行时需要可访问的兼容模型服务。
  合成纯色图像不是实际商品，真实 VLM 未必通过；确定性验证请使用上面的测试 runner。
- 关节/相机/目标3个常驻 Worker + 动作/gate，建议本样例预留6个 Worker。

已有进程不会继承新终端 export 的环境变量；上述设置须在启动 daemon 前完成。

### 2. 起 daemon 和一次 task

下列环境示例使用仓库现有 Ubuntu/Python 3.10 `build-e2e` 构建；其他 ABI 需按本机配置。
`FC_GOAL_TOKEN` 应事先在该终端安全设置，下例不包含真实凭据。

```bash
export FC_GOAL_CONFIG="$PWD/config/fulfillment/goal.example.yaml"
export FC_ROBOT_CONFIG="$PWD/config/fulfillment/robot.example.yaml"
export R2R_PROCESS_POOL_SIZE=6
export R2R_WORKER_BIN="$PWD/build-e2e/bin/r2r_worker"
export PYTHONHOME=/usr
export PYTHONPATH="$PWD/r2r_core/python_runtime:$PWD/build-e2e/lib:/tmp/r2r-fc-deps"
export LD_LIBRARY_PATH="$PWD/build-e2e/lib:/usr/lib/x86_64-linux-gnu"
# 使用单独的 R2R_STATE_FILE，避免用户已加载工程覆盖指定 node.yaml。
export R2R_STATE_FILE="$(mktemp -d)/current_project.json"
./build-e2e/bin/r2r_daemon "$PWD/config/fulfillment/node.yaml"
```

另一终端使用该构建的 CLI：

```bash
./build-e2e/bin/r2r_cli --socket /tmp/r2r-fulfillment.sock run fc_dynamic_pick_and_pack --wait
```

终端需按本机设置动态库路径。`--wait` 此时会等待用户需求和 task 终态，不会自动填目标。

### 3. 用户客户端提交一次目标

在有同一 `FC_GOAL_TOKEN` 的终端：

```bash
PYTHONPATH=/tmp/r2r-fc-deps /usr/bin/python3 config/fulfillment/send_goal.py \
  --target '一瓶瓶装水'
```

可选：`一个盒装商品`、`一袋袋装商品`。允许目标及其站点/手臂/箱位组合来自 goal 配置，
客户端自动填齐。返回 goal_accepted 不是执行成功，请查看 `run --wait`/session 报告。
要运行另一目标，等待当前任务结束后再显式 run 一次；不是在当前持物期间强行换目标。

## 实际 WebSocket 协议

1. endpoint 默认 `127.0.0.1:31086`，与 daemon 控制端口不同。
2. 连接后3秒内发送 `{"type":"auth","token":"..."}`。
3. 服务返回 `{"type":"ready","session_id":"...","goal":null或已接受回执}`。
4. submit_goal **必须带 greeting 的 session_id**，防止新任务复用端口时收到上一任务请求。
5. `get_status` 查询冻结回执；目标发布包含 schema_version、session_id、request_id、
   revision=1、accepted_at_unix_ms 和 goal_sha256。

同一 request_id/内容重发返回原回执；同 ID 改内容 conflict；新请求 busy。原语不解析
纯自然语言规划，缺结构化字段返回 needs_fields；不能提交 action/API/关节角等字段。

## 约束与失败处理

- 只支持 loopback 服务端，不支持公网绑定/直接远端裸 WS；浏览器 Origin 必须在 profile
  中显式允许。远端需另配可信加密通道/认证代理，尚未在本例验证。
- WebSocket 消息最多16KiB，应用层连接上限8、每连接每秒最多10条消息；不是经过压力
  认证的互联网入口。超过大小/频率会关闭该连接。
- 目标输入超时在 background 上发生不足以终止 session，ready 自己的有界目标等待
  会失败并终止后续链路。后续动作默认等目标5秒。
- gate 的 goal 等待固定5秒，错误记录 GOAL_CONTEXT_FAILED，取消不放行。图片选择仍要求
  gate 启动后的有效帧，两类输入不是同一条流。
- 只允许唯一 `R2R.FC.Goal.WebSocket` background 来源，动作与 gate 的目标隧道必须一致。
- 没有任务级自动重试/恢复。模拟持物后 FAIL 会保留模拟持物证据，不把失败伪装成回滚。
- 六个机器人原语只做模拟；不发送真实电机命令、不运行真实 VLA 权重/服务。未来适配器
  需接通硬件、控制确认/停止、观测同步和模型动作转换，不能删除 mode 检查就称为实机。
- 模拟控制锁在单 session 世界内，不是跨任务/多机器人资源租约；本例不宣称生产并发控制能力。

## 代码位置

- 目标协议和消费者：`r2r_core/python_runtime/fc_goal.py`。
- 模拟控制/采集：`r2r_core/python_runtime/fc_simulation.py`。
- 七类原语：`primitives/python/R2R_FC_*.py`。
- 编译扩展：`r2r_core/src/collab/milestone_plan.cpp`。
- 校验原语：`primitives/python/R2R_VLM_Milestone.py`。
- 测试：`llm_agent/tests/test_fc_goal.py`、`llm_agent/tests/e2e/run_fulfillment.py`。

## 可选：单次任务处理多个物件

新增有界foreach示例见 [FOREACH.md](FOREACH.md)，使用foreach-node.yaml/foreach-tasks.yaml，
目标客户端支持--quantity和--batch。此扩展不改变本页单目标任务，尚不支持两设备交接。

## 编辑配置格式

本目录task/node/manifest及goal.example.yaml、robot.example.yaml均为块式YAML。
运行时使用安全YAML解析，并继续兼容已有`.json`目标/机器人配置；网络消息仍为JSON。
修改后的驱动与Worker均需PyYAML，已列入requirements.txt。全局Milestone配置路径
`~/.config/r2r/milestone.json`保持既有约定，此次没有修改它或任何真实凭据。

## 最新任务连线

VLA命令输出与关节执行现已分离，Milestone保留在VLA上。完整协议/边界见
[VLA_JOINT_STREAM.md](VLA_JOINT_STREAM.md)。单目标tasks新增独立background控制器；
历史foreach例子显式使用legacy_direct，尚未迁移这条命令/反馈流。
