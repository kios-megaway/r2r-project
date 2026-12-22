# 综合迎宾接待示例

本示例提供一份完整任务和七个 Mock 原语，串起持续相机数据、内置主动监测、对话仲裁、共享服务、普通步骤、多层子流程与统一外部输入输出。接待业务包括主动问候、饮品登记、场地引导、饮品追问和按需查看相机画面。

Mock 相机输出可解码的 PNG 图像，内置监测读取图像中的模拟标记。播报、订单和导航均使用模拟实现，不连接机器人运动、饮品设备或音频硬件。真实部署时替换这些原语，保留任务边界与公共契约。

## 文件与入口

| 文件 | 内容 |
| --- | --- |
| [`tasks.yaml`](tasks.yaml) | 完整任务、仲裁器参数、服务、子流程、数据源和外部端口 |
| [`primitives/`](primitives/) | 相机、仲裁、文本、播报、订单、导航和首帧检查原语 |
| [`mock_model.py`](mock_model.py) | 本地确定性模型协议服务，支持 JSON 和异步 SSE 响应 |
| [`run_demo.py`](run_demo.py) | 独立运行目录、Daemon、12 个 Worker、模型 Mock 和 HTTP 网关 |
| [`interaction.json`](interaction.json) | 外部端口授权、应用身份和自动启动配置 |
| [`client.py`](client.py) | 对话、按钮、图像读取、状态和取消客户端 |
| [`tests/`](tests/) | 原语单测和真实 Daemon／Worker 端到端测试 |

## 场景与数据流

```text
Mock 相机服务 ── 标准 CompressedImage ─┬─ camera_frames ─┬─ startup.inspect_frame
                                   │                 └─ 外部 API 读取
                                   └─ 会话内相机 topic ┬─ reception.monitor()
                                                      └─ camera_snapshot

来宾稳定出现 → 内置 monitor → 仲裁器 → welcome → greet 组合服务
                                                    ├─ introduce 普通子流程
                                                    │  ├─ prepare 普通 execute
                                                    │  └─ speak 共享播报
                                                    └─ offer_help 共享播报

ASR／键盘 → dialogue → reception.arbitrate(event, context)
                            ├─ order_drink → drinks → normalize → order_backend → speech
                            ├─ guide_visitor → guide → explain → escort 子流程
                            │                                  ├─ navigation
                            │                                  └─ arrived → speech
                            ├─ 追问 → reply → 用户回答 → 原任务上下文 → 继续决策
                            └─ observe(scene) → camera_snapshot → 固定新鲜帧 → 模型继续判断

按钮 → drink_orders ── on_event ─→ 同一个 drinks 服务 → order_receipts
按钮 → guide_requests ─ on_event → 同一个 guide 服务  → guide_receipts

order_backend.receipts → order_updates → 任意调用路径的订单结果
speech.utterances      → spoken_text   → 外部 TTS
仲裁文本及提交事件     → reply         → 外部对话／TTS
```

相机服务持续采集，仲裁器按 250 ms 间隔处理最新帧，来宾稳定出现 500 ms 后产生一次到访事件。持续在场不会每帧唤醒大模型；离开满足释放窗口并再次到来后，才能再次触发迎宾。Mock 的 `visitor on/off` 仅改变相机生成的画面，检测结果仍由同一仲裁原语的 `monitor()` 产生。

启动时，普通 `startup` 子流程读取同一个 `camera_frames` 数据源，完成首帧检查后播报准备就绪。其他业务通过仲裁意图或外部按钮按需运行。共享服务在会话内复用，不按每条消息重新装载。

## 本地运行

### 从 Runtime ZIP 启动

解压后进入包根目录，安装并启动本例。

```bash
./setup.sh
./venv/bin/python examples/comprehensive_reception/run_demo.py
```

另开终端进入同一目录。将 `RECEPTION_RUN` 指向启动器打印的运行目录。使用 `--port` 启动时，将 `R2R_AGENT_URL` 设置为启动器打印的地址。

```bash
RECEPTION_RUN=/path/to/runtime-dir
export R2R_APP_TOKEN="$(./bin/r2r_cli interaction token reception_app \
  --config "$RECEPTION_RUN/interaction.json")"
./venv/bin/python examples/comprehensive_reception/client.py ports
./venv/bin/python examples/comprehensive_reception/client.py status
./venv/bin/python examples/comprehensive_reception/client.py watch
```

### 从源码启动

在 `r2r/` 源码目录运行以下命令。启动器使用源码构建中的 Worker。需要选择其他构建目录时使用 `--build`，需要覆盖 Worker 的 Python 安装目录时使用 `--python-home`。

```bash
export PYTHONPATH="$PWD/python_sdk${PYTHONPATH:+:$PYTHONPATH}"
python3 examples/comprehensive_reception/run_demo.py --build "$PWD/build-e2e"
```

源码模式使用 `build-e2e/bin/r2r_cli` 查询令牌，并以设置了同一 `PYTHONPATH` 的 `python3` 调用客户端。下文的客户端命令以 `python3` 表示所选环境中的 Python。ZIP 用户使用 `./venv/bin/python`。

启动器创建独立的私有运行目录，复制本例原语并生成节点配置，在回环地址启动 Daemon、模型 Mock 和网关。`--runtime-dir` 可指定一个全新的运行目录，`--port` 可更换 HTTP 端口。按 Ctrl+C 停止示例，日志保存在运行目录中。

网关打印地址时，迎宾会话可能仍在启动。如果 `status` 返回 `QUEUED` 或 `STARTING`，稍后再查一次。`generation` 大于 0 且状态为 `IDLE` 或 `RUNNING` 时，会话已就绪，可以提交输入。

第三个终端配置相同环境后可逐项交互。`watch` 持续显示模型文本事件、业务播报和订单回执，跳过连续相机帧的打印。复现多轮对话时，先等到“您想喝水还是咖啡？”的 `text.commit`，再发送“两杯咖啡”。

```bash
# 主动迎宾：改变模拟画面，检测由仲裁器内部完成。
python3 examples/comprehensive_reception/client.py visitor on

# 模糊诉求引发追问；后续文本补齐饮品选择。
python3 examples/comprehensive_reception/client.py text '我想喝点东西'
python3 examples/comprehensive_reception/client.py text '两杯咖啡'

# 按钮入口直接调用相同组合服务，数量取契约默认值 1。
python3 examples/comprehensive_reception/client.py --message-id button-order-001 order water
python3 examples/comprehensive_reception/client.py guide reception

# 文本仲裁触发多层引导子流程，以及按需相机取证。
python3 examples/comprehensive_reception/client.py text '请带我去会议室'
python3 examples/comprehensive_reception/client.py text '看看画面'
python3 examples/comprehensive_reception/client.py frame /tmp/reception-frame.png

# 离开超过释放窗口后再次出现，可重新触发主动迎宾。
python3 examples/comprehensive_reception/client.py visitor off
sleep 3
python3 examples/comprehensive_reception/client.py visitor on

python3 examples/comprehensive_reception/client.py status
python3 examples/comprehensive_reception/client.py cancel
```

`frame` 使用独占创建，防止覆盖已有文件。同一次输入重试时复用 `--message-id`；输入接纳回执只表示入队，业务结果以结果流、事件回执和步骤完成事件为准。

## 配置层次

### 仲裁与能力契约

任务只声明一个具名仲裁器，模型配置归属于仲裁原语参数：

```yaml
arbitrators:
  reception:
    primitive: R2R.Demo.ReceptionArbiter@0.1.0
    params:
      model:
        endpoint: http://127.0.0.1:8767/v1/chat/completions
        model: reception-mock
        api_key_env: R2R_RECEPTION_MODEL_KEY
        stream: true
steps:
- step_id: order_drink
  arbiter: reception
  service: drinks
```

`drinks.request_schema` 是唯一的公共点单契约，定义 `beverage` 枚举、`quantity` 默认值和范围。运行时自动向模型公开 `order_drink` 的字段与关联能力；意图入口不重复 `slots`、`request` 或 `on_intent`。模型提供业务值，运行时负责校验、填默认值和将本次请求传入服务。

更换内部普通步骤、增加播报或调整子流程时，仲裁器代码保持不变。新增模型可选业务时，增加带明确契约与描述的组合服务和 `arbiter: reception` 入口即可。`mock_model.py` 的关键词分支仅用于确定性演示，接入通用模型后由 SDK 传递任务能力与上下文。

### 服务与普通子流程

`greet`、`drinks`、`guide` 是按请求执行内部步骤图的组合服务。`speech`、`order_backend`、`navigation`、`camera`、`camera_snapshot` 是共享原语实例，分别通过 `serve(request, context)` 接收单次请求。

`introduce`、`escort`、`startup` 是普通子流程组，使用相同的 `steps` 结构，不引入另一套节点语法。内部通过 `result` 向外公开命名结果，外层只依赖这些公开结果。

```yaml
- step_id: create_order
  service: order_backend
  request:
    beverage: ${steps.normalize.result.text}
    quantity: ${request.quantity}
```

`${request.quantity}` 读取本次服务请求，`${steps.normalize.result.text}` 读取同一作用域的前序结果，并自动建立数据依赖。只有需要额外执行顺序时才写 `depends_on`，例如先说明目的地、后开始模拟引导。

`${路径}` 必须占据整个值，保留原类型；不在字符串中拼接引用。文本组合在普通 `ReceptionText` 原语中通过 `text/prefix/suffix` 完成。`params` 是初始化参数，服务 `request` 是单次业务输入，两者分别声明。

### 外部输入与内部调用

按钮输入仍是标准消息，直接桥接同一组合服务：

```yaml
services:
  drinks:
    # 公共 request_schema、内部 steps 和 result 见完整任务。
    on_event:
      request:
        beverage: ${data_sources.drink_orders}
    publish: {source: order_receipts}
data_sources:
  drink_orders:
    type: std_msgs/msg/String
    external: input
```

`on_event.request` 定义事件触发时传给服务的参数。请求只引用一个可触发事件的数据源时，R2R 在编译任务时自动将它设为触发源。相机控制采用这种写法。

```yaml
on_event:
  request:
    present: ${data_sources.camera_control}
publish:
  source: camera_state
```

客户端把 `{"data": true}` 写入 `camera_control`，R2R 根据请求中的唯一来源 `camera_control` 发起一次 `camera` 服务调用。`request` 构造该调用的业务请求。`${data_sources.camera_control}` 取这条触发消息的 `Bool.data` 字段，`present` 是相机服务 `request_schema` 定义的参数名。整值引用保留布尔类型，因此 `camera.serve()` 收到 `{"present": true}`。

在 `on_event.request` 的具名参数中，`${data_sources.camera_control}` 根据已声明的 `std_msgs/msg/Bool` 类型提取 `data` 标量。`String` 同样可以省略 `.data`，因此点单和引导分别映射为 `beverage` 和 `destination`。结构化消息保留完整消息体，仍通过字段名读取所需内容。直接写 `request: ${data_sources.camera_control}` 则传递完整消息对象；省略 `.data` 的标量简写限于事件请求内的具名参数。服务内部的 `${request.beverage}` 读取已经校验的业务参数。

请求引用多个数据源时，使用 `trigger` 表达哪个事件或哪组新事件发起调用：

```yaml
on_event:
  trigger:
    and:
    - camera_control
    - or: [drink_orders, guide_requests]
  request:
    present: ${data_sources.camera_control}
```

这里每轮等待一条相机控制消息，以及点单或引导消息中的任意一条，满足后发起一次调用并清空该服务的本轮状态。该段仅演示触发条件，业务任务按各自请求契约选择参数。参与触发的消息在入队时固定，默认 `delivery: event` 也能同时读取它们；数据源的 `max_age_ms` 约束等待中的消息。`${event.data}` 对应使条件最终满足的那条消息。只写 `trigger: camera_control` 时，完整消息体直接作为请求。旧 `on_event.source` 字段在任务校验时提示改用 `trigger`。

`publish` 发布由 `on_event` 发起且成功的服务调用结果。仲裁或内部调用从步骤结果取得服务返回值。本例另外把订单原语的 `receipts` 普通输出端口导出为 `order_updates`，使外部能够统一看到所有调用路径的订单，以 `order_id` 识别业务记录。

## 监测与取证配置

`monitor` 和 `observations` 都是 R2R V2 仲裁绑定的可选任务字段，由任务编译器校验。`front`、`visitor`、`scene` 和 `camera_snapshot` 是本例起的名字。

| 配置 | 调用方与时机 | 本例行为 |
| --- | --- | --- |
| `monitor` | 会话运行时订阅 `inputs`，按限频调用支持监测协议的 Python 仲裁原语的 `monitor(sample, context)` | 读取 `camera/{session}/front/frames` 的标准 `CompressedImage`。原语识别 Mock PNG 标记，返回 `Detection('visitor', present, …)`。运行时用 `conditions` 校验条件名，并根据稳定、释放和冷却窗口产生 `arbitration.monitor` 事件。 |
| `observations` | 一次仲裁中，运行时收到 `observe` 决策后，从声明的证据服务中取证 | `observe(scene)` 调用常驻 `camera_snapshot`，传入 `{operation: snapshot}`。运行时检查返回的采样时间，附上 `evidence_id` 和成功状态，将结果加入同一轮仲裁的 `context.evidence`。 |

`monitor` 使用 R2R 统一定义的字段。启用监测时只需填写 `inputs` 和 `conditions`，其余字段可按场景覆盖默认值。

| 字段 | 必填或默认值 | 填写依据 |
| --- | --- | --- |
| `inputs.<名称>.topic`、`type` | 至少一项输入，每项都填这两个字段 | `topic` 和 `type` 取自发布端。输入名传给原语的 `sample.input`。如果原语按输入名分流，使用它约定的名字。 |
| `conditions.<名称>` | 至少一个条件，每项填写描述 | 条件名与原语返回的 `Detection.key` 一致。描述会随事件提供给仲裁器，检测判据由 `monitor()` 实现。 |
| `inputs.<名称>.max_age_ms` | 2000 ms | 可接受的最大样本年龄。 |
| `inputs.<名称>.max_bytes` | 1 MiB | 按数据大小设置接收预算，例如压缩画面的大小。 |
| `interval_ms` | 200 ms | 两次监测调用的最短间隔。实际频率还取决于数据到达和检测用时。 |
| `timeout_ms` | 1000 ms | 单次监测回调的协作式预算。超时结果会被丢弃。 |
| `stable_ms` | 500 ms | 判为出现前检测结果需保持 `true` 的时间。 |
| `release_ms` | 1500 ms | 判为离开前检测结果需保持 `false` 的时间。 |
| `cooldown_ms` | 30000 ms | 同一条件两次到访触发的最短间隔。 |
| `emit_departure` | `false` | 设置为 `true` 时也投递离开事件。 |
| `model` | 可选，本例省略 | 检测模型配置。具体检测由原语实现，主仲裁模型由 `params.model` 配置。 |

原语的监测能力标记说明它是否支持监测协议。当前输入消息类型、依赖的输入名和可返回的条件名由原语作者在说明或示例中给出。以迎宾原语为例，它读取 `sample.message` 中的压缩图像，`front` 是任务给输入取的名称，`visitor` 是代码固定返回的条件名。

原语在 `monitor(self, sample, context)` 中使用 `sample.input`、`sample.message` 和 `context.conditions["visitor"]` 分别读取输入名、消息和条件描述，用 `context.remaining_ms` 读取当前回调的剩余预算。`interval_ms`、`stable_ms` 等由 `MonitorRunner` 自己读取并执行。编译器把整块配置注入 `self.params["__arbitration_monitor"]`，这是 Worker 创建 `MonitorRunner` 时读取的内部字段。检测算法专用参数通过原语 spec 的 `args` 声明后，由原语从 `self.params` 读取。

本例监测每轮间隔至少 250 ms，只处理有效的新样本，接受的帧龄上限为 2 秒，单轮监测结果的时间预算为 500 ms。出现稳定 500 ms 才产生到访事件。离开稳定 500 ms 后恢复可触发状态，本例仅发到访事件。两次到访事件至少相隔 2 秒。

`observations.scene.description` 作为模型可用的取证能力描述。R2R 对证据执行独立的 5 秒新鲜度检查。`camera_snapshot` 自己选择不超过 2 秒的有效帧。服务可复用请求前已缓存的有效帧。启动时它订阅同一相机 topic，收到 `snapshot` 请求时才固定图像并写入 `image_root`。

## 子流程的触发与结果

任务启动后的普通步骤是 `startup`。顶层 `welcome`、`order_drink`、`guide_visitor` 各自通过 `arbiter: reception` 注册为可选业务入口。模型返回意图及业务值后，R2R 根据入口找到对应服务，用公共 `request_schema` 校验并补齐本次请求。`on_event` 也可直接调用服务。组合服务中的 `steps` 定义内部执行顺序。

### 相机采集与启动检查

- 会话创建时装载 `camera`。`setup()` 启动 5 fps 采集，初始画面无来宾。每帧写入 `frames → camera_frames`，同时发布到会话内相机 topic。`camera_frames` 供普通原语和外部 API 读取，topic 供 `monitor` 和 `camera_snapshot` 订阅。
- `startup.inspect_frame` 从 `camera_frames` 读取一帧，计算帧龄并返回 `format` 与 `age_ms`。等帧超时会使该步骤失败。成功后 `startup.announce_ready` 调用共享 `speech`，从 `spoken_text` 输出“接待系统准备就绪”。`startup.result` 汇总 `camera_format`、`camera_age_ms` 和 `spoken`，这些是步骤结果。启动流程走普通调度，会话随后持续接待外部请求及到访事件。

### 相机控制、来宾检测与迎宾

- 写入 `camera_control={"data": true}` 后，`on_event` 调用 `camera.serve({"present": true})`。运行时将 `{"present": true}` 作为控制回执发布到 `camera_state`，后续相机帧带有来宾标记。`false` 让后续帧恢复为空场景。相机控制与到访判定分别完成。
- `reception.monitor()` 从新帧返回 `visitor` 检测结果。满足稳定窗口及冷却窗口后，R2R 给 `reception.arbitrate()` 投递 `arbitration.monitor`。Mock 模型收到该事件，选择 `intent: welcome`。外部 `dialogue` 中含“你好”或“欢迎”的文本也可选中该入口，实际选择遵循 Mock 的匹配顺序。
- `welcome` 调用 `greet`。模型省略称呼时，服务契约填入 `name: 来宾`。`introduce.prepare` 用普通 `execute()` 拼出问候语，`introduce.speak` 调用共享 `speech` 并向外层公开 `spoken`。`offer_help` 等 `introduce` 完成后播报可用服务。`greet.result` 包含 `welcome`、`help`，两条实际播报文本都进入 `spoken_text`。

### 饮品登记与对话追问

- **对话入口**经 `dialogue` 的 `Prompt.text` 触发 `reception`。例如“两杯咖啡”产生 `order_drink`，业务请求为 `{"beverage": "coffee", "quantity": 2}`。对于“我想喝点东西”，Mock 选择 `wait/clarification` 并返回饮品草稿和问题。`reply` 输出“您想喝水还是咖啡？”，`status()` 可读到 `WAITING_INPUT`。用户将后续回答写入同一个 `dialogue`，R2R 自动提供待回答上下文。当前 Mock 仍按这条新文本的关键词识别饮品，因此“水”或“两杯咖啡”能触发后续业务。
- **按钮入口**写 `drink_orders={"data":"water"}`。`drinks.on_event` 直接构造 `{beverage: water}`，由 `request_schema` 补齐 `quantity: 1`。契约接受 `water` 或 `coffee`，数量为 1 至 3 的整数。`tea` 可通过字符串消息校验，但会在服务请求校验阶段被拒绝。输入接纳回执只确认接收，服务成功才发布业务回执。
- 两个入口共用 `drinks`。`normalize` 用普通原语整理字符串，`create_order` 消费其结果和 `${request.quantity}`，调用 `order_backend` 并生成含 `order_id` 的模拟回执。`announce` 等订单登记完成后调用 `speech`。组合结果含 `receipt`、`spoken`。`order_updates` 收到全部成功登记，`spoken_text` 收到业务播报。`order_receipts` 由 `drinks.on_event` 的成功结果发布，只覆盖按钮入口。

### 场地引导

- **对话入口**的“请带我去会议室”让 Mock 选择 `guide_visitor`，传入 `{destination: meeting_room}`。**按钮入口**写 `guide_requests={"data":"reception"}`，由 `guide.on_event` 直接构造 `{destination: reception}`。公共契约只接受这两个目的地。
- `guide.explain` 先调用 `speech`。`escort` 子流程等待说明结束，依次执行 `navigate` 调用共享模拟导航和 `arrived` 播报到达。`escort.result` 将 `destination`、`state` 和 `spoken` 交给 `guide.result`。两次播报进入 `spoken_text`，按钮入口的结果还通过 `guide_receipts` 发布。对话入口的引导完成结果留在对应活动结果中。纯模拟导航返回 `MOCK_ARRIVED`。

### 画面取证与对话回答

- 外部向 `dialogue` 写“看看画面”。Mock 首次决策返回 `observe(scene)`。R2R 从授权列表定位 `camera_snapshot`，获取最新有效帧及时间、坐标系和文件引用，再发起本轮仲裁的后续模型调用。模型适配器可把受控目录内的有效证据转成图像输入。
- Mock 收到证据后返回 `wait/no_change` 和回答，流式文本写入 `reply`。附带的 `evidence_id` 将回答和这次取证关联。`wait/no_change` 结束本轮仲裁，回答由外部对话客户端从 `reply` 读取。Mock 的回答用于演示证据链，真实画面语义由接入的视觉模型处理。

## 外部接口与格式

应用只需 HTTP 地址、应用 token 和端口契约，不管理会话 socket，也不维护仲裁内部状态。`autostart_client` 让网关启动时自动建立主动接待会话。

| 端口 | 方向／类型 | 用途 |
| --- | --- | --- |
| `dialogue` | 输入，`r2r_msgs/msg/Prompt` | `{"text":"两杯咖啡"}`，亦可附标准图像提示 |
| `drink_orders` | 输入，`std_msgs/msg/String` | `{"data":"water"}`，直接点单 |
| `guide_requests` | 输入，`std_msgs/msg/String` | `{"data":"meeting_room"}`，直接引导 |
| `camera_control` | 输入，`std_msgs/msg/Bool` | `{"data":true}`，切换模拟画面 |
| `reply` | 输出，`r2r_msgs/msg/Json` | 仲裁文本的 delta、commit、revoke 与交互输出 |
| `spoken_text` | 输出 Stream，`std_msgs/msg/String` | 普通流程／服务产生的播报文本 |
| `order_updates` | 输出 Stream，`r2r_msgs/msg/Json` | 所有点单路径共用的标准订单结果流 |
| `order_receipts` | 输出，`r2r_msgs/msg/Json` | 外部事件触发点单的组合服务回执 |
| `guide_receipts` | 输出，`r2r_msgs/msg/Json` | 外部事件触发引导的组合服务回执 |
| `camera_state` | 输出，`r2r_msgs/msg/Json` | 模拟相机控制回执 |
| `camera_frames` | 输出 Stream，`sensor_msgs/msg/CompressedImage` | 带时间戳和坐标系的最新相机帧 |

客户端的基础调用如下：

```python
client.ports()                                      # 查询实际可访问端口
client.status()                                     # 非阻塞状态快照
client.write('dialogue', {'text': '两杯咖啡'},
             type='r2r_msgs/msg/Prompt', message_id='speech-001')
client.write('drink_orders', {'data': 'water'},
             type='std_msgs/msg/String', message_id='button-001')
page = client.read('order_updates', after=0)          # 带游标、有界缓存
client.poll(after=0)                                 # 查询输入／状态／输出事件
client.events(after=0)                               # 独立使用的 SSE 迭代器
client.cancel()                                     # 请求取消当前会话
```

`read()` 返回 `messages/next_cursor/truncated`，`poll()` 和 SSE 事件中的 `port.data` 携带同一消息封套。普通标准消息保留其字段。`reply` 与普通 `order_updates` Stream 走标准 Json 消息，正文位于 `message.data.json` 字符串中，由示例 `reply_data()` 解码。事件组合服务回执的 `message.data` 是已结构化的服务结果，示例客户端同时处理这两种现有输出形式。

模型的 `text.delta` 可用于预合成，收到同一输出的 `text.commit` 后再播放；`text.revoke` 撤销尚未提交的文本。外部 TTS 播放状态通过 `client.receipt(output_id, status)` 回传。业务 `spoken_text` 已是执行流程确认发出的文本，与模型草稿分别处理。

状态查询包括 `STARTING`、`IDLE`、`THINKING`、`OBSERVING`、`RUNNING`、`WAITING_INPUT`、`STOPPING` 及结束／故障状态，字段还包含 `terminal`、`generation` 和 `error`。接入方读取实际状态，不根据文本自行推断动作成功。`UNKNOWN` 表示命令结果不确定，应查询状态与业务记录，不自动换 ID 重复执行。游标过旧时处理 `truncated/gap`，有界流不是持久业务账本。

## 相机取证与模型替换

`camera_frames` 是任务普通端口使用的图像流。相机同时发布带会话隔离的相机 topic，供内置 `monitor` 和 `R2R.Perception.CameraObservation` 独立订阅，读取画面不会抢占普通消费者。

当模型返回 `observe(scene)` 时，运行时只调用任务授权的 `camera_snapshot`，把最新有效帧固定到私有 `image_root` 中，并附采样 ID、时间戳、坐标系和摘要后重新调用模型。两次取证之间如果没有新采样，可能引用相同的采样 ID。证据使用独立文件，按保留时间、数量和容量约束管理；没有取证请求时不逐帧落盘。

接入真实 LLM／VLM 时修改 `arbitrators.reception.params.model` 中的 endpoint、model、api_key_env 和预算，在 Worker 环境提供对应凭据。保留 `stream: true` 获得模型公开文本流。相机证据和模型读取配置必须使用同一受控绝对根目录；启动器自动将其设置为独立运行目录的 `frames` 子目录。需要图像判断时使用支持图像输入的模型，并把 `monitor()` 的模拟标记识别替换成实际视觉判断。

模型决定只引用任务授权的意图与证据来源，实际业务由服务执行。真实导航和执行器还应接入部署侧设备权限、停止反馈和安全策略，替换 Mock 后再进行现场集成测试。

## 性能与生命周期

相机默认 5 fps，PNG 数据预生成，采集线程通过 `Event.wait()` 限频并支持退出；首帧检查使用有界等待并响应取消。相机数据源使用 `delivery: latest`，图像订阅仅保留最新帧，模型由稳定到访／外部对话触发。模型取证才写文件，接待服务保持热实例；按钮直接调用服务，不额外唤醒模型。

本例只增加示例、文档、测试和 Studio 示例资源，不改变非调试任务的执行热路径。相机的普通端口与 pub/sub 双出口用于同时展示两种现有接入方式；图像分辨率和频率在真实部署中按业务与带宽调整。

## Studio 与验证

在 Studio 示例列表选择“综合迎宾 · 仲裁、服务与数据流”，可查看具名仲裁器、服务、公共 Schema、数据源和嵌套流程。修改完整任务后，可以用已有脚手架保留全部结构生成新任务：

```bash
build/bin/r2r_cli new task --from examples/comprehensive_reception/tasks.yaml --id my_reception
```

本地单元测试和真实调度测试：

```bash
python3 examples/comprehensive_reception/tests/test_primitives.py
R2R_TEST_BUILD="$PWD/build" R2R_TEST_PYTHON_HOME=/usr/local \
  python3 examples/comprehensive_reception/tests/test_e2e.py
```

端到端测试使用真实 Daemon、12 个 Worker、HTTP 网关与本地模型协议 Mock，覆盖主动监测、共享相机流、普通启动流程、嵌套子流程、默认值、输入去重、对话和按钮共用实例、图像取证、异步文本、追问续接、非法请求隔离、恢复和取消。报告写入 `build/test-results/comprehensive-reception/`，包括完整会话报告、模型上下文、Daemon 日志和结果摘要。
