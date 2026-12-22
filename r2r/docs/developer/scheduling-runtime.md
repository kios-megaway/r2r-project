# 调度、副本与状态同步

C++ 原语通过 C ABI 适配接入同一自动副本运行时，编写方法与依赖边界见 [C++ 自动副本与状态同步](native-replicas.md)。
本文说明 `V0.8.0` 分支中已经接入的调度运行时、原语声明和状态接口。开发者可以先阅读[开发者速查指南](../../../docs/developer-guide/quick-reference.md)，再根据业务是否保留跨请求状态选择本页中的副本模型。

## 1. 执行模型与适用范围

有限步骤通过 STSA 竞价选择执行节点，原语的版本、作者、型号、物理能力和授权条件共同决定候选范围。声明 `spec.scheduling` 后，Python／Native Worker 的有限调用会回传执行耗时，运行时按完整契约和执行环境更新 RLS 画像；同一契约积累至少三个有效样本后，画像可以降低后续竞价分数。

需要自动副本的服务另外声明 `scheduling.replica_safe: true`，并在任务的服务绑定中启用 `scheduling.enabled`。协调器维护这些服务的副本目录，根据保底数量和等待中的并发请求启动副本，再将请求分配给已报告 READY 的实例。每个实例在自己的 Worker 主线程中串行执行 `serve()`，多个实例可以同时处理不同请求。副本优先尝试放到其他合规节点，在单机环境中则可以使用多个 Worker。初始实例及扩展实例装载前都会预留声明的 RAM／VRAM，预留持续到实例退出。扩展副本还会在对应 Worker 环境中保留一个空闲执行槽，供有限步骤使用；Worker 上限不足时扩容等待或返回准入错误。尚未执行的扩展副本以 `SKIPPED` 保留拒绝原因，业务步骤继续按实际结果统计。

| 业务模型 | 原语声明 | 调用约定 | 状态处理 |
| --- | --- | --- | --- |
| 无状态请求池 | `routing_mode: pool`，`stateful_handoff: false` | 每个请求包含计算所需的完整输入 | 各副本独立计算 |
| 按会话分片的状态 | `routing_mode: affinity`，`stateful_handoff: true`，`state_model: partitioned` | 每次调用提供稳定的 `affinity_key` | 同一键有序执行，不同键可以分布到不同副本并发执行；使用快照迁移 |
| 可合并的共享状态 | `routing_mode: pool`，`stateful_handoff: true`，`state_model: mergeable` | 由原语定义可合并的数据结构 | 多个副本并发更新，通过有序增量投递和幂等合并达到最终一致 |

因此，有状态服务可以同时拥有多个活动实例。分片模型只限制同一 `affinity_key` 的写入归属，服务中的其他会话仍可并行运行；共享模型进一步允许多个实例更新同一逻辑数据，但原语必须实现满足交换律、结合律和幂等性的合并操作。例如，计数器可以按副本分别记录递增分量，再逐分量取最大值。普通的“读取总数后加一并覆盖”应选择分片归属或业务事务存储。

## 2. 原语与步骤的准入规范

自动副本支持两类 Python 服务。请求服务实现 `serve(request, context)`，连续 Stream 服务则按业务需要实现 `execute()`、`serve()` 或两者。原语必须显式声明 `execution.side_effects: []`、正数 `ram_mb` 和最多 8 个副本，同时通过已有的原语契约、型号与资源准入。设备写入授权和仲裁器不参与自动副本。Stream 可通过本节定义的数据面协议接入副本；signal 仍要求唯一所有者。

在任务中，服务绑定负责启用副本，调用步骤负责提供请求及分片键。有限 `execute()` 步骤仍按一次调用进行调度，单独设置 `max_replicas` 表达调度元数据；自动实例扩展由显式启用的服务绑定触发。

| 字段 | 默认值 | 约束与作用 |
| --- | --- | --- |
| `replica_safe` | `false` | 原语作者确认服务允许创建独立实例 |
| `routing_mode` | `pool` | `pool` 或 `affinity` |
| `ram_mb`／`vram_mb` | `0`／`0` | 有限非负数；自动副本要求 RAM 大于 0，申请显存时要求节点具有有效显存测量 |
| `min_replicas`／`max_replicas` | `1`／`3` | 契约允许 1 至 1,000,000；自动副本当前限制最大值为 8，且最大值至少等于最小值 |
| `idle_timeout_ms` | `30000` | 100 至 3,600,000；超过此空闲时间且没有分片归属的冗余副本可以回收 |
| `stateful_handoff` | `false` | 为自动副本启用状态钩子检查与同步 |
| `state_model` | `partitioned` | `partitioned` 要求 affinity 路由；`mergeable` 使用增量合并 |
| `state_format` | 无 | 有状态副本必须提供长度不超过 128 的非空格式标识，格式升级时同步修改该标识 |
| `priority_class`／`preemptible` | `normal`／`true` | 保留优先级与可抢占意图；跨服务的优先级抢占仍待接入 |
| `deadline_ms`／`target_miss_rate` | `100`／`0.02` | 有限正数／0 至 1；请求级时限与策略参数；Stream 路径的周期质量由任务 `cycle_targets` 另行声明 |
| `handoff_fallback` | `pause_resume` | `none` 或 `pause_resume`；资源不足时暂停源实例再装载目标的完整流程仍待接入 |

省略整个 `scheduling` 对象时，原语继续使用已有行为。契约校验会拒绝未知字段及错误类型；能力扫描还会检查状态钩子是否存在、签名是否可调用，以及是否为同步函数。原语作者负责状态内容、分片隔离和合并代数的正确性，这些业务性质需要通过原语测试验证。

## 3. 任务周期目标与扩容

任务通过顶层 `cycle_targets` 为单个 step 或一组步骤声明输入到输出的期望耗时。`period_ms` 表示每个输入样本到对应输出的延迟预算，`target_miss_rate` 表示允许超出预算的样本比例，默认值为 `0.02`。例如，下面的任务要求从相机发布观测到 VLA 发布动作尽量在 200 ms 内完成，并允许至多 2% 的观测样本超时。

```json
{
  "id": "vla_loop",
  "graph_version": 2,
  "cycle_targets": [
    {
      "id": "control_loop",
      "steps": ["camera", "vla"],
      "input": "camera.frames",
      "output": "vla.actions",
      "correlation_key": "json.sample_id",
      "period_ms": 200,
      "target_miss_rate": 0.02
    }
  ],
  "services": {
    "vla": {
      "primitive": "R2R.Example.VLA",
      "scheduling": {"enabled": true},
      "inputs": {"frames": "observation_bus"},
      "outputs": {"actions": "action_bus"}
    }
  },
  "steps": [
    {"step_id": "activate", "service": "vla", "request": {}},
    {
      "step_id": "camera", "action": "R2R.Example.Camera",
      "background": true, "outputs": {"frames": "observation_bus"}
    },
    {
      "step_id": "joints", "action": "R2R.Example.Joints",
      "background": true, "inputs": {"actions": "action_bus"}
    },
    {"step_id": "run", "action": "R2R.Example.Wait", "params": {"duration_s": 30}}
  ]
}
```

示例中的原语名称和等待参数应替换为工程内的实现。相机与 VLA 均使用 `r2r_msgs/msg/Json` 消息，并在 `json` 字符串中保留同一个 `sample_id`，例如输入 `{"sample_id":"42","positions":[0.1]}`，输出 `{"sample_id":"42","targets":[0.15]}`。`correlation_key: "json.sample_id"` 先解析消息的 `json` 字段，再取其中的 `sample_id`；关联值必须是非空字符串或整数，编码后最多 256 字节。每个输入使用唯一标识，输出保留该标识，才能正确关联并识别重复投递。

`steps` 必须引用真实的 step 或服务 owner，并至少包含一个已启用副本的 Stream 服务。多步骤目标还必须填写 `input`、`output` 和 `correlation_key`；两个边界都以 `step_id.port` 引用已绑定的 Stream **输出端口**，因此 `input: "camera.frames"` 表示从相机发布该帧开始计时。边界所属步骤必须位于 `steps` 内，且对应输出已接入业务通道。若要包含相机采集本身的耗时，应将边界前移至采集请求或触发消息的输出端口。单步骤目标可以简写为 `{"id":"infer","steps":["vla"],"period_ms":200}`，此时计量范围是 VLA 汇总节点接收输入至发布结果。

显式边界由该服务的汇总 Worker 直接订阅，并使用同一台机器的单调时钟关联输入和输出。业务数据继续走数据面，协调器只接收统计与拓扑状态；观测结果包含边界消息到达汇总节点的传输影响。每个目标最多保留 256 个待匹配标识和最近 128 个耗时样本。输入等待 `max(1000 ms, 4 × period_ms)` 后仍无输出时计为超时，容量淘汰的未完成输入同样计为未达成。迟到及重复消息在有界去重窗口内忽略，跨通道到达顺序颠倒或关联字段无效的样本计入 `invalid`。

扩容同时考虑队列与周期表现。队列积压达到 `max(4, queue_capacity / 2)` 时可触发快速扩容；周期目标累计至少三个样本、`miss_rate` 超过 `target_miss_rate` 且积压数量超过现有实例数时，也会提出扩容请求。一次扩容后，至少需要三个新的成功输出，并等待当前拓扑提交且所有在册实例就绪，才会继续扩容。原语的 `replica_safe` 声明、资源预算、节点准入和 `max_replicas` 始终约束实际启动结果。

通过 `./bin/r2r_cli --url ws://127.0.0.1:9000 scheduler status --json` 查看 `replica_pools[].members[].stream_cycle_targets`。其中 `latency_ms` 是窗口内已完成关联样本的平均延迟，没有可计时的完成样本时为 `null`，`miss_rate` 包含超时或淘汰的输入，`output_interval_ms` 是去重后的连续输出间隔的平滑值，包含关联输入已超时的迟到输出，另外提供 `samples`、`pending`、`expired`、`evicted` 和 `invalid`。输出间隔反映节拍，与单次输入到输出延迟分别统计；它作为诊断指标展示，当前扩容使用队列压力和未达成率。单步骤简写目标的 `output_interval_ms` 从成员级 `stream_output_interval_ms` 查看。

期望周期是调度优化目标。固定步骤耗时、模型固有推理延迟、网络传输、输入速率以及可用资源共同决定实际表现。副本扩充可以提高独立样本的并行吞吐，周期能否达到还需要结合这些指标判断。持续 Stream 池在负载持续低于容量且超过 `idle_timeout_ms` 后，可以选择空闲副本缩容。存在积压时，周期目标超标会阻止缩容；队列和在途帧已经清空时，历史周期超标样本不会阻止回收。运行时先提交排空代际，停止向该副本分派新帧，等汇总节点确认旧代际工作结算、当前账本版本完成复制后，再停止实例。汇总节点、原服务实例、固定计算目标以及持有请求状态分片的实例受到保护，因此池的实际最小规模还取决于这些实例是否重合。

汇总节点心跳丢失时，协调器将池标记为 `stream_fault`，停止发布新拓扑，Worker 在本地两秒拓扑租约过期后暂停派发。该租约用于限制失联后的继续运行时间，网络分区下的停机确认仍需要独立保障。运行时只有在确认旧汇总节点停止、恢复副本在线且持有最新账本时，才允许切换汇总节点；已进入 `stream_fault` 的会话需要调用方核对业务结果后重新创建。协调器重启时会将无法重建的未结束会话以 `SESSION_FAILED` 结束，避免自动重放产生重复外部副作用。

## 4. 将连续 Stream 接入副本池

连续推理服务通过 `scheduling.stream` 加入副本池，两种入口都使用 `get_input_stream()` 和 `get_output_stream()`。持续消费帧时实现 `execute()`，由调用方决定何时处理几帧时实现 `serve(request, context)`。服务请求触发 `serve()` 并传入 `count` 等参数，每次成功读取端口取得一帧。一个请求可以处理多帧，每处理完一帧再读取下一帧。

下面的声明要求一个已绑定上游来源的输入端口和一个输出端口，并把每个输入关联到唯一结果。分布式副本目前使用 `input_mode: "partitioned"`，开发者应选择能够代表业务处理单元的分区键；例如相邻 VLA 图像帧需要并行时，使用帧 ID，而使用相机 ID 则会让同一相机的帧保持串行。

```python
import json
import r2r
from r2r.msg import message_class

JsonMessage = message_class("r2r_msgs/msg/Json")

@r2r.primitive(name="R2R.VLA.Policy", version="1.0.0", author="acme", spec={
    "args": [], "emits": [], "waits": [], "execution": {"side_effects": []},
    "inputs": [{"method": "stream", "name": "frames", "type": "r2r_msgs/msg/Json"}],
    "outputs": [{"method": "stream", "name": "actions", "type": "r2r_msgs/msg/Json"}],
    "request_schema": {"type": "object", "properties": {"count": {"type": "integer", "minimum": 0}}},
    "scheduling": {
        "replica_safe": True, "min_replicas": 1, "max_replicas": 4, "ram_mb": 2048,
        "stream": {"input_mode": "partitioned", "partition_key": "json.sample_id",
                   "output_mode": "ordered", "processing": "one_to_one",
                   "queue_capacity": 64, "frame_timeout_ms": 5000}
    }
})
class VLA(r2r.R2RPrimitiveBase):
    def setup(self):
        self.model = load_policy()
        self.frames = self.get_input_stream("frames")
        self.actions = self.get_output_stream("actions")

    def infer_frame(self, frame):
        value = json.loads(frame.json)
        action = {"sample_id": value["sample_id"], "targets": self.model.predict(value)}
        if not self.actions.write(JsonMessage(json=json.dumps(action))):
            raise RuntimeError("could not queue the action")

    def execute(self):
        while not r2r.is_cancelled():
            frame = self.frames.read(timeout_ms=100)
            if frame is not None:
                self.infer_frame(frame)

    def serve(self, request, context):
        # 回执记录超时或取消前实际处理的帧数。
        done = 0
        while done < request.get("count", 1) and not context.cancelled():
            frame = self.frames.read(timeout_ms=10000)
            if frame is None:
                break
            self.infer_frame(frame)
            done += 1
        return context.result({"count": done})
```

在任务中为服务绑定启用 `scheduling.enabled`，并把原语输入和输出分别接到生产者和消费者通道。示例同时实现了两种入口，持续循环读取下一帧时，Worker 可以在同一业务线程上处理等待中的请求。`serve()` 返回前须完成当前活动帧。如果只在请求到达后消费帧，可以直接省去 `execute()`，此时请求中的每次 `read()` 会向汇总节点申请一帧。

`one_to_one` 要求每次成功读取后恰好成功写出一次；声明 `zero_or_one` 时可在无输出时调用输入句柄的 `skip(reason)`；声明 `one_to_many` 时可多次写出，再调用输出句柄的 `complete()` 一次性提交该帧。读取超时返回 `None`，不代表丢弃或处理失败。队列容量受 `queue_capacity` 限制。默认不重试结果不确定的帧；声明 `retry_safe: true` 后，符合分区输入与状态约束的帧可在故障或超时后重试。该声明要求重复执行和所有外部副作用均可安全重试，`replica_safe` 本身不足以提供这一保证。需要端到端无损时，应用仍需实现来源序号检测、持久化、确认和去重。

汇总节点接收业务输入并把独立帧分配给 READY 副本，随后依照 `ordered` 或 `latest` 策略写回原业务输出通道。拓扑先准备再提交，已经发出的帧仍按派发时的实例和代际结算。通过 SDK 的 `scheduler_route_stream(session_id=..., service_id=..., target_replica=...)` 可将后续计算固定到状态中显示的副本 `step_id`；传入 `None` 可恢复池化。调用返回的 generation 表示路由申请代际，需观察 `topology_committed` 与汇总节点的 `stream_drained_generation` 才能判断拓扑已应用及旧代际在途工作已结算。它不迁移汇总节点，也不保证物理实例立即回收；计算目标离线或汇总节点故障恢复属于单独的成员移除与业务恢复流程。

调度状态可通过管理 WebSocket 的 `scheduler_status` 查询，也可在 SDK 中调用 `DaemonClient.scheduler_status()`。其中 `stream_compute_target`、`aggregator_instance`、`topology_generation`、`topology_committed` 和 `stream_drained_generation` 分别用于检查计算目标、汇总实例、代际及提交和排空状态。排空表示旧代际的在途计算已完成或按超时结算，不等于业务输出已持久化或下游已确认。

### 副本粒度与原语包分发

任务编排通过 `"scheduling": {"enabled": true}` 启用自动调度，计算阶段的边界则由原语开发者在原语内部声明。候选设备需要安装合同兼容的完整原语包，包括模型权重、配置文件和运行库，因此包的部署仍以完整原语为单位；运行时可以在这些实例之间分发整个 Stream 处理流程，也可以只分发原语声明的计算方法。两种模式使用相同的任务配置。

对于图像分割这类需要在汇总节点保留原始输入的 Python 原语，可用 `@r2r.replica_stage` 标记推理方法，并通过该方法的 `.map(...)` 读取具有关联身份的完成结果。任务只开启自动调度，运行时会从原语合同中识别唯一的计算阶段。当前阶段分发要求无状态计算、显式声明输入输出名称，并让 `correlation_key` 与 `scheduling.stream.partition_key` 一致。下面展示原语类中的接口连接方式，其中 `load_model`、`unload_model`、`predict_mask` 和 `render` 由应用实现：

```python
@r2r.replica_stage(
    setup="load_model", teardown="unload_model",
    inputs=("frames",), outputs=("mask",),
    correlation_key="json.sample_id",
)
def infer(self, frames):
    # frames 是名为 frames 的输入端口消息，返回值按输出端口名称组织。
    return {"mask": self.predict_mask(frames)}

def setup(self):
    self.load_model({})  # 汇总节点也加载一份模型，参加本地推理。
    self.frames = self.get_input_stream("frames")
    self.segmented = self.get_output_stream("segmented")
    self.completions = self.infer.map(frames=self.frames)

def serve(self, request, context):
    for _ in range(request["count"]):
        completion = next(self.completions)
        original = completion.sources["frames"]  # 汇总节点保留的同一帧输入。
        mask = completion.results["mask"]       # 本地或远端计算得到的对应结果。
        self.segmented.write(self.render(original, mask))
    return context.result({})

def teardown(self):
    self.completions.close()
    self.unload_model({})
```

每个远端副本都会先执行装饰器指定的 `load_model(context)`，完成资源初始化并加入已提交拓扑后才会接收推理帧；其回收过程调用对应的 `unload_model(context)`。汇总节点执行完整的 `setup()`、`serve()` 和 `teardown()`，因此接收输入、保留原图和叠加掩码仍由该实例负责。副本只返回声明的计算结果，运行时通过帧身份将其关联回 `completion.sources` 中的原始消息，并按输入顺序交付完成结果。多个输入或输出分别使用端口名称访问，开发者无需根据返回先后顺序猜测对应关系。

默认情况下，存在远端副本时，运行时先在有界窗口内向远端供给帧，再在原业务线程上执行本地计算，从而使各设备并行工作；窗口受 `queue_capacity` 限制。部分计算协议采用非阻塞发送，并用小型接收确认限制每个远端最多两条尚未确认的大消息，使慢链路不会阻塞汇总业务线程。部分计算副本按设备分布，每台设备保留一个实例，新设备由汇总节点发现并上报协调器后加入。只有本地实例时，`.map(...)` 直接执行本地方法，省去远端编解码和传输。直接调用 `self.infer(frame)` 始终在本地执行。需要整个原语参与 Stream 分发时，继续采用前文的 `stream.processing` 模式。持续服务若以一个请求处理整段视频，任务调用步骤应设置覆盖该处理周期的 `request_timeout_ms`，默认请求时限为 30 秒。

### 平稳交付有序视频帧

> **0.8.0 分支回移说明**：使用新选项前，请将协调器、参与节点的 Worker、SDK 和原语包一起更新到含此次回移的构建。旧版即便同为 0.8.0，也可能不识别新字段。不设置新选项时仍使用 `output_pacing: none` 和 `input_policy="fifo"`。

如果推理画面时快时慢，先检查相邻两帧的交付间隔。汇总节点做一次耗时较长的本地推理时，远端可能已经算完多帧。即使平均 FPS 足够高，等本地推理结束再集中交付，也会造成停顿。

要让汇总节点根据各副本的实际处理速度平稳交付，在**原语 spec** 的 `scheduling.stream` 中加入 `output_pacing: adaptive`。下面是上例的配置片段；任务仍然只需启用调度。整原语 Stream 也可使用此配置，并保留已有的 `processing` 声明。

```yaml
scheduling:
  replica_safe: true
  stream:
    input_mode: partitioned
    partition_key: json.sample_id
    output_mode: ordered
    output_pacing: adaptive
    queue_capacity: 24
```

`adaptive` 适用于 `partitioned` 输入和 `ordered` 输出。汇总节点根据健康副本的平均计算耗时估算总处理速率，再按队首连续就绪帧数微调交付间隔。例如，两台设备每帧分别耗时 200 ms 和 100 ms，合计约 15 FPS，目标间隔约为 67 ms。只有一个副本具备有效样本时，结果就绪后直接交付。前序帧仍在计算时，后续帧继续等待，运行时不会为赶上节奏而主动跳帧。

对 Python 的 `.map(...)`，首次需要并行处理本地帧时，汇总节点会在同一进程内启用一个计算线程，串行调用本地 `infer()`。业务线程可以同时取出先前完成的帧并叠加掩码。两者共用同一个模型实例，原语需要确保计算与渲染可并发，并允许计算线程使用 `setup()` 初始化的资源。模型上下文绑定业务线程，或渲染会改写推理缓冲区时，请保留默认的 `output_pacing: none`。

`queue_capacity` 限制预取量。输入端如果按下游完成量补发帧，交付变得均匀后，输入也会随之趋稳。独立采集的相机仍按自身时钟工作。较大的窗口能吸收更多抖动，也会增加排队时间；评估时请同时记录 FPS、交付间隔 P95/P99 和单帧端到端延迟。

#### 实时视频：保留采集时钟，跳过过期输入

对于连续摄像头或按原速回放的视频，采集端按设备时钟或视频 PTS 发送。以 25 FPS 为例，帧号每 40 ms 增加一次，与推理完成时间无关。如果单机每秒只能处理一帧，应该看到源帧号从 0 跳到约 25，再跳到约 50。逐帧处理文件时则保留默认的 `fifo` 策略，并用背压控制输入。

在上例的单输入 Python 计算阶段中，将装饰器改为：

```python
@r2r.replica_stage(
    setup="load_model", teardown="unload_model",
    inputs=("frames",), outputs=("mask",),
    correlation_key="json.sample_id", input_policy="latest",
)
def infer(self, frames):
    return {"mask": self.predict_mask(frames)}
```

每次有空位时，`.map()` 从输入队列当前积压的消息中选取最新一帧，旧消息在派发前丢弃。已经派发的帧仍然按序交付；`completion.frame_id` 保留可能跳号的源身份，而 `completion.sequence` 是接纳序号。`self.completions.dropped_inputs` 统计本迭代器主动丢弃的消息，采集端或传输层损失需另外核对。多个输入必须先按业务时钟对齐成单条消息，才能采用这种采样方式。

`input_policy="latest"` 控制**选哪一帧算**，与 `output_mode: ordered` 和 `output_pacing: adaptive` 可以同时使用。三者结合时，汇总节点会按活跃设备的计算耗时和传输开销动态限制预取量，`queue_capacity` 仍是上限。

**为什么在线设备可能不再收到新帧？** 严格按序交付时，一个慢副本可能让整批结果等待。每个参与估算的设备至少完成三次计算后，汇总节点会比较不同设备组合：如果更快的组合保留了至少 90% 的估算处理能力，且最慢成员的计算加通信耗时至少缩短 25%，则暂时让其余设备待命。为避免频繁切换，维持当前组合的门槛为 88%。阈值针对估算值，实际 FPS 还受网络和输入速率影响。

在 `scheduler_status` 的 `replica_pools[].stream_routing_members[]` 中，`freshness_standby: true` 表示该实例仍在线，新的常规推理帧优先分派给其他成员。待命不释放模型，已派发帧仍按序完成；汇总实例即使暂停本地推理，也会继续接收数据、合成和输出。成员变更、活跃设备变慢或发生故障时可恢复派发。待命设备本身的速度估计沿用上次观测，不会额外发送探测图像。

有限视频应以末帧身份或明确的结束协议收尾；继续等待与源帧数相同的结果数量会造成超时。

渲染时按单调时钟记录结果实际到达的时刻。每个显示时刻只展示最近已到达的结果，下一帧到达前保持画面。分别统计源端发送频率、主动丢弃数、输出更新间隔和从采集到接收的延迟。将输出按固定 FPS 连续拼接会改变这些时间关系。

### 部分计算副本的断连与网络波动

部分计算阶段允许同一输入在故障后重新计算，因此阶段方法应保持无外部副作用，并将图像叠加、设备控制或对外写入放在汇总节点的完成处理中。运行时保留原始输入，向每次远端尝试附加实例身份与 `attempt`；重新派发后，旧尝试的迟到结果会被丢弃，只有当前尝试能完成该帧，`.map(...)` 继续按输入顺序交付。

汇总节点根据副本完成结果观测处理时间与往返开销。当一个已有样本的副本仍有工作未完成，且连续一段时间没有返回结果时，运行时会暂停向它批量派发，将该副本尚未完成的帧一起交回派发队列，并重新选择健康远端；暂时没有健康远端时，业务线程在本地完成这些帧。无进展窗口为 `max(1 秒, 4 × (处理时间 EWMA + 往返开销 EWMA))`，并受 `frame_timeout_ms` 限制。该判断按副本的最新完成进度刷新，使深队列中的正常工作能够继续执行；每条远端尝试仍受 `frame_timeout_ms` 硬超时约束，冷启动且尚无样本的副本使用硬超时。

副本收到帧时先返回接收确认，随后在原业务线程上依次执行计算。汇总节点每个副本最多每秒检查一次传递状态：尚未确认的帧按同一尝试重传，已确认的帧只查询缓存结果，避免重复发送图像。副本通过输入身份与尝试编号去重，重复接收只补发确认，完成结果则在有界缓存中供查询。这些消息沿用已有数据通道，无需逐帧访问协调器；只有本地实例时仍直接执行本地方法。该协议需要参与设备使用一致的运行时版本。

出现无进展或超时后，副本先退避 5 秒，再以最多一条在途真实帧尝试恢复；成功结果会清除退避并更新性能估计。拓扑确认成员被移除或实例被替换后，其在途帧在下次轮询时重新派发。网络恢复后，尚存活的实例可以通过真实帧重新学习性能；已被协调器移除的副本则需要重新发现、加载和提交拓扑。模型加载与跨设备排队会影响完整恢复时间，因此故障检测时延和恢复到原吞吐的时间需要分别测量。

已初始化的远端计算实例连续 6 秒没有 Stream 心跳时，协调器会清理其旧成员记录，使节点仍在线但副本已停止的情况也能重新接入。仅承载可重入部分计算副本的远端会话若因协调器失联而退出，可以在协调器恢复后重新准入；一般业务会话仍保留终止记录。恢复接入需要重新初始化模型，并提交新的实例身份和拓扑。

链路失联还会触发底层通信清理。`network.zenoh.link_lease_ms` 控制 Zenoh 接收不到对端消息时的链路租约，默认 3000 毫秒，允许范围为 1000–60000 毫秒。运行时会先唤醒并关闭失联链路的发送队列，再清理其路由，避免控制消息等待该链路时占用全局路由锁。该租约与副本无进展检测分别作用于传输层和派发层；严格有序输出还需等待缺失帧在健康副本上完成，因此链路租约不等于业务恢复时限。高延迟或长时间丢包的部署可提高租约，并通过真实业务测试核对误判和恢复的取舍。

```yaml
network:
  zenoh:
    link_lease_ms: 3000
```

验收时应分别记录异常识别、改派、计算完成、下游接收和吞吐恢复的时间。`stream_routing_members` 中的处理时间与往返开销反映副本计算通道，汇总节点调用输出 `write()` 的时刻也只代表本地发布进度。需要评估业务可见停顿时，应在实际消费原语记录接收时间，并使用同一设备的单调时钟或经校准的时钟计算端到端延迟。故障下的实际恢复时间还取决于底层传输、拓扑提交、输入窗口和模型重载，应通过具体部署的断连测试确认。

2026 年 12 月 11 日的 DINO 三节点实测覆盖了单远端断网、延迟与丢包、远端进程崩溃、双远端断网和反复闪断，6000 帧最终全部按序交付。该轮单节点突发断网与进程崩溃约 1–2 秒出现派发异常观测，但两档网络抖动约 18 秒才出现异常观测，最长连续输出停顿为 27.69 秒；健康远端也出现副本退出和模型重载。上述结果说明帧完整性与故障性能需要分别验收，现有机制仍需改善网络抖动的识别与隔离。该测试固定汇总节点，没有验证汇总节点故障接管，也未形成重复测试的恢复时延统计保证。

这些快速恢复语义适用于无状态的部分计算阶段。整个原语的 `stream.processing` 模式继续遵守 `retry_safe`、重试次数与状态合同；有状态原语需使用对应状态同步机制。严格有序交付需要等待缺失帧重新完成，故障发生后仍可能短暂停顿；汇总节点本身的丢失需要另行验证输入保留与业务生命周期恢复，不能直接套用远端计算副本的恢复结果。

### 新设备自动发现与副本接入

启用副本的 Stream 服务运行期间，当前汇总节点会周期性检查集群中新 READY 的节点。它先按原语名称查询节点能力目录，再核对版本、作者和完整原语合同，并确认远端支持动态任务协议。检测结果会报告给任务协调节点；协调节点重新查询目标节点的能力合同、核对当前汇总节点实例与拓扑代际，并通过定向竞价检查任务约束。竞价成功后，副本在目标节点加载原语并进行资源准入。只有收到 READY 回执且新拓扑代际完成提交后，新实例才会接收帧。

发现结果可从 `scheduler_status` 的 `replica_pools[].stream_discoveries` 查看。每项包含 `node_uid`、`executor_incarnation`、`reporter`、`generation` 和当前 `status`；`ready` 表示实例已加载并加入已提交拓扑。`rejected` 表示目标未通过竞价或未能就绪，可检查该节点的原语合同、任务设备约束、资源容量和副本加载日志。候选扫描约每秒执行一次；副本池尚有空位时，持续 READY 的同一节点每 5 秒最多重新核验一次。扫描期间观测到节点离开 READY 后，会清除它的扫描缓存，因此节点重新进入 READY 时可以再次核验。发现过程只交换能力与控制元数据，业务图像和推理结果仍通过 Stream 数据通道传输。

自动发现服从 `max_replicas`、设备和型号要求、原语版本及作者合同、节点资源准入和现有拓扑切换规则。协调节点保留成员关系的权威性；汇总节点的发现报告本身不会直接改变拓扑。当前能力目录要求目标节点已安装与服务合同一致的原语，原语文件的自动分发不属于副本发现流程。

## 5. 实现分片状态原语

下面的计数器以会话键隔离状态。将代码保存为工程原语目录中的 `R2R_Example_SessionCounter__acme.py`，并按[原语开发](../../../docs/developer-guide/primitives/primitive-basics.md)的流程安装到节点；所有候选节点应安装相同版本、作者和完整契约的实现。

```python
import r2r
from r2r import StateContext

@r2r.primitive(
    name="R2R.Example.SessionCounter__acme", version="1.0.0", author="acme",
    spec={
        "summary": "按会话保存调用次数",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "execution": {"side_effects": []},
        "request_schema": {
            "type": "object", "properties": {}, "additionalProperties": False
        },
        "scheduling": {
            "replica_safe": True, "ram_mb": 32, "vram_mb": 0,
            "routing_mode": "affinity", "min_replicas": 1, "max_replicas": 3,
            "stateful_handoff": True, "state_model": "partitioned",
            "state_format": "session-counter.v1"
        }
    }
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        # 每个实例维护自己的分片；模型权重也可在这里装载。
        self.counts = {}

    def serve(self, request, context):
        key = context.affinity_key
        self.counts[key] = self.counts.get(key, 0) + 1
        return context.result({"count": self.counts[key]})

    def export_state(self, context: StateContext) -> dict:
        # 只导出指定分片，避免迁移时覆盖其他会话。
        return {"count": self.counts.get(context.affinity_key, 0)}

    def import_state(self, state: dict, context: StateContext):
        # 先完成业务校验，再一次性替换该分片的状态。
        count = state["count"]
        if type(count) is not int or count < 0:
            raise ValueError("invalid counter snapshot")
        self.counts[context.affinity_key] = count
```

`serve()` 接收的上下文提供 `affinity_key`、`replica_id`、请求标识、取消状态和结果构造接口。状态钩子接收不可变的 `StateContext`，其中包含 `affinity_key`、`version`、`epoch`、`state_format`、`request_id`、`replica_id` 和 `update_id`；`request_id` 用于请求后的增量导出，`update_id` 用于增量合并标识，其余场景下这两个字段可以为空。所有钩子在 Worker 的业务线程中、两次请求之间同步调用，导出钩子应返回可序列化的 JSON 对象。模型权重由资源装载获得，GPU 句柄等设备资源则在目标实例重建。

任务文件通过服务绑定开启副本，然后用稳定键调用同一会话：

```json
{
  "id": "parallel_sessions",
  "graph_version": 2,
  "services": {
    "counter": {
      "primitive": "R2R.Example.SessionCounter__acme@1.0.0",
      "scheduling": {"enabled": true}
    }
  },
  "steps": [
    {"step_id": "a1", "service": "counter", "affinity_key": "arm-a", "request": {}},
    {"step_id": "b1", "service": "counter", "affinity_key": "arm-b", "request": {}},
    {"step_id": "a2", "service": "counter", "affinity_key": "arm-a", "request": {}, "depends_on": ["a1"]}
  ]
}
```

`a1` 与 `b1` 可以并发处理，分别得到 `count: 1`；`a2` 在 `a1` 后执行并得到 `count: 2`。运行时只向完成 READY 确认的副本派发，因此短请求可能在扩容完成前由原实例依次完成。每个键的并发请求按准入顺序处理，独立键则可以越过等待中的其他分片，使用空闲副本。

成功处理请求后，协调器要求实例导出该键的新快照，再记录递增版本并向其他就绪副本传输。迁移发生在请求之间：先冻结该键的准入，目标导入已确认快照并返回确认后，再更新归属和路由代次 `epoch`。导入失败时保留原归属，并隔离状态不确定的目标；空闲源实例丢失后，下一次调用可以先恢复已确认快照，再在新代次上执行。已经执行而结果或状态未确认的请求由调用方查询并处理，其业务操作保持原请求身份。

## 6. 实现可合并的共享状态

共享状态服务采用相同的 `serve()`、快照接口和任务启用方式，将声明改为 `routing_mode: pool`、`state_model: mergeable` 后，另外实现 `export_delta(context)` 与 `merge_state(delta, context)`。下面给出递增计数器的核心实现，原语的其余声明与上例相同，并将请求 schema 增加可选布尔字段 `increment`：

```python
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self.counts = {}

    def serve(self, request, context):
        # 每个副本仅递增自己的分量，因此并发更新可以保留。
        if request.get("increment", True):
            key = context.replica_id
            self.counts[key] = self.counts.get(key, 0) + 1
        return context.result({"total": sum(self.counts.values())})

    def export_state(self, context):
        return {"counts": dict(self.counts)}

    def import_state(self, state, context):
        self.counts = dict(state["counts"])

    def export_delta(self, context):
        # 重复发送同一分量仍可安全合并；此示例只支持递增。
        return {"counts": {context.replica_id: self.counts.get(context.replica_id, 0)}}

    def merge_state(self, delta, context):
        for key, count in delta["counts"].items():
            self.counts[key] = max(self.counts.get(key, 0), count)
```

协调器在请求准入前同步该副本缺少的增量，在成功请求后取得新增量、分配递增日志版本，再向就绪副本投递。Worker 检查版本连续性并确认合并，同一版本的重复投递复用已有进度；出现缺口时应先导入快照。日志在没有其他活跃写入的边界生成检查点，新副本据此恢复基线并补齐后续增量。

这种模式提供最终一致性。两个同时执行的请求可以各自返回更新前后的局部视图，后续请求在同步完成后读取收敛结果。原语应将业务操作表示为可重复合并的增量，并自行测试并发、重复及乱序合并的效果；需要全局串行事务的业务可使用单个逻辑分片或已有的事务数据服务。

## 7. 查询与手动迁移

在已启动节点的 SDK 包目录中，通过管理 WebSocket 查询实际状态，以下端口应与节点配置一致：

```bash
./bin/r2r_cli --url ws://127.0.0.1:9000 scheduler status --json

# 可选：在请求间隙，将一个已确认的分片迁入另一个空闲就绪副本。
./bin/r2r_cli --url ws://127.0.0.1:9000 scheduler migrate sess_example counter arm-a replica_example_1 --json
```

`scheduler_status` 保留画像列表，并增加 `replica_pools`。其中 `stream_discoveries` 显示汇总节点报告的候选设备、报告者、实例代次与加载状态。每个池返回成员的 READY、busy、retiring 状态、实例标识、执行耗时和同步游标，同时列出各分片的 owner、version、epoch、busy 与 faulted。`automatic_replication` 表示显式启用服务的副本机制可用，`replication_scope` 描述适用范围；`automatic_handoff` 对应已确认请求边界上的状态恢复，`replica_state_sync` 为 `partitioned_snapshots_and_mergeable_deltas`。全局 RLS `profiles` 仍统计有限调用，常驻服务的逐请求耗时记录在成员的 `execution_ms` 中。

外部应用可以在管理 WebSocket 上发送 `scheduler_migrate`，参数为 `session_id`、`service_id`、`affinity_key` 与 `target_replica`，鉴权方式沿用[公共接口](api.md)。Python SDK 同样提供 `DaemonClient.scheduler_status()` 和 `DaemonClient.scheduler_migrate(...)`，连接参数与 `DaemonClient` 的既有管理接口一致。迁移返回确认后的 owner、version 和 epoch，忙碌分片或尚未确认状态的目标会返回错误。

## 8. 故障边界与后续接入

协调器可在配置的任务日志目录下保存副本池、快照和路由检查点；Stream 汇总节点还使用本地帧账本，并在存在恢复副本时等待其确认。该机制依赖对应磁盘可访问，不能单独解决网络分区、两节点同时故障或跨机器协调器接管；结果发布与账本提交也不是一个原子操作，应用需要处理重复输出。恢复能力需要结合具体部署和故障场景验证。每条状态消息最多 60,000 字节，较大的缓存应通过应用资源引用交接；每个服务最多保留 1024 个分片，快照总预算和增量日志预算各为 4 MiB，等待队列最多 64 个请求。每个池最多尝试启动 128 次额外实例，持续启动失败会保留诊断状态。60 秒内尚未报告 READY 的实例进入停止流程，容量在 Worker 实际退出后释放。

如果请求已经执行，而快照导出、增量合并或结果确认失败，运行时会隔离受影响实例。分片状态不确定时将其标记为 `faulted`，后续调用返回明确错误，业务恢复后可重新创建任务会话。设备控制应继续遵循授权和停止确认协议，推理服务的状态同步只负责计算状态。

副本启动时使用 STSA 选择设备，请求路由按预计完成时间（ECT）选择可用实例，持续 Stream 则通过虚拟队列控制器结合积压和周期目标决定扩缩容，两种模式均保留配置的保底数量。状态接口保留 `placement_policy: "stsa"`，并通过 `replica_placement_policy: "virtual_queues"` 标识副本规模控制策略。网络拓扑感知的 ECT、跨服务优先级抢占、防饿死队列及资源不足时的 pause/resume 完整流程仍需后续接入。资源遥测可通过 `network status`、`status` 和 `resource_snapshot` 查询：未知或过期测量保留为空值，CPU 比例采用进程时钟差分，吞吐指标表示观测有效速率。

## 9. 运行时验收

本轮分布式 Stream 恢复与自动缩容验收结果见[分布式调度验收记录](distributed-stream-acceptance.md)。

在源码目录完成构建后，运行以下测试集合。`replica_e2e` 使用真实 Daemon／Worker 验证自动并发、分片迁移、共享状态收敛及认证节点之间的交接；`scheduling_runtime` 另外验证导入失败保持路由、空闲源丢失后的恢复、等待取消隔离和不确定状态保护。

```bash
ctest --test-dir build-e2e --output-on-failure \
  -R '^(replica_stage_python_runtime|replica_stage_sdk|replica_stage_e2e|replica_stream_python|replica_e2e|scheduling_runtime|scheduling_e2e|primitive_spec_contract|resident_service_python|invocation_python|invocation_sdk|collaboration_manager|plan_validator)$'
```

本页描述运行时的协议与接口。真实模型的 RAM／VRAM 声明、预热耗时、状态格式及业务合并规则，应结合目标硬件和实际负载单独验收。
