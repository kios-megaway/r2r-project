# 交互入口、主动取证与异步文本

外部应用通过部署指定的交互入口提交文本、查询状态和订阅输出，由 R2R 在内部管理 Task、`session_id`、事件源与澄清关联。同机运维则继续使用受控的 Unix Socket，业务应用统一使用交互入口。

## 部署入口

部署网关前，先在任务中声明公开数据源，让原语端口和外部客户端使用同一来源名称与标准消息类型，并通过 `external` 指定访问方向。对话仲裁任务使用 v2 协议。定义准备好后，用任务管理工具加载任务。随 SDK 发布的网关默认关闭，需要接入外部应用时再单独启动。

```yaml
data_sources:
  speech:
    type: r2r_msgs/msg/Prompt
    external: input
    target: arbitration
  reply:
    type: r2r_msgs/msg/Json
    external: output
    target: arbitration
  camera_frames:
    kind: stream
    type: sensor_msgs/msg/Image
    external: output
    delivery: latest
    capacity: 1
services:
  camera:
    primitive: Acme.Perception.Camera
    outputs: {frames: camera_frames}
arbitration:
  model:
    endpoint: https://model.example/v1/chat/completions
    model: robot-arbitrator
    api_key_env: ROBOT_MODEL_API_KEY
    stream: true
```

示例把 `speech` 交给根仲裁器处理。任务有多个平级仲裁器时，可用 `target: arbitrators.reception` 指定输入归属。公开文本和输出回执都经共享的 `target: arbitration` 输出。

`camera_frames` 由开发者提供的 `Acme.Perception.Camera` 写入，其 `frames` 输出端口声明为 `sensor_msgs/msg/Image`。原语用 `inputs/outputs: {端口: camera_frames}` 连接数据源，任务内部则用 `${data_sources.camera_frames}` 读取有效快照的业务载荷。若要覆盖默认的流变量名，可设置 `binding`。内置 `R2R.Perception.CameraStream` 使用标准压缩图像 pubsub 主题，按其相机服务接口接入。实际配置还需补齐业务 `steps`。

网关部署配置把任务入口和客户端权限绑定起来，便于分别指定每个身份可以访问的来源。

```json
{
  "socket_path": "/run/r2r/daemon.sock",
  "state_path": "/var/lib/r2r/interaction.sqlite3",
  "clients": ["frontdesk_app"],
  "agents": {"frontdesk": {"task_id": "reception"}},
  "permissions": {
    "frontdesk_app": {
      "frontdesk": {"inputs": ["speech"], "outputs": ["reply", "camera_frames"], "control": true}
    }
  }
}
```

新入口默认拒绝未授权访问。`inputs`、`outputs` 分别授予指定数据源的写入和读取权限，`control` 授予启动、取消及回执权限。`source` 配置仍可用于已有文本入口；新配置通过数据源自动路由。

```bash
python3 -m r2r.interaction_gateway --config /etc/r2r/interaction.json
# 安装 SDK 后也可使用 r2r-interaction --config ...
```

请求和状态结构见 `r2r/schemas/interaction-v1.schema.json`；文本入口同时限制4096 UTF-8字节。默认监听 `127.0.0.1:8766`。跨设备接入通过部署侧 TLS 反向代理转发，客户端令牌由网关首次启动时生成，后续启动复用。也可用 `client_token_env` 为其他身份指定环境变量，令牌需为24—1024个非空白可打印ASCII字符；同一身份只选一种来源。每个令牌映射一个已认证应用身份，身份与入口共同隔离对话。生产部署应为不同操作者分配独立令牌，使各用户拥有独立对话。明文 HTTP 监听适合回环或受控代理链路，不把访问令牌暴露在开放网络。

### 本机查询交互 token

```bash
r2r_cli interaction token frontdesk_app --config /etc/r2r/interaction.json
r2r_cli interaction token frontdesk_app --config /etc/r2r/interaction.json --json
```

先启动网关，再以同一操作系统用户查询。`state_path` 为相对路径时，相对于网关配置文件目录解析。命令离线读取 `state_path` 后加 `.tokens.json` 的本机凭据文件；明文 token 只输出到标准输出，适合直接交给客户端或密钥管理工具。应在受控终端执行，不把输出写入公共日志。文件采用0600权限，拒绝其他用户可读、符号链接、硬链接或非普通文件。环境变量来源的有效 token 也写入该文件，使查询结果与本次网关配置一致；修改环境变量后重启网关生效。网关停止后文件保留，查询结果对应最近一次启动配置；入口在线状态通过健康检查确认。token 查询使用上述本机命令。

交互 token 用来认证外部应用；它与模型供应商的API key、Daemon本地管理token分别管理。凭据文件属于部署状态，应纳入本机秘密文件保护策略，不随源码或任务包分发。

需要在用户说话之前主动运行感知时，可在入口配置中指定 `"autostart_client": "frontdesk_app"`。网关启动后为该应用建立路由并启动任务，不伪造用户消息；外部应用可直接查询状态和订阅主动产生的输出。持久路由已有会话时继续跟踪，不重复启动；存在不确定提交时保持 `UNKNOWN`，任务已终止时也不自动重启。自动启动使用专用应用身份，每个机器人只配置一个负责该任务的启动入口。

后台部署可通过 Job `trigger: boot` 启动常驻任务。同一任务在网关自动启动与 Job 启动中选择一种方式。

每个应用身份在每个入口上对应一个持久路由，数据库通过进程锁保证同一时刻只有一个网关驱动。完成后的下一条新消息启动新的内部会话，外部地址保持不变。任务配置修改在下一次内部会话启动时生效。启动收据、消息去重信息和输出游标持久保存在网关数据库；命令返回丢失或重启时存在未完成提交，状态进入 `UNKNOWN`，不自动重放业务输入。原消息重传返回原接纳结果，实际执行进度通过后续状态确认；应用可请求取消，让网关通过启动收据核查并收束内部会话，随后再发新请求。关闭网关不会擅自取消正在执行的任务。

## 客户端

```python
from r2r import InteractionClient

robot = InteractionClient(
    "https://robot.example/v1/agents/frontdesk",
    token=application_token,
)
receipt = robot.send("拿两瓶水过来", message_id="request_001")
status = robot.status()
page = robot.poll(after=0)
```

`send()` 对应 `POST /messages`，返回 HTTP 202，表示已持久接纳到输入队列；执行结果通过状态接口查询。`message_id` 相同、内容相同为幂等重试；相同编号内容不同返回409。SDK可以生成编号，需要跨网络重试时调用方保留原编号。调用方不传 `session_id`、`source`、`clarification_id` 或当前活动。

| 路径，相对于入口 | 方法 | 用途 |
| --- | --- | --- |
| 空路径 | GET | 读取缓存状态，不等待模型或任务完成 |
| `/ports` | GET | 查看当前身份可用的数据源和消息类型 |
| `/inputs` | POST | 按 `port` 写入标准消息，返回 202 |
| `/outputs?port=reply&after=12` | GET | 按数据源独立游标读取缓存输出 |
| `/messages` | POST | `{"text":"确认，改为充电","message_id":"m2"}` |
| `/events?after=12` | GET | 非阻塞读取增量事件 |
| `/events?after=12&stream=1` | GET | SSE异步订阅，支持 `Last-Event-ID` |
| `/receipts` | POST | `{"output_id":"...","status":"COMPLETED"}` |
| `/cancel` | POST | `{}`，请求取消当前内部会话 |

SSE连接每30秒正常结束，客户端按最后收到的事件 `id` 重连；`InteractionClient.events()` 提供单连接生成器。事件使用网关稳定递增游标，不因内部会话换代而归零。环形记录覆盖时返回 `truncated` 或 SSE `gap`，客户端应重新查询状态，不把缺失记录当成未发生。SSE并发上限16条，总HTTP处理上限32条，给普通查询和输入保留处理空间。每个入口最多缓存512条事件、32条待提交命令及4096个消息去重编号，整个网关最多128个对话路由；达到边界明确返回429。

## 非阻塞状态

状态由 R2R 和网关维护，不从模型的自然语言推断。响应包含 `state`、`terminal`、`generation`、`cursor`、`error`、`updated_at_ms`。

| 状态 | 含义 |
| --- | --- |
| `IDLE` | 入口空闲，可以接收新输入 |
| `QUEUED` | 输入等待接入或处理 |
| `STARTING` | 内部任务正在启动 |
| `THINKING` | 仲裁模型正在推理 |
| `OBSERVING` | 正在调用已授权观察服务 |
| `RUNNING` | 业务活动执行中 |
| `WAITING_INPUT` | 等待用户澄清或确认 |
| `WAITING_RESOURCE` | 等待所需服务或设备 |
| `STOPPING` | 正在收束执行 |
| `PAUSED` | 活动暂停，等待恢复 |
| `BLOCKED` | 切换受阻或当前活动需处理 |
| `COMPLETED` | 任务会话正常结束 |
| `CANCELLED` | 收到取消请求或会话已取消；物理停止由执行回执与设备证据确认 |
| `FAILED` | 仲裁或执行失败，结合 `terminal` 区分会话失败与活动故障 |
| `UNKNOWN` | 命令是否生效或物理执行结果待核实，应按原请求身份查询确认后处理 |
| `UNAVAILABLE` | 后端查询暂时失败，缓存表示上一次已知状态；恢复连接后查询最新执行证据 |

`generation` 区分同一公开入口内的内部会话换代。状态查询读取缓存，后台查询 Daemon；更新时间表达该快照的新鲜度。高级本机客户端也可用 `SessionClient.conversation_status(session_id)` 或 `r2r_cli conversation status <session_id>` 读取轻量运行时状态。

## 模型文本流与 TTS

任务的 `arbitration.model` 设置 `stream: true` 后，通用适配器读取兼容的 SSE chat completions，增量提取公开的澄清问题或信息回答文本。推理过程、内部JSON和工具参数不会作为语音输出。现有通知使用经过运行时验证的模板，动作完成状态由实际执行证据确定。

```python
import json

for event in robot.events(after=last_event_id):
    if event["type"] != "port.data" or event["port"] != "reply":
        continue
    output = json.loads(event["message"]["data"]["json"])
    if output["kind"] == "text.delta":
        synthesizer.prepare(output["decision_id"], output["text"])
    elif output["kind"] == "text.commit":
        synthesizer.play(output["decision_id"])
    elif output["kind"] == "text.revoke":
        synthesizer.discard(output["decision_id"])
```

使用旧 `source` 入口时，文本仍以顶层 `text.delta/commit/revoke` 事件提供。

- `text.delta` 为模型正在生成的暂定文本，供UI预览和TTS预合成。
- `text.commit` 表示完整响应及对应交互已被运行时接纳，关联最终 `output_id`。
- `text.revoke` 表示新输入、过期决定、截断或校验失败使该文本无效。
- `output` 提供完整接纳文本。丢失delta或模型未启用stream时，客户端仍可按完整输出合成。

**TTS 在 commit 后播放。** 流式阶段可预合成，收到 commit 后再播放对应文字。Task 内配置 `interaction.service` 时由该语音服务播放；外部应用接管 TTS 时省略这一绑定，确保每份输出由一个播放方处理。播放结束后通过 `/receipts` 返回输出回执。

## 主动获取证据

在仲裁绑定中授权可选择的观察能力，复用已注册的常驻service：

```yaml
services:
  shelf_vision:
    primitive: Acme.Vision.WaterInventory@1.0.0
arbitration:
  model:
    endpoint: http://127.0.0.1:8000/v1/chat/completions
    model: robot-arbitrator
    api_key_env: ROBOT_MODEL_API_KEY
    timeout_ms: 10000
  timeout_ms: 15000
  event_sources: [visitor_speech]
  max_observations: 3
  observations:
    water_stock:
      service: shelf_vision
      request: {operation: count_water, region: supply_shelf}
      description: 查看供水架上可见的水瓶数量
      max_age_ms: 15000
```

模型需要证据时返回：

```json
{"decision":{"kind":"observe","observation":"water_stock"}}
```

运行时检查允许列表和预算，用新的请求编号调用指定服务，再把结果放入 `context.evidence` 继续同一轮仲裁。模型请求的服务、参数、文件与网络地址均受允许列表和预算约束。观察服务返回普通结果，例如：

```json
{
  "observed_at_ms": 1795767000000,
  "count": 2,
  "region": "supply_shelf",
  "sensor": "camera_front"
}
```

运行时记录观察ID、收到结果时间、采集时间、新鲜度和成败。新鲜成功证据须包含采集时间、处于有效期内、观察成功，并符合大小与时间预算；观察结果在推理期间过期时，业务决定也会被拒绝。观察次数为每次仲裁尝试的1—8次，默认3次，整体仍受仲裁超时和会话激活预算约束。

这些授权由部署配置管理，复用原语已有的服务契约。观察服务应执行读取或推理；移动底盘、转动机械臂等主动观察应作为受设备授权控制的业务流程配置。视觉模型的“看见两瓶”描述当前观察区域；全仓库存与抓取完成状态分别通过库存系统和设备回执确认。

## 相机画面流与 VLM

相机对外持续提供画面，仲裁器按需从画面流中获取证据。两者的频率和生命周期相互独立：预览、检测器可以持续订阅，VLM 在需要视觉判断时按需取帧并调用模型。

提供两个标准常驻服务：

| 原语 | 职责 |
| --- | --- |
| `R2R.Perception.CameraStream@0.1.0` | 打开本机摄像头，持续发布 `sensor_msgs/msg/CompressedImage`，支持 `status` 查询 |
| `R2R.Perception.CameraObservation@0.1.0` | 订阅标准 `Image/CompressedImage`，缓存最新有效帧；收到 `snapshot` 请求时固定该帧为证据 |

CameraStream 所在 Worker 需安装 OpenCV；独立SDK环境可安装 `r2r-sdk[camera]`，嵌入式Worker应在对应Python环境安装 `opencv-python-headless`。CameraObservation 的 OpenCV 依赖用于将原始 Image 转换为 JPEG；接收压缩 JPEG/PNG 可直接处理。纯 LLM 任务按模型客户端依赖安装。

```yaml
services:
  front_camera:
    primitive: R2R.Perception.CameraStream@0.1.0
    params:
      camera_id: front
      frame_id: front_optical
      device: 0
      fps: 5
      max_width: 1280
      jpeg_quality: 85
  front_view:
    primitive: R2R.Perception.CameraObservation@0.1.0
    params:
      camera_id: front
      image_root: /var/lib/r2r/frames
      max_age_ms: 2000
      wait_timeout_ms: 3000
arbitration:
  model:
    endpoint: http://127.0.0.1:8000/v1/chat/completions
    model: robot-vlm
    api_key_env: ROBOT_MODEL_API_KEY
    stream: true
    timeout_ms: 20000
    image_root: /var/lib/r2r/frames
    max_image_age_ms: 30000
    max_image_bytes: 4194304
  event_sources: [visitor_speech]
  timeout_ms: 30000
  observations:
    front_scene:
      service: front_view
      request: {operation: snapshot}
      description: 查看前方桌面的水瓶和障碍物
      max_age_ms: 30000
```

此片段与任务已有的事件源和业务步骤合并使用。`camera_id` 相同的两个服务默认通过 `camera/<session_id>/front/frames` 主题连接，实际传输使用 `r2r/pubsub/` 前缀下的现有发布/订阅通道。相机只打开一次，可供多个消费者订阅。跨任务共享已有相机时，在源和消费者的 `params.topic` 中指定同一个固定主题；主题应按部署权限隔离。查询相机服务时发送 `{"operation":"status"}`，结果包含主题、发布/丢帧计数、最近帧信息及错误。

`arbitration.model.stream: true` 控制模型文本 SSE，相机连续发布由 CameraStream 的配置控制。示例中的两个 `image_root` 指向观察服务与模型适配器共同访问的证据目录；CameraStream 通过数据通道发布画面。

### 取证过程与跨节点传输

1. CameraStream 持续发布普通 `sensor_msgs/msg/CompressedImage`。`header.stamp` 表示源时间，`header.frame_id` 表示光学坐标系，`format/data` 表示压缩格式和图像字节。相机消息不携带仲裁会话或证据编号。
2. CameraObservation 持续接收，使用容量为1的 `latest` 队列，核对消息类型、采集时间、顺序和大小；慢消费者跳过旧帧，不积压历史画面。
3. 仲裁模型提出授权的 `observe/front_scene`，R2R 调用 front_view 的 `snapshot`。
4. 观察服务固定当时最新有效帧，保存独立证据文件，分配 `sample_id`，返回 `image_ref/observed_at_ms/source_id/message_type/coordinate_frame/source_stamp_ns/image_sha256` 等信息。证据身份属于本次取样，不要求上游相机生成。
5. 模型适配器从证据目录读取图像，以 `image_url` data URI 加入下一次 VLM 请求。后续视频帧不会改变已用于该次决定的证据。

CameraStream 与 CameraObservation 可以位于不同节点，图像字节通过现有 R2R/Zenoh 通道传输。CameraObservation 与仲裁 Worker 仍需读取同一证据目录；可将二者放在同一节点或部署受控共享目录。分开部署时，应配置共享目录或显式传输证据文件，使相对引用在两端均可解析。

### 其他消费者订阅画面

其他原语可直接订阅同一画面流：

```python
from r2r.camera import camera_topic

def on_frame(image):
    # 普通类型化消息，预览或检测器可以直接使用。
    jpeg_bytes = image.data
    source_time = image.header.stamp
    optical_frame = image.header.frame_id

self.subscribe(
    camera_topic(self._session_id, "front"),
    on_frame,
    type="sensor_msgs/msg/CompressedImage",
    queue_max_messages=1,
    queue_max_bytes=8404996,
    overflow_policy="latest",
)
```

传输复用现有 R2RM 类型帧和 CDR 编解码，类型由 `.msg` 定义和结构哈希校验。相机、预览、检测器和仲裁观察服务消费同一套标准消息。独立 SDK 内置消息编解码器与类型定义，可直接完成这些消息的编解码。

回调在订阅线程执行，耗时推理应交给消费者自己的有界执行队列。接入未压缩相机时，为 CameraObservation 指定 `message_type: sensor_msgs/msg/Image`；它支持 `rgb8/bgr8/mono8/rgba8/bgra8` 及行跨度，在取证时才通过OpenCV转成JPEG，接收端需安装相应可选依赖。深度图、点云和其他语义数据应使用对应的观察适配器解析。

旧 `encode_camera_frame/decode_camera_frame` 帧封装保留兼容用途，新相机源不再使用它。`header.frame_id` 标识坐标系；原始图像尺寸来自Image消息，CompressedImage的尺寸包含在图像编码内。重复或倒序的源时间戳不会替换当前样本，源时钟回拨后须恢复正常采集时间。摘要和证据编号在按需取样时生成。

### 性能、时间与证据保留

CameraStream 仅在显式配置后启动采集和发布线程，按 `fps` 选择发布帧，JPEG编码在发布时进行，不逐帧写文件。它持续读取驱动以减少排队，`fps` 控制发布频率，硬件采集帧率由驱动和传感器设置。CameraObservation 只保留一个最新帧，收到取证请求才写盘。普通任务不会创建这些线程或加载 OpenCV。

标准消息的 `header.stamp` 和返回的 `observed_at_ms` 记录相机主机接收帧的时间，硬件曝光时间由设备时间戳接口提供。跨节点时应同步各主机时钟，并在目标设备上测量驱动缓冲、采集到接收的延迟与时钟偏差。断流后超过新鲜度预算的帧不再接受，等待新帧超时则本次观察失败。

观察服务的证据目录及文件权限分别为0700和0600。默认保留120秒、最多128张、总计128MiB，可通过 `retention_ms/max_files/max_bytes` 调整；达到容量上限时拒绝新证据，保留仍有效的帧。清理由后续取证请求触发。模型适配器最多发送4张图片，合计原始图像字节不超过 `max_image_bytes`，默认4MiB，上限8MiB；data URI编码会增加请求体积。

旧 `R2R.Perception.CameraSnapshot` 保留直接本机取帧行为，便于兼容已有任务；新部署优先采用上述画面流与观察服务组合。LLM＋检测器/小型VLM也可共用相机流，由观察服务返回带来源与时间的结构化识别结果。

## 仲裁是原语的可选能力

仲裁器使用普通原语的参数、配置、生命周期、资源管理、输入输出、信号与服务接口。`arbitrate()` 和可选的 `monitor()` 在普通原语接口上增加仲裁与监测能力。需要自定义端口时，在现有 `services` 中声明实例，再通过 `arbitration.service` 引用它；不增加仲裁专用端口格式。

```yaml
services:
  sensor:
    primitive: R2R.Example.Sensor
    outputs:
      samples: sensor_bus

  brain:
    primitive: R2R.Example.Arbitrator
    params:
      config:
        threshold: 0.8
    inputs:
      sensor: sensor_bus
    outputs:
      telemetry: telemetry_bus
    emits:
      observed: brain.observed

arbitration:
  service: brain
  event_sources: [speech]

# 在对应意图分组的 steps 中使用：
# - step_id: display
#   action: R2R.Example.Display
#   inputs: {data: telemetry_bus}
#   waits: {start: brain.observed}
```

示例中的原语名和端口名由应用定义，需在原语 spec 中声明。`services.brain.inputs` 是普通数据端口接线。仲裁从 `event.data.text` 和运行时 `context` 直接读取输入。旧的 `arbitration.inputs/steps` 保留兼容并产生迁移提示，不作为新任务的推荐接入方式。端口映射沿用普通 step 的对象格式、字符串数组和 `{port, var}` 数组格式。`waits`、`emits`、`depends_on`、节点约束、CPU 约束以及 `params.config` 也沿用现有语义。

同一个实例可实现自定义 `serve(request, context)` 并声明 `request_schema/result_channels`。Task 的普通 service 步骤调用该方法；仲裁调度调用 `arbitrate()`，其返回值单独按仲裁协议检查，不受业务 `result_channels` 限制。覆盖 `serve()` 后，默认的 `monitor.status` 请求处理不会自动拼接到用户方法中；监测信息仍可从 `monitor_status()` 或 step 的 `health.details.monitor` 读取。

在仲裁任务中，类型化 Stream 端口采用会话范围内稳定的通道，常驻实例与后续激活的动态步骤使用同一接线，不因子流程重编译而更换常驻实例的端点。新消费者按普通流的实时语义读取后续消息，不自动回放历史数据。RPC/Blob 端口保留原有单次执行及依赖传值语义，不转换成连续流；需要每次请求返回的数据，应放在 `serve()` 的结果通道中。

自定义原语可以继承 `r2r.Arbitrator` 复用主模型，也可以继承 `R2RPrimitiveBase` 自行实现 `arbitrate()`。Python 与 C++ 的常驻绑定复用同一编译路径；可选的受管 `monitor()` 仍是 Python 接口。业务服务与 `arbitrate()` 使用同一受管请求队列，监测线程可与它们并发，共享状态需按前述规则同步。

### 平级绑定

同一任务或子流程可以使用 `arbitrators.<name>` 绑定多个 v2 仲裁器，意图分组通过 `arbiter: <name>` 连接本层入口。`model`、`service`、`observations`、`interaction` 和 `monitor` 的配置方式与单个 `arbitration` 相同，例如模型配置写在 `arbitrators.reception.model`，监测配置写在 `arbitrators.reception.monitor`。需要各自模型配置或各自监测时，使用独立原语绑定或独立服务实例；同一个常驻服务实例只支持一份监测绑定，并要求一致的模型配置。

外部客户端向任务提交来源事件，内部活动与模型选择由任务配置和运行时管理。命名仲裁器显式声明 `event_sources`；共享来源通过不同的 `priority` 排序，只在前一个返回 `unhandled` 时继续。HTTP 交互入口、流式文本和状态查询沿用原接口。会话级状态与历史仍共享，意图契约和活动控制按仲裁器归属校验。配置示例见[平级仲裁器](conversational-arbitration.md#同一作用域的平级仲裁器)。

## 仲裁器内的主动监测

主动检测通过仲裁原语的可选 `monitor(sample, context)` 方法接入，检测策略与仲裁逻辑在同一原语中实现。仲裁原语可自行订阅相机等标准数据流，用户在原语中实现检测策略；R2R 管理有界队列、采样节流、状态稳定窗口、冷却、取消和订阅清理。返回的检测条件由运行时转换成内部仲裁唤醒，不作为外部事件源暴露。

```python
import r2r

@r2r.primitive(name="Acme.Arbitration.Reception", version="1.0.0", author="Acme",
               spec={"summary": "迎宾仲裁", "args": [{"name": "model", "type": "object"}],
                     "inputs": [], "outputs": [], "waits": [], "emits": []})
class ReceptionArbiter(r2r.Arbitrator):
    def setup(self):
        # 按用户选择加载轻量检测模型、传统视觉算法或设备专用库。
        self.detector = load_local_person_detector()

    def monitor(self, sample, context):
        # 每次收到的是最新一帧；慢处理期间的旧帧会被新帧覆盖。
        if context.cancelled():
            return None
        result = self.detector.detect(sample.message)
        if result.uncertain:
            return None  # 未知不会被当作无人
        return r2r.Detection("visitor", result.person_present,
                             {"count": result.person_count})

```

标准模型仲裁直接使用内置原语。本地检测或业务扩展可通过子类实现 `setup()` 和 `monitor()`，并沿用继承的 `arbitrate()` 按需加载主模型；基类的模型加载独立于 `setup()` 执行。

任务将输入主题、标准消息类型和检测条件声明在仲裁器绑定中：

```yaml
arbitration:
  primitive: Acme.Arbitration.Reception@1.0.0
  model:                         # 主仲裁模型
    endpoint: https://model.example/v1/chat/completions
    model: task-arbiter
    api_key_env: R2R_ARBITER_KEY
    stream: true
  monitor:
    inputs:
      front:
        topic: camera/{session}/front/frames
        type: sensor_msgs/msg/CompressedImage
        max_age_ms: 2000
        max_bytes: 4194304
    conditions:
      visitor: 接待区域内出现来宾
    interval_ms: 250
    timeout_ms: 500
    stable_ms: 500
    release_ms: 1500
    cooldown_ms: 30000
    emit_departure: false
  event_sources:
    - visitor_speech
```

`monitor()` 返回 `r2r.Detection(key, present, data)`、多个 Detection 或 `None`。`None` 表示未知；`present` 必须是布尔值。`data` 是有界 JSON 对象，供仲裁上下文解释检测结果。未知结果会清除未完成的稳定窗口，不会被认作离开。条件达到稳定窗口后，R2R 只生成一条内部事件并唤醒 `arbitrate(event, context)`；同一次持续占用不会逐帧触发。确认离开后重新布防，`cooldown_ms` 限制重复迎宾。需要离场决策时才配置 `emit_departure: true`。

输入消息仍是标准 R2R pub/sub 数据。图像用 `sensor_msgs/msg/CompressedImage` 或配置的 `sensor_msgs/msg/Image`；其他传感器可以使用其类型化消息。订阅队列固定为 latest，超出 `max_bytes`、过期、倒序或错误类型的消息不会调用用户方法。`interval_ms` 限制监测调用频率，`timeout_ms` 是单次调用的协作式预算，超时结果会被丢弃。自定义方法通过 `context.remaining_ms` 设置检测库的 I/O 超时，并检查 `context.cancelled()`；Python 线程不会被强行中断。取消任务时 R2R 发出停止信号，等待监测退出后退订，超过宽限期仍在运行时，标记清理失败并阻止复用该 Worker。

### 原语接口与并发边界

| 接口 | 调用方与职责 |
| --- | --- |
| `setup()` / `teardown()` | 原语初始化与清理；监测订阅由运行时自动管理 |
| `monitor(sample, context)` | 单个监测线程串行调用用户检测逻辑，不在传输回调中运行 |
| `arbitrate(event, context)` | 处理文本、生命周期和内部监测事件，只返回已声明 Task 能力的决定 |
| `monitor_status()` | 不等待模型的本地快照；统计接收、拒绝、处理、触发和错误次数 |
| `serve({"operation": "monitor.status"}, context)` | 通过已有原语服务机制读取同一快照；也可从 step 的 `health.details.monitor` 查询 |

`sample` 包含输入名称 `input`、标准消息 `message`、源时间 `observed_at_ms`、接收时间 `received_at_ms`、`message_type` 和 `coordinate_frame`。`context` 提供条件描述 `conditions`、剩余预算 `remaining_ms` 和取消查询 `cancelled()`。返回值中省略的条件表示本次未知；同一输入上的未知或异常会重置该输入正在累计的稳定窗口，其他输入的窗口保持原状态。条件状态过期后查询返回 `present: null`，重新触发来宾进入前，应先明确检测到离开。

`monitor()` 与 `arbitrate()` 可以并发执行。自定义原语应分别保存检测器和主模型实例；需要共享可变状态时由原语加锁。监测 hook 当前用于 Python v2 原语，已有 C++ v2 仲裁接口保持不变。

每个输入最多保留一个待处理样本；输入最多8路，条件最多16项。`max_age_ms` 默认2000，`max_bytes` 默认1048576。默认 `interval_ms/timeout_ms/stable_ms/release_ms/cooldown_ms` 分别为200/1000/500/1500/30000，`emit_departure` 默认为 `false`。省略时间戳的传感器消息按接收时间判断断流；识别到达前的网络积压应使用源时间戳，跨节点源时间依赖部署时的时钟同步。

使用模型检测时，标准 `R2R.Core.ConversationalArbiter` 可通过 `monitor.model` 配置独立的轻量视觉模型，并使用相同的 `conditions`。监测模型负责条件判断，主仲裁模型通过 `arbitration.model` 生成 Task 决定。监测间隔按检测模型耗时与传感器频率设置，相机采集、监测和主模型推理各自按需运行。自定义原语可组合多个主题、融合检测器，也可用普通代码规则实现 `monitor()`。

对外交互入口继续只接收通用文本，不接收检测器结果或图像二进制。摄像头和传感器数据由 Task 配置的监测订阅送到仲裁原语；语音识别结果通过外部 `/messages` 提交；内部事件的数据包含 `key/condition/present/kind/observed_at_ms/input/message_type/coordinate_frame/result`，随后按原有事件接纳和仲裁规则处理。外部可通过状态、SSE 观察对话和执行进展，通过 step 健康状态查询监测计数。内部监测来源由受部署权限控制的既有 pub/sub 通道提交，公开 `task_event` 会拒绝该来源。本地发布状态与调度端接纳回执分别记录。相机取证仍使用授权的观察服务，证据元数据和模型图像输入格式沿用前述标准流程。

旧任务仍可将独立 `PresenceEvents` 的 Task 事件作为普通 `event_sources` 输入；它保留兼容用途。新任务优先通过仲裁器内 `monitor()` 管理检测策略与结果。

### 无人值守启动

已有交互入口可这样配置：

```json
{
  "clients": ["frontdesk_app"],
  "agents": {
    "frontdesk": {
      "task_id": "reception",
      "source": "visitor_speech",
      "autostart_client": "frontdesk_app"
    }
  }
}
```

网关启动任务后，外部程序即使只订阅SSE、不发送文本，也能接收主动迎宾的输出。`autostart_client` 必须是已配置的身份，状态目录和socket路径按部署配置补全。任务由网关管理时，后续语音输入进入同一路由中的现有会话。

不使用交互网关时，现有jobs配置支持：

```yaml
jobs:
  - id: reception_background
    task: reception
    trigger: boot
    restart: never
```

启动一个常驻父任务，持续复用其会话，迎宾等业务分组在内部按事件调度。

### YAML 锚点和别名

`&frames` 是 YAML 的锚点，`*frames` 是引用该锚点的别名。例如：

```yaml
first_path: &frames /var/lib/r2r/frames
second_path: *frames
```

解析后两个字段的值都是 `/var/lib/r2r/frames`，与数据流无关。锚点只用于同一 YAML 文档内复用配置值，属于可选写法；上面的任务示例直接重复路径，更便于阅读。

## 测试范围

`test_camera_stream.py` 覆盖连续发布、最新帧缓存、顺序、新鲜度、PNG/JPEG及资源释放；`test_interaction_config.py` 覆盖内联配置、本机token查询、权限检查、快照缓存及模拟相机；`test_interaction_p0.py` 覆盖外部入口、身份隔离、非阻塞查询、幂等与不确定提交、SSE、Unicode增量解码、图像目录和时间约束。`test_arbitration_e2e.py` 使用真实Daemon和Worker验证HTTP入口启动任务、文本先于模型完成到达、提交/撤销，以及主动观察和过期证据。

新增测试使用本地确定性模型服务，不复用或重新申请此前的真实模型密钥。它验证协议与运行时，并不代替真实VLM的计数准确率或不同供应商的流式协议兼容性测试。

### 观察后的信息回答

仅回答“现在有几瓶水”等事实问题而不启动业务时，可以在观察后返回 `wait/no_change` 和 `interaction.kind: answer`：

```json
{
  "decision": {"kind": "wait", "reason": "no_change"},
  "interaction": {
    "kind": "answer",
    "text": "供水架上可见两瓶水。",
    "evidence_ids": ["本轮运行时生成的观察编号"]
  }
}
```

运行时验证引用的观察是否已注册且仍新鲜。回答文本走相同的暂定流、提交及回执链路，不改变任务执行状态，也不作为物理完成证据。

## 标准消息与流数据

```python
robot.ports()
robot.write("speech", {"text": "请介绍一下这里", "images": [], "image_urls": []},
            type="r2r_msgs/msg/Prompt", message_id="speech_1")
page = robot.read("camera_frames", after=0)
```

写入封装为 `{"port":"speech","message_id":"speech_1","type":"r2r_msgs/msg/Prompt","data":{...},"timestamp_ms":...}`。`data` 使用标准消息的 JSON 表达，二进制字段沿用 SDK 的 base64 表达。SDK 消息对象也可直接传给 `write()`，类型从对象取得。`send()` 是唯一一个已授权 Prompt/String 输入时的文本便捷方法，多个文本输入时使用 `write()` 指明数据源。

HTTP 202 表示网关已持久接纳，后续事件 `input.published` 或 `input.rejected` 表示 Daemon 接纳结果。流写入的 `delivery: published` 表示数据已发布；消费与业务完成状态通过原语执行结果确认。相同消息编号和内容可重试，编号与内容冲突返回 409。命令回复丢失进入 `UNKNOWN`，网关保留不确定结果，由接入方处理。

`kind: stream` 直接连接普通原语的 stream 端口，可用于无仲裁器的常驻任务。公开流和内部消费者共享原有通道，独立采样缓存供 API 读取。`delivery: latest` 保存最近一条，`snapshot` 在触发事件附近按 `max_skew_ms` 选样本，`max_age_ms` 排除过期样本。R2RM 帧中的源时间戳会保留，未带时间戳的帧使用接收时间。高频流到达只更新缓存，仲裁触发时才读取和解码快照，模型可从 `context.sources` 取得数据。

事件型公开数据源使用仲裁协调器；普通原语的连续输入输出使用 `kind: stream`。服务的 `on_event.trigger` 和数据源的 `producer.service` 延续现有事件处理链。外部事件写入受事件系统的 60000 字节限制，流式单条消息上限为 1 MiB。大图像和连续音视频优先在内部流与 Blob 通道传输，外部 HTTP 接口适合受限大小的采样与业务消息。

`read()` 返回 `messages`、`next_cursor`、`truncated`、`generation` 和 `closed`，每条消息包含 `sequence`、`timestamp_ms`、`type` 和 `data`。消费者各自维护游标，读取会保留缓存内容。环形覆盖或丢弃会报告 `truncated`；外部读取保留关闭会话的最后一段记录。Daemon 最多保存 128 份公开会话状态，达到上限后回收已关闭会话。每份流缓存总量为 4 MiB，默认每源 32 条，可配置 1–1024 条；仲裁文本沿用会话日志最近 256 条和 8 MiB 的上限。网关输出缓存每源最多 256 条和 2 MiB。

入口按“认证身份 + agent”隔离会话。需要语音输入与 TTS 共享对话的接入进程使用同一应用身份；不同身份各自拥有独立会话。活动会话使用启动时的数据源契约，新会话读取最新任务配置。

同机工具可使用 `SessionClient.io(session_id, action="describe")`，写入时传 `action="write", port=..., message=...`，读取时传 `action="read", port=..., after=...`。对应 Daemon 命令为 `session_io`，继承 Daemon 的认证控制。

## 输入端口与服务触发

端口写入负责将标准消息送入声明的 `data_sources`。服务配置 `on_event.trigger: 端口名` 后，每条通过类型校验、去重并接纳的新事件触发一次调用；省略 `on_event.request` 时，消息业务载荷整体传入 `serve(request, context)`。设置 `target: arbitrators.名称` 则将输入交给对应仲裁器，由仲裁器决定是否激活业务流程。

步骤中的 `request: ${data_sources.command}` 仅描述该步骤调用时读取的载荷。步骤仍由流程依赖或仲裁活动激活，引用自身不会建立持续订阅。内部步骤也能通过 `request: ${steps.prepare.result}` 直接传递上一调用的完整结果。完整规则与两条路径见[服务定义与调用](services.md#外部输入与内部触发)。
