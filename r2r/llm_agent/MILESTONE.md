# Step Milestone：引用已有相机 Stream

Milestone 是有限 step 的可选后置校验。外部 VLM 提供推理，Worker 只负责读取流、
固定有效帧、请求模型、保存审计证据和应用策略。不创建相机，不使用图像 Blob/RPC，
也不将评估结果作为 Blob 输出。

## Task 示例（已实现字段）

以下 `My.*` 是生产能力占位符；可运行的确定性测试配置见 `config/milestone/tasks.yaml`。

```yaml
steps:
  - step_id: camera
    action: My.Camera.Stream
    background: true
    outputs:
      frames: front_camera_stream

  - step_id: grasp
    action: My.VLA.Grasp
    waits:
      start: camera
    inputs:
      image: front_camera_stream
    params:
      target: red_cup
    milestone:
      enabled: true
      inputs:
        image: front_camera_stream
      observation:
        selection: first_after_action
        settle_ms: 300
        timeout_ms: 3000
        max_age_ms: 2000
      evaluator:
        timeout_ms: 15000  # API/model/key 默认读取节点全局配置
      criteria:
        - id: grasped
          description: 红色杯子被夹爪抓住并离开桌面
      decision:
        aggregation: all
        min_confidence: 0.8
      on_fail: fail
      on_uncertain: fail
      on_error: fail

  - step_id: transport
    action: My.Arm.Transport
    waits:
      start: grasp
```

`outputs`/`inputs` 的 key 是 spec 端口，value 是隧道名。相机、VLA 和内部评估原语的
相关端口必须声明 `method: stream`。只写同名隧道不等于支持任意图像编码：生产者还须
满足下面的帧契约；现有原始图像流需要生产者或独立流适配器补齐元数据，不能自动猜测。

## 执行与依赖

公共的 `expand_milestones` 编译前处理被 `validate_plan` 与 `compile_dag` 共用；后者
覆盖磁盘 task、动态注入和 warmup。关闭 milestone 后不生成内部步骤。

启用时展开为：

```
相机 background ── Stream ──┬── __ms_action_grasp（原 action）
                            └── grasp（内部流式校验 gate）
                                  ↑ 等待 action 成功 + 相机启动
                                  ↓ 策略放行才成功
                                transport
```

原 step ID 属于 gate，内部 action 使用保留前缀 `__ms_action_`；用户不得引用该前缀。
编译事件的分配记录增加 `logical_step_id` / `phase`，步骤 journal 仍保留物理步骤供审计。
第一版不将动作和 gate 合成为一个全新 journal 状态机。动作自身失败会按原有运行时机制
结束该 session，gate 不执行；其他独立 session 不由 Milestone 主动取消。

相机由 task 生命周期管理，Milestone 不关闭它。相机常驻占用一个 Worker，校验也需要
空闲 Worker；部署必须留足池容量。VLA 完成之前可连续读流；测试另有并行消费者证明
Milestone 校验期间相机流仍被消费，且同一帧可被两个消费者读取。

## 相机帧契约：`r2r.camera_frame.v1`

每条 Stream 消息为一份原子的二进制 envelope：

```
4 字节大端无符号 JSON header 长度 + UTF-8 JSON header + PNG/JPEG bytes
```

header 最大 16 KiB，图像最大 16 MiB。字段：

```json
{
  "schema_version": "r2r.camera_frame.v1",
  "source_id": "robot-1/front",
  "stream_epoch": "camera-boot-uuid",
  "frame_id": "123",
  "captured_at_unix_ms": 1789460000000,
  "image_sha256": "sha256-of-exact-image-bytes"
}
```

三个标识均为 1..128 字符的字符串。采集时间须代表真实采集时刻，不是发布时刻。
生产者对 source_id/时间的真实性负责；SHA 绑定字节一致性，并不证明来源真实。

第一版以 **gate execute 开始时间 + settle_ms** 为最低采集时间，比“action 完成后”更严格。
过早／过期帧继续丢弃等待；未来时间、错误 header/摘要属于 INVALID_OBSERVATION。
超时在 settle + observation.timeout_ms 内结束（另有 Worker 调度/启动延迟）。gate 启动前
不会订阅历史，不能保证挑中动作后的绝对第一帧，只保证取到的帧满足下限与新鲜度要求。

此规则依赖采集端与 gate 处于可信的同步时钟域；本轮只验证单机。尚无跨节点采集请求
屏障，不支持未同步时钟。部署阶段若无法保证此条件，不应启用这一选择策略。

选帧后固定内存字节，不在 VLM 推理期间持有相机锁或阻塞相机。结果只对所选图像时刻
负责，推理完成时不再次把图像年龄当作目标失效判据。单帧无法证明持续稳定或视频性质。

## 全局 API / Key 配置

默认读取执行节点、运行 daemon 的用户的 `~/.config/r2r/milestone.json`；设置了绝对路径
`XDG_CONFIG_HOME` 时读取 `$XDG_CONFIG_HOME/r2r/milestone.json`。同一用户的所有工程、
所有未显式指定 profile 的 Milestone 共用它，不需要在 task 里重复 API、模型或 Key。
这不是集群自动分发：每个可能执行 gate 的节点都要部署自己的全局配置。

```json
{
  "base_url": "http://127.0.0.1:8000/v1",
  "model": "local-vlm",
  "api_key": "YOUR_API_KEY"
}
```

无鉴权的本地服务将 api_key 留空。**含非空 api_key 的文件必须由执行用户拥有，权限
为 0600 或更严格**，否则拒绝读取。配置在仓库之外，不要提交 Key，也不要放进 task。
仅有环境变量引用、没有明文 Key 的文件允许普通读取权限。

```bash
chmod 600 ~/.config/r2r/milestone.json
```

默认审计目录为 `$XDG_STATE_HOME/r2r/milestones`，未设置则为
`~/.local/state/r2r/milestones`。可在配置中设置 `artifact_dir`。
模板：`config/milestone/global.example.json`（不含真实凭据）。

### 环境变量与优先级

- 文件路径：`R2R_MILESTONE_CONFIG` > 旧 `R2R_VLM_PROFILES_FILE` > 默认全局路径。
- 默认 profile 的 `base_url/model/artifact_dir` 可分别用 `R2R_VLM_BASE_URL`、
  `R2R_VLM_MODEL`、`R2R_VLM_ARTIFACT_DIR` 覆盖。
- Key：配置指定的 `api_key_env` 环境变量 > 文件 `api_key` > 空字符串。
  `api_key_env` 默认 `R2R_VLM_API_KEY`；显式空环境变量表示不发送 Key。
- 默认配置文件不存在时，也可仅通过上述环境变量提供 base_url/model/key。
  显式指定的文件或命名 profile 不存在时直接报错，不静默回退。
- 这些变量必须在 daemon/Worker 的运行环境里设置；在另一个终端 export 不会改变已经
  启动的进程。文件内容每次评估重新读取，修改文件会影响后续评估；当前调用不热切换。

### 可选多模型 profile

全局配置支持独立命名 profile：

```json
{
  "base_url": "http://127.0.0.1:8000/v1",
  "model": "default-vlm",
  "api_key_env": "R2R_VLM_API_KEY",
  "profiles": {
    "inspection": {
      "base_url": "http://127.0.0.1:9000/v1",
      "model": "inspection-vlm",
      "api_key_env": "INSPECTION_VLM_KEY"
    }
  }
}
```

需要时在 task 写 `evaluator: {profile: inspection}`；通常直接省略 evaluator 或只设置
`timeout_ms` 即可。命名 profile 不继承顶层 endpoint/model/key，不受默认 endpoint
环境覆盖，以免把另一服务的文件凭据自动带过去。每个命名 profile 仍默认读取
R2R_VLM_API_KEY；连接不同服务时应显式指定各自的 api_key_env。

旧 `R2R_VLM_PROFILES_FILE` 的 `{name: profile}` 文件格式继续支持；未指定 profile 时
选择旧文件中的 `default` 条目。全局格式与旧格式通过所用环境变量区分。

静态计划检查只验证可选 profile 名格式；执行节点的配置存在性、可写目录和网络能力
仍在执行时确认。加载后的密钥不写入 trace、evaluation 或 journal。

模型通过一次 `report_milestone` tool call 返回每个 criterion 的 verdict、confidence、
reason 和 evidence_refs。高置信 FAIL 优先；全部高置信 PASS 才 PASS；其他为 UNCERTAIN。
confidence 不是正确性保证。低置信或缺 image evidence 的项目视为 UNCERTAIN。
禁用 HTTP 重定向与环境代理，避免私有图像和凭据被自动转发。

## 结果与策略

- PASS：放行。
- FAIL：`on_fail`。
- UNCERTAIN：`on_uncertain`。
- 采集／模型错误：verdict 为 null，记录 error_code，走 `on_error`。
- 配置无法加载、证据目录不可写：无论 continue 都失败，不能无证据放行。
- 用户取消：不放行。阻塞 HTTP 调用的退出受请求超时约束；取消后迟到的 PASS 不释放下游。

三类策略当前只支持 `fail` / `continue`，默认 fail。continue 保留原始 verdict/error，
只是将逻辑 step 放行，不把视觉 FAIL 改成 PASS。证据为 `artifact_dir/<evaluation_id>/`
下的 `image.*`、`trace.json`、`evaluation.json`；执行消息带证据路径，结果 data 携带结构化报告。
图像仅在外部 HTTP 请求中编码为 data URL，Stream 上不使用 base64 或 Blob。

Sidecar 对启用了 milestone 的已派发计划设置 `retryable=false`，避免 fail 被既有的
自动重规划变成物理动作重试；同时 auto_reward=null、milestone_review_required=true。
第一版尚未把视觉证据自动导入训练标注，执行 COMPLETED 不会自动成为正弱标签。

## 第一版明确限制（校验时拒绝）

- 带 milestone 的 action 不支持 background/loop/race/role/reinject/re_auction/retry/max_retries，
  不支持 emits/signals/streams 字段。outputs仅允许已声明的Stream，且其消费者必须独立启动、background；不支持Blob转发。普通 inputs、params、requirements、CPU 约束保留在 action。
  gate 单独按能力分配，不继承 action 的硬件要求；当前没有独立 evaluator role 字段。
- 相机必须是计划内唯一同名隧道的 background producer，不能 role/loop/race 展开。
- 启用 milestone 的计划必须显式 step_id，控制依赖只支持 waits.start/depends_on 的裸 step ID
  或 and/or/数组组合；自定义业务信号、START 后缀、NOT/延迟表达式暂不支持。
- 不支持 replan/reobserve/retry_action/pause/fallback，未知字段/行为不静默忽略。
- step.timeout_ms 仍只限制原 action；校验有独立的采集和模型超时，不声明全逻辑 step 硬实时期限。
- 持续 VLA 阶段握手、多帧评估、跨机无同步采集、设备控制互斥、崩溃恢复均未实现。
- 旧的独立 Blob Milestone task 配置已被替换；旧 ImageObservation/MilestoneSink 文件保留作
  历史实验，不在本轮 manifest/E2E 中加载。

## 复现

```bash
/usr/bin/cmake -S . -B build-e2e
/usr/bin/cmake --build build-e2e --target r2r_daemon r2r_worker test_milestone_plan -j4
/usr/bin/ctest --test-dir build-e2e -R '^milestone_plan$' --output-on-failure
/usr/bin/python3 -m unittest discover -s llm_agent/tests -v
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_milestone_e2e.py \
  --report-dir ../test_reports/2026-09-15_step-milestone-stream/new-run
```

驱动依赖 websockets；构建/ABI 参数详见 `tests/e2e/README.md`。测试目录必须不存在。
相机、VLA、VLM 都是确定性替身；daemon、Worker、流传输和 session 生命周期是真实的。

## 动态目标上下文（新增）

`milestone.context_inputs: {goal: task_goal}` 可让 gate 读取用户目标 Stream。
编译器要求唯一 `R2R.FC.Goal.WebSocket` background 生产者、goal Stream 端口，以及
原 action.inputs.goal 和 gate 的目标隧道相同；不接受任意可变目标发布者。
内部 gate 的 image 仍然只有一路相机流，goal 是 JSON Stream，不是第二张图或 Blob。

目标固定为本 session 的一个 fc.goal.v1 快照，先有界等待5秒，再读取新图像。错session、
摘要错误或超时记录 GOAL_CONTEXT_FAILED；失败/取消不放行。请求facts与evaluation/trace
加入结构化目标和goal_sha256。用户instruction只作不可信上下文，不改写criteria或策略。

单任务单目标模式下由输入原语冻结版本；不支持任务执行中换目标、跨目标循环或隐式重试。
实例见 `config/fulfillment/README.md`。此样例六类机器人原语为显式模拟，不代表实机接入。

## foreach逐item上下文

有界foreach会由协调方将冻结批次拆成fc.item_goal.v1，并将同一目标绑定到动作和gate。
`context_inputs.goal`仍声明共同目标来源；实际执行时read_goal优先读取框架绑定，不重新
消费整批Stream，也不为每个item增加后台Worker。用户不能提交内部绑定字段。
目标证据含batch_id/group_id/item_index和独立goal_sha256，图像依然来自已有Stream。
旧step.loop组合仍不支持，foreach是新的组级受限展开，详见config/fulfillment/FOREACH.md。

## 常驻操作结果驱动的Milestone（可选新模式）

R2R.VLM.ResidentMilestone与r2r.operations支持资源READY后反复接收校验操作：
动作先发OPERATION_COMPLETED，协调器才触发校验，PASS后派发下一原语。
这不是原有background+step.milestone的编译展开，后者仍不支持。
接口、Stream连线及生命周期见config/resident-operations/README.md。
常驻验证实例初始化时固定全局profile并检查证据目录；每次操作仍选取新的Stream图像，
证据记录请求ID、原动作ID、验证操作ID。不读取FC批次目标，不改写现有有限task逻辑。

## VLA实时输出扩展

Milestone仍可配置在VLA步骤上；允许VLA实时输出命令Stream到独立常驻关节控制器。
控制器完成反馈后VLA才报告动作完成，随后由原VLA gate校验业务目标。内部action保留
Stream输出，逻辑step成功依赖仍在gate后。不会把预测成功误当作执行完成。
示例与限制见config/fulfillment/VLA_JOINT_STREAM.md。
