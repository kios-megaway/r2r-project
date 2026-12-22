# 端口数据类型（0.6.0）

声明数据接口时，要为 Stream 和 RPC 的每个 `inputs`、`outputs` 端口指定 ROS 2 消息类型。提交任务时，运行时据此检查连线两端的类型。运行中，写入端按声明编码和校验，读取端再还原为消息对象。接入 ROS 2 时，可按类型转发线上采用的 CDR 字节。见[ROS 2 桥接](ros2-bridge.md)和[数据类型设计](../../design/data-types.md)。

## 1. 声明端口类型

```python
@r2r.primitive(name="R2R.Vision.Detect", cost=0.5, version="0.1.0", author="R2R Team", spec={
    "summary": "目标检测",
    "args": [{"name": "threshold", "type": "float", "default": 0.5}],
    "inputs":  [{"name": "image", "type": "sensor_msgs/msg/Image"}],
    "outputs": [{"name": "detections", "type": "r2r_msgs/msg/Detections2D"},
                {"name": "debug", "type": "r2r_msgs/msg/Bytes", "method": "rpc"}],
    "waits": [], "emits": []})
```

- `type` 写全名 `pkg/msg/Name`，也可简写成 `pkg/Name`。
- 传递通用载荷的端口，显式声明为 `r2r_msgs/msg/Bytes`（任意字节）或 `r2r_msgs/msg/Json`（任意 JSON）。
- `args` 里的 `type`（`string`/`int`/`float`…）是参数类型，和端口类型无关，写法不变。
- 旧短名会告警，然后映射成全名：`bytes`→`r2r_msgs/msg/Bytes`，`JSON`/`json`/`Custom`/`any`/`object`→`r2r_msgs/msg/Json`，`string`/`text`→`std_msgs/msg/String`，`Image`→`sensor_msgs/msg/Image`，`PointCloud`→`sensor_msgs/msg/PointCloud2`，`JointState`、`CameraInfo`、`Pose`、`Detections2D` 同理。新代码请直接写全名。

`r2r new primitive --output frames:sensor_msgs/msg/Image` 生成的骨架已经带上 `type`。不写类型时默认填 `r2r_msgs/msg/Bytes`。

## 2. 有哪些类型

| 来源 | 内容 |
|---|---|
| 内置 ROS2 类型（取自 Jazzy） | `std_msgs` `geometry_msgs` `sensor_msgs` `nav_msgs` `trajectory_msgs` `visualization_msgs` `diagnostic_msgs` `shape_msgs` `stereo_msgs` `builtin_interfaces` `action_msgs` `actionlib_msgs` `unique_identifier_msgs`，共 13 个包、131 个类型 |
| `r2r_msgs`（R2R 扩展） | `Bytes` `Json` `Tensor` `BlobRef` `ShmRef` `ActionChunk` `Audio` `Prompt` `Detection2D` `Detections2D` `TaskSignal` `TaskStatus` |
| 工程自定义 | `<工程>/msgs/<pkg>/msg/*.msg`，见 §5 |

查看类型用 `r2r_cli msg`：

```bash
r2r_cli msg list sensor_msgs          # 列出类型
r2r_cli msg show r2r_msgs/msg/Tensor  # 字段、注解、来源文件
r2r_cli msg hash sensor_msgs/Image    # RIHS01 哈希（与 ROS2 Jazzy 一致）
r2r_cli msg check msgs/               # 校验自定义 .msg（语法、未解析引用、与内置冲突）
```

## 3. 在原语里读写

```python
from r2r.msg import sensor_msgs, r2r_msgs, get_type

# 写：消息对象或 dict，按端口类型校验，不符抛 PortTypeError（该步骤 FAILED，错误归到生产者）
out = self.get_output_stream("image")
img = sensor_msgs.Image(height=480, width=640, encoding="rgb8", step=1920, data=buf)
img.header.frame_id = "cam_front"
out.write(img)
out.write({"height": 480, "width": 640, "encoding": "rgb8", "step": 1920, "data": buf})  # dict 也行

# 读：返回消息对象；超时返回 None
inp = self.get_input_stream("image")
msg = inp.read(timeout_ms=200)
if msg is not None:
    print(msg.width, msg.header.frame_id, len(msg.data))
```

| 方法 | 返回 |
|---|---|
| `read(timeout_ms)` | 带类型的帧 → 消息对象；旧格式裸字节 → `bytes`（旧原语行为不变） |
| `read_msg(timeout_ms)` | 总是返回端口类型的消息对象，旧格式的 JSON / 文本也会按端口类型解析 |
| `read_raw(timeout_ms)` | 线上原始字节（含 R2RM 帧头），不解码；配合 `r2r.msg.frame.parse()` 使用 |

- **消息类：** 用 `r2r.msg.<pkg>.<Name>` 取，或者 `get_type("pkg/msg/Name")`。字段即属性，没给的字段取默认值。`msg.to_dict()` 和 `Type.from_dict(d)` 可以与 dict 互转。
- **`uint8[]` 字段：** 用 `bytes`/`bytearray` 赋值，读出来也是 `bytes`。
- **兼容旧原语：** `write(bytes)` / `write(str)` 仍按旧格式原样发送，但会按端口类型校验。比如 `std_msgs/msg/String` 端口必须是 UTF-8，`r2r_msgs/msg/Json` 端口必须是合法 JSON，结构化端口必须能按该类型解析。

`r2r_msgs/msg/Json` 端口写入普通 `dict` 或 `list` 时使用兼容的 JSON 文本格式，`read()` 返回 `bytes`，需显式解析：

```python
import json

payload = self.get_input_stream("events").read(timeout_ms=200)
if payload is not None:
    event = json.loads(payload)
    print(event["id"])
```

需要 R2RM 类型帧时，构造消息对象（如 `r2r_msgs.Json(json=json.dumps(event))`）再写入，读取后从其 `json` 字段解析业务内容。

### 自由 pub/sub

```python
self.publish("robot/cmd_vel", geometry_msgs.Twist(linear=geometry_msgs.Vector3(x=0.2)))
self.subscribe("robot/cmd_vel", on_twist, type="geometry_msgs/msg/Twist")  # 类型不符的消息被丢弃并计数
```

### rpc / blob 端口

```python
self.add_return_blob(geometry_msgs.Pose(), port="pose")   # 生产者：消息对象按端口类型成帧
pose = self.get_blob_msg(port="pose")                     # 消费者：直接拿消息对象
raw = self.get_blob_data(port="pose")                     # 或者拿原始字节
```

### 编码：CDR（默认）或 JSON

端口加 `"encoding": "json"` 后，线上发送 JSON 帧，方便调试、人工注入或接 LLM。读取端两种编码都能解，原语代码不用改。

## 4. 检查发生在哪里

| 阶段 | 检查 | 失败时 |
|---|---|---|
| 加载原语声明 | `type` 必须为非空白字符串 | `CapabilityClient.describe()` 返回 `INVALID_PRIMITIVE_SPEC`，在线计划校验报告 `invalid-primitive-spec` |
| 校验任务计划 | 必需输入漏接 `missing-required-input` | 拒绝执行，定位到步骤及输入端口 |
| 校验任务连线 | 类型不在注册表 `unknown-port-type`、连线两端类型不同 `port-type-mismatch` | `strict` 下拒绝执行，返回原因 |
| 写入（Worker） | 字段缺失或类型错误、整数越界、定长数组长度不对、`@r2r.range/enum/shape` 违例 | 抛 `PortTypeError`，步骤 FAILED |
| 读取（Worker） | 只核对帧头里的类型名和哈希，不全量解码 | strict：丢弃，计入 `inp.rejected`；warn：照常交付并告警 |

连线的类型兼容检查由工程配置 `extensions.type_check: strict | warn | off` 控制，新工程默认 `strict`。声明完整性与必需输入绑定检查在三种模式下均生效。

### 应用协议校验

`r2r_msgs/msg/Bytes` 与 `r2r_msgs/msg/Json` 描述载荷形式。载荷内部的协议标识、图像偏移、同步时间与动作范围由应用定义并验证。连续策略示例中的 `com.example.r2r.action.v1` 是自定义协议，选用内置 `r2r_msgs/msg/ActionChunk` 时按其结构化消息定义实现两端。代码与边界测试见[连续推理参考](../../../r2r/examples/stream_policy/README.md)。

## 5. 自定义消息类型

放到 `<工程>/msgs/<pkg>/msg/<Name>.msg`，与 `primitives/` 同级，daemon 会按约定自动加载。如果放在别处，用 `extensions.msg_dirs` 指定。语法与 ROS2 `.msg` 相同：

```
# msgs/demo_msgs/msg/Pulse.msg
std_msgs/Header header
uint32 seq
float64 value        # @r2r.unit V  @r2r.range [0, 5]
uint8 mode           # @r2r.enum [0, 1, 2]
```

写完先跑 `r2r_cli msg check msgs/`。端口直接引用 `demo_msgs/msg/Pulse` 即可。同一个类型名在两处定义且结构不同时，加载会报冲突。

## 6. R2R 扩展注解

写在字段行尾的注释里。ROS 工具会忽略这些注解，它们也不计入类型哈希，所以不影响与 ROS 的类型身份。

| 注解 | 作用 |
|---|---|
| `@r2r.unit m/s` | 只作描述（进入能力目录 / LLM grounding） |
| `@r2r.range [lo, hi]` | 数值范围，写入端校验；数组按元素校验 |
| `@r2r.enum [a, b, c]` | 取值必须在列表内 |
| `@r2r.shape robot.joints` | 字符串数组必须与本机 manifest `robot.joints` 逐个一致；数值数组长度必须等于关节数（空数组不检查）。本机没声明 joints 时不检查 |
| `@r2r.blob` | 只用于 `uint8[]` 字段：超过阈值时数据走旁路，见 §7 |

```yaml
# manifest.yaml
robot: { vendor: "Unitree", product: "G1", name: "g1-a",
         joints: ["left_hip_pitch", "left_knee", "right_hip_pitch", "right_knee"] }
```

`r2r_msgs/msg/ActionChunk.joint_names` 带有 `@r2r.shape robot.joints`。VLA 输出的关节顺序和机器人对不上时，写入端会直接报错。

## 7. 大字段：`@r2r.blob`

`r2r_msgs/msg/Tensor.data`、`r2r_msgs/msg/Audio.data` 和自定义类型里带 `@r2r.blob` 的 `uint8[]` 字段，超过阈值（默认 1 MiB）时：

- 数据留在生产端 Worker 进程里，帧里只带一张引用表（字段路径、大小、sha256、地址）。一个 20 MB 的 Tensor，帧只有约 200 字节。
- 读取端 `read()` 会按地址把数据拉回来、校验 sha256、填回字段，原语拿到的是完整消息。`read_raw()` 不拉数据，引用在 `frame.parse(raw).blobrefs` 里。
- 同节点和跨节点都能用。跨节点时数据走 Zenoh，和流用同一把会话密钥加密。

需要注意：

- 数据活在生产端 Worker 里。Worker 退出，或数据超过保留时间（默认 120 s）、缓存上限（默认 512 MB）被淘汰后，还没读的帧再去拉会报 `BlobFetchError`。
- rpc 端口本身已经走 blob 通道，不再做旁路。
- 拉取耗时取决于链路带宽。实测 Wi-Fi 约 8 Mbit/s 时，一个 4 MB 的字段要约 4 s。

## 8. 相关配置

```yaml
extensions:
  type_check: strict          # strict | warn | off
  msg_dirs: ["../msgs"]       # 自定义 .msg 根目录；缺省 <配置目录>/../msgs
  shm_capacity_mb: 16         # 同节点 SHM 流的环容量，缺省 4 MiB，单帧大小应在该容量内
  blob_threshold_kb: 1024     # @r2r.blob 旁路阈值；0 = 关闭
```

工程配置在每次加载工程时生效，运行中的 Daemon 可通过 `r2r_cli project load` 或 `project reload` 应用配置。

**SHM 单帧上限：** 同节点 1 对 1 的流会自动走共享内存环。帧超过环容量时，`write()` 抛 `StreamFrameTooLarge`，不会静默丢掉。1080p 的 rgb8 原图约 6.2 MB，需要设 `shm_capacity_mb: 16`。跨节点（Zenoh）按接收队列容量限制帧大小。也可以把大字段换成带 `@r2r.blob` 的类型。

## 9. 常见问题

| 现象 | 原因 / 处理 |
|---|---|
| 原语声明报 `inputs[n].type` 或 `outputs[n].type` | 补上消息类型全名。通用字节端口可声明 `r2r_msgs/msg/Bytes` |
| 计划报 `missing-required-input` | 将指定端口连到上游输出或公开输入数据源。可选输入在原语 spec 中声明 `required: false` |
| `unknown-port-type` | 类型名拼错，或者自定义 `.msg` 没放进 `msgs/<pkg>/msg/`。用 `r2r_cli msg list` 确认 |
| `port-type-mismatch` | 上下游端口类型不同。改成同一类型，或在中间加一个转换原语 |
| 步骤 FAILED，`PortTypeError` | 写入的数据不符合端口类型，错误信息里有字段路径 |
| 读端收不到、`inp.rejected` 在涨 | 对端发的是另一种类型的帧（strict 下丢弃） |
| `StreamFrameTooLarge` | 同节点 SHM 帧过大，见 §8 |
| `BlobFetchError` | 生产端 Worker 已退出，或数据已过期，见 §7 |
| 无 locale 环境里中文 `print` 报 `UnicodeEncodeError` | 已在 0.6.0 / 0.5.1 r6 修复；旧包请升级 |
