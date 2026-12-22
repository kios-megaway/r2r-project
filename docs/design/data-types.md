# 设计方案：数据类型约束与 ROS2 兼容（0.6.0）

> 状态：**已拍板，实施中**
> 日期：2026-10-11
> 决策：ROS 发行版 Humble/Jazzy 都兼容；所有端口**强制声明**类型，可像 ROS 一样自定义 `.msg`；现有 JSON 编码**保留**。

---

## 1. 现状（已核实）

| 问题 | 位置 |
|---|---|
| `PortSpec.type` 是自由字符串，plan 校验不比对生产/消费两端类型 | `r2r_core/src/collab/plan_validator.cpp` 只查端口存在、arg 类型、stream/rpc |
| 端口兼容检查已实现但**无人调用** | `r2r_core/src/collab/type_checker.cpp` |
| `DATA_FORMATS.yaml` 运行时无人解析；`r2r/data_types.py` 是其手抄版，与注册表脱节 | 仓库根 / `python_runtime/r2r/` |
| `python_sdk/r2r/type_checker.py` 只有测试引用 | |
| 唯一运行时校验：`write()` 时 `from_dict` 能否解析 JSON，未知类型放行 | `python_runtime/r2r_worker_stream.py` `WorkerOutputStream.write` |
| stream / SHM / pub/sub 线上是裸字节，不带类型标记；只有 Blob 带 `mime_type`/`shape` | |
| 代码里没有任何 ROS 相关实现 | |

## 2. 总体决策

1. **类型语言 = ROS2 `.msg` IDL**。类型名用 ROS 全名 `pkg/msg/Name`（如 `sensor_msgs/msg/Image`）。
2. **默认线格式 = CDR**（XCDR1，小端，4 字节封装头 `00 01 00 00`），与 ROS2 线上字节一致；**JSON 编码保留**作为第二编码（调试 / LLM / 旧原语）。
3. **类型身份 = RIHS01 类型哈希**（REP-2011，Iron/Jazzy 及以后）。Humble 没有类型哈希，兼容规则见 §5。
4. **R2R 扩展也写成标准 `.msg` 包**（`r2r_msgs`），额外语义放在 `# @r2r.*` 注释注解里，ROS 侧可原样编译。
5. **不依赖 ROS 运行时**：C++ 与 Python（3.8，Worker 约束）各自实现 `.msg` 解析、RIHS01 哈希与动态 CDR 编解码。

## 3. 类型注册表

### 3.1 来源与搜索路径

```
<安装目录>/msgs/<pkg>/msg/*.msg      内置：ROS Jazzy common_interfaces + rcl_interfaces 子集 + r2r_msgs
<工程>/msgs/<pkg>/msg/*.msg          工程自定义（与 ROS 包布局一致）
<原语包>/msg/*.msg                   原语包自带（包名 = 原语包 msg_package 或目录名）
R2R_MSG_PATH                         额外路径，冒号分隔
```

内置包：`builtin_interfaces std_msgs geometry_msgs sensor_msgs nav_msgs trajectory_msgs shape_msgs stereo_msgs diagnostic_msgs visualization_msgs actionlib_msgs action_msgs unique_identifier_msgs` + `r2r_msgs`。

同名类型在不同来源定义不同 → **加载即报错**（不按顺序覆盖），避免两台节点对同一个名字理解不同。

### 3.2 `.msg` 语法支持范围

与 rosidl_adapter 一致：基本类型 `bool byte char int8..uint64 float32 float64 string wstring`、`string<=N`、定长数组 `T[N]`、有界序列 `T[<=N]`、无界序列 `T[]`、嵌套类型（同包可省包名）、`Header` → `std_msgs/Header`、常量 `TYPE NAME=VALUE`、默认值 `TYPE name VALUE`。

### 3.3 RIHS01 哈希

按 `rosidl_generator_type_description` 的算法：生成 TypeDescription（字段 `type_id/capacity/string_capacity/nested_type_name`，去掉 default_value），引用类型按名排序，`json.dumps(separators=(', ', ': '))` 后 sha256。
**验收**：对全部 168 个内置 Jazzy 消息，哈希与官方 rosidl 输出逐字节一致（参考值由官方 rosidl 生成，`std_msgs/msg/String = RIHS01_df668c74…6b1a18`）。

## 4. 线格式

### 4.1 为什么类型标记内嵌而不用 Zenoh attachment

数据走四条路径：Zenoh stream、SHM 环形缓冲（同节点旁路）、pub/sub、Blob。SHM 和 Blob 路径不经过 Zenoh put，attachment 会丢。所以类型标记做成**每条消息的前缀头**，四条路径一致；bridge 剥掉头部即得到标准 CDR。

### 4.2 R2R 消息帧（R2RM）

```
offset  size  字段
0       4     magic "R2RM"
4       1     version = 1
5       1     encoding: 1=CDR  2=JSON  3=RAW
6       2     flags（bit0: 有 seq/stamp）
8       32    type_hash（RIHS01 的 32 字节；Humble 兼容类型/RAW 为全 0）
40      2     type_name 长度 L
42      L     type_name（UTF-8，如 sensor_msgs/msg/Image）
42+L    pad   对齐到 8
...     16    [flags.bit0] seq(u64 LE) + stamp_ns(i64 LE)
...           payload（CDR 时含 4 字节封装头，从这里开始就是 ROS2 线上字节）
```

无 R2RM magic 的数据视为**旧格式裸字节**（兼容旧原语、外部发布者）。

### 4.3 编码

| encoding | 用途 | payload |
|---|---|---|
| CDR | 默认；ROS 互通；大数组（`uint8[]` 走 memoryview，零拷贝） | XCDR1 LE |
| JSON | 调试、LLM、旧原语、人工注入 | 字段名→值的对象；`uint8[]` 用 base64 字符串 |
| RAW | `r2r_msgs/msg/Bytes` 端口 | 原样字节 |

同一类型两种编码可互转（`decode` 后 `encode`），读取端统一得到消息对象，不需要关心对端用哪种。

## 5. 约束规则

### 5.1 声明

- 所有 `inputs/outputs`（stream 与 rpc 端口）**必须声明** `type`。不想要结构约束的端口显式写 `r2r_msgs/msg/Bytes` 或 `r2r_msgs/msg/Json`。
- 旧名别名（告警后映射）：`bytes`→`r2r_msgs/msg/Bytes`，`string`/`text`→`std_msgs/msg/String`，`JSON`/`json`/`object`/`Custom`/`any`→`r2r_msgs/msg/Json`，`Image`→`sensor_msgs/msg/Image`，`PointCloud`→`sensor_msgs/msg/PointCloud2`，`CameraInfo`→`sensor_msgs/msg/CameraInfo`，`JointState`→`sensor_msgs/msg/JointState`，`Pose`→`geometry_msgs/msg/Pose`，`Detections2D`→`r2r_msgs/msg/Detections2D`。
- 可在 type 后附 Humble 兼容标记：`sensor_msgs/msg/Image@humble`（只比类型名，不比哈希）——一般不需要，见 5.3。

### 5.2 三层检查

| 层 | 检查 | 失败行为 |
|---|---|---|
| lint / 加载原语 | 端口未声明 type；类型在注册表中不存在 | strict：error；warn：警告 |
| plan 编译期（plan_validator） | 连线两端类型名一致且哈希一致；`r2r_msgs/msg/Json`/`Bytes` 只能接同类 | strict：拒绝 plan |
| 写入端（Worker） | 对象按声明类型编码；类型不符、字段缺失/越界、`@r2r.range` 违例直接抛错，归因生产者 | 步骤 FAILED |
| 读取端（Worker） | 只核对帧头 type_name + hash，**不全量解码** | strict：丢弃并告警计数；warn：交付 + 告警 |

模式配置：`extensions.type_check: strict | warn | off`，0.6.0 默认 **strict**（新工程），`r2r project` 升级旧工程时写入 `warn`。

### 5.3 Humble 兼容

- 内置定义取 Jazzy。Humble 与 Jazzy 之间 common_interfaces 的 `.msg` 结构在常用类型上一致；结构不同的类型以 Jazzy 为准。
- 帧头 type_hash 全 0 = "未提供哈希"，读取端退化为**只比类型名**。bridge 对接 Humble 时发全 0。
- 两端都有哈希且不同 → 判为结构不兼容（strict 拒收）。

## 6. R2R 扩展：`r2r_msgs`

### 6.1 新类型

| 类型 | 说明 |
|---|---|
| `Bytes` | `uint8[] data`，透传 |
| `Json` | `string json`，结构不受约束的 JSON |
| `Tensor` | `string dtype`、`uint32[] shape`、`uint32[] strides`、`uint8[] data`；VLA/推理用（ROS 无标准张量） |
| `BlobRef` | 大载荷引用：`string uri, uint64 size, string sha256, string mime_type`；按需走 `__blob_request__` 拉取 |
| `ShmRef` | 同节点共享内存引用：`string name, uint64 offset, uint64 size` |
| `ActionChunk` | `std_msgs/Header header, string[] joint_names, uint32 horizon, float64 dt, float64[] actions`（行主序 horizon×dof） |
| `Audio` | `std_msgs/Header header, uint32 sample_rate, uint8 channels, string format, uint8[] data` |
| `Prompt` | `string text, sensor_msgs/Image[] images, string[] image_urls` |
| `Detection2D` / `Detections2D` | 承接现有 `r2r.types.Detections2D` |
| `TaskSignal` | signal 载荷：`string session_id, string step_id, string signal, string json` |
| `TaskStatus` | `string session_id, string step_id, uint8 state, string message, builtin_interfaces/Time stamp` |

### 6.2 注释注解

写在字段行尾或上一行注释里，ROS 编译器忽略：

```
float64 linear_speed   # @r2r.unit m/s  @r2r.range [0, 2.0]
uint8 mode             # @r2r.enum [0, 1, 2]
uint8[] data           # @r2r.blob   大于阈值时自动转 BlobRef 传输，读取端按需拉取
float64[] position     # @r2r.shape robot.joints   长度必须等于本机型关节数
```

- `unit` 仅描述（进 catalog / LLM grounding）；`range`/`enum`/`shape` 在 strict 模式下**写入端**校验。
- `@r2r.shape robot.joints` 结合 manifest `robot{vendor,product}` 与机型描述的关节表。
- 注解**不进 RIHS01 哈希**（哈希只看结构），因此不影响与 ROS 的类型身份。

### 6.3 R2R 特性约定

- `frame_id` 多机器人命名空间：`<robot.name>/<frame>`（如 `g1-a/base_link`），bridge 出 ROS 时可配置剥离。
- `header.stamp` 视为集群同步时钟（ntp_sync 对齐后）。
- 端口 QoS（spec 里 `qos: {reliability, depth, rate_hz}`）与 ROS QoS 对应；`rate_hz` 是 R2R 扩展，供调度/监控参考。

## 7. 原语 API

```python
from r2r.msg import sensor_msgs, r2r_msgs

@r2r.primitive(
    outputs=[{"name": "rgb", "type": "sensor_msgs/msg/Image"}],
    inputs=[{"name": "cmd", "type": "geometry_msgs/msg/Twist"}],
    version="0.1.0", author="R2R Team")
class Cam(R2RPrimitiveBase):
    def execute(self, ...):
        out = self.get_output_stream("rgb")
        out.write(sensor_msgs.Image(height=480, width=640, encoding="rgb8", step=1920, data=buf))
        msg = self.get_input_stream("cmd").read()      # -> geometry_msgs.Twist 对象
        raw = self.get_input_stream("cmd").read_raw()  # -> (header, bytes)，需要自己解码时用
```

- `write(obj)`：按端口类型 CDR 编码（端口 `encoding: json` 时用 JSON）。
- `write(dict)`：按端口类型从 dict 构造后编码（兼容旧写法）。
- `write(bytes)`：只有 `r2r_msgs/msg/Bytes` 端口允许；其它端口 strict 下抛错。
- 消息类是由 `.msg` 动态生成的轻量类（`__slots__`），字段默认值与 ROS 一致；`to_dict()/from_dict()` 用于 JSON 与 LLM。

自定义类型：工程 `msgs/my_pkg/msg/Foo.msg`，原语里 `type: "my_pkg/msg/Foo"`，`from r2r.msg import my_pkg`。CLI：`r2r msg list | show <type> | hash <type> | check <dir>`。

## 8. 与 ros2_r2r_bridge 的关系（P4，已落地 V0.6.0 `0de0582`，见 `r2r/ros2/README.md`）

- 实现改用 **rclpy**（原设想 rclcpp Generic*）：R2RM 帧解析、CDR、`@r2r.blob` 拉取都在纯 Python 的 `r2r.msg` 里，直接复用；rclpy `publish(bytes)` / `create_subscription(raw=True)` 收发序列化字节，无旁路字段时仍是字节直通。
- Zenoh 侧不用 pip zenoh：`r2r_bridge_zenoh` 目标把 Worker 的 `WorkerZenohBridge` 编成 Python 3.10 扩展模块（`build/bridge/r2r_worker_zenoh*.so`），会话、载荷加密、blob 旁路与 Worker 同一份代码。
- R2R 侧只对接自由 pub/sub（`r2r/pubsub/<topic>`）；DAG 流 topic 带会话号，不做固定映射。
- 启动时按 RIHS01 比较 R2R 注册表与本机 ROS 安装的 `.msg`（Humble 运行时不提供哈希，读 ament share 自算）。Humble 上 128/131 一致；`sensor_msgs/Range`（Jazzy 多 `variance`）被拒；`nav_msgs/Trajectory*` Humble 无。
- `r2r_msgs` ROS 包的 `msg/` 链接到 `r2r/msgs/r2r_msgs/msg`，与运行时同源，CDR 逐字节一致（已对照 rclpy `serialize_message`）。
- **不能直连 rmw_zenoh**：R2R 当前 zenoh-c 0.11.0，rmw_zenoh 基于 Zenoh 1.x，线协议不兼容。直连要等 R2R 升级 Zenoh 1.x。

## 9. 清理与迁移

- 合并为单一注册表：删除 `collab/type_checker.*`、`python_sdk/r2r/type_checker.py`、`python_sdk/r2r/task_config_parser.py`、`python_runtime/r2r/data_types.py`；`r2r.types.*` 旧 dataclass 保留为兼容层（`to_dict` 结果可直接 `write`），标记废弃。
- `DATA_FORMATS.yaml` 中有价值的约束（单位、范围）迁移为 `r2r_msgs` 注解后删除。
- 存量原语：脚本按别名表把 type 改成全名；未声明的端口补 `r2r_msgs/msg/Json`（保守）并在 lint 中列出待细化清单。

## 10. 分期

| 期 | 内容 | 验收 |
|---|---|---|
| P1 | `.msg` 解析、RIHS01、内置包、Py3.8 动态 CDR/JSON 编解码、C++ 注册表 + plan_validator 类型比对 + lint 强制声明、`r2r msg` CLI | 168 个内置类型哈希与官方一致；CDR 与 rosbags（参考实现）互解一致；类型不匹配的 plan 被拒 |
| P2 | R2RM 帧、写入端编码/读取端核对、strict/warn/off、pub/sub 带类型 | 声明 Image 的端口写错结构 → 生产者 FAILED；读取端拒收错类型帧；旧裸字节仍可读 |
| P3 | `r2r_msgs` 扩展类型、注解校验、BlobRef/ShmRef 自动转换、存量原语迁移、旧类型系统删除 | range/shape 违例被拦；大 `uint8[]` 自动走 blob |
| P4 | ros2_r2r_bridge（独立包） | `ros2 topic pub` Twist → R2R 原语收到；R2R 发 Image → rviz 显示；Humble 与 Jazzy 各测一遍 |

## 11. 实施状态（2026-10-11，V0.6.0 `ae17242..8a3be50`，已 push；daemon 关停修复已回移 V0.5.0 `0c946cb`）

P1、P2、P3 主体已落地：

| 项 | 位置 | 验证 |
|---|---|---|
| 内置 .msg（Jazzy 13 包 131 个 + `r2r_msgs` 12 个） | `r2r/msgs/` | `r2r_cli msg check` 0 错误 |
| Python 解析 / RIHS01 / CDR / JSON / 动态消息类 | `python_runtime/r2r/msg/{idl,registry,codec}.py` | 168 个哈希与官方 rosidl 一致；131 类型 655 随机用例与 rosbags 逐字节一致；Py3.8 通过 |
| R2RM 帧 + 端口编解码；流 / 自由 pub/sub（`type=`）/ rpc-blob（`get_blob_msg`）三条路径 | `r2r/msg/{frame,port}.py`，`r2r_worker_stream.py` | `tests/test_msg_types.py` 26 项 |
| C++ 注册表 + 哈希（`reset()` 支持换工程） | `core/msg_types.{hpp,cpp}` | `test_msg_types` 165 断言 |
| plan 校验 `port-type-undeclared / unknown-port-type / port-type-mismatch`；`execute_task` 提交即拒类型错误 | `plan_validator.cpp`、`daemon_server.cpp` | `test_plan_validator`；E2E mismatch |
| `extensions.type_check` / `msg_dirs`、manifest `robot.joints`；每次工程加载、worker 池 init 前导出 `R2R_TYPE_CHECK` / `R2R_MSG_PATH` / `R2R_ROBOT_JOINTS` | `config_loader.hpp`、`manifest_parser.cpp`、`daemon_main.cpp` `apply_type_env` | E2E `[Types]` 日志 |
| 注解：`@r2r.range` / `@r2r.enum` / `@r2r.shape robot.joints` 写入端校验 | `codec.py` | E2E custom_range / shape_* |
| `r2r_cli msg list/show/hash/check`；lint 检查全名端口类型 | `cli_msg.cpp`、`cli_lint.cpp` | 手工 |
| 删除 `collab/type_checker`、`python_sdk` type_checker/task_config_parser；`r2r.types` / `data_types.py` / `DATA_FORMATS.yaml` 标废弃保留 | | ctest 32/32 |
| Worker 无 locale 时 UTF-8（`PYTHONIOENCODING` + `Py_PreInitialize(utf8_mode)`） | `python_process_pool.cpp`、`worker_run_loop.cpp` | 无 locale 下 E2E 12/12 |
| E2E 12 用例 | `tests/msg_types_e2e/run.sh` | 本机、无 locale、全新 20.04 容器（包）均过 |
| stream 模式 E2E 7 用例：SHM 1→1、Zenoh 扇出 1→2、1080p 经 SHM / Zenoh（逐帧 sha256 + 实测 `transport_of`）、`encoding: json` 端口、`read_msg()` 解旧格式、4K 超 SHM 环 | `tests/msg_types_e2e/run.sh` `s_*` | 本机 19/19 |
| `@r2r.blob` 大字段旁路：超 `extensions.blob_threshold_kb`（缺省 1024，0 关闭）的字段留在生产端 Worker 缓存（queryable `r2r/wblob/<node>/<pid>/<n>`，FIFO + TTL：`R2R_BLOB_CACHE_MB` 512 / `R2R_BLOB_TTL_S` 120），帧改 R2RM v2 带引用表（路径/大小/sha256/key）；`read()` 拉回并校验，`read_raw()` 保留引用 | `r2r/msg/{frame,port}.py`、`worker_zenoh_{bridge,module}.cpp` | 单测 8 项；E2E b_shm（20MB 帧 204 字节）/ b_zenoh（扇出）/ b_small（内联） |
| P4 `ros2_r2r_bridge` + `r2r_msgs` ROS 包（Humble 实测） | `r2r/ros2/` | 单测 8 项；E2E 3/3：双向 Twist（错类型丢弃）、4MB Tensor 双向旁路、双向无回环、Range 被拒 |
| daemon 信号处理只置标志（并发 SIGTERM 曾卡死在 WebSocketServer::stop 的 join 上，永不退出占端口） | `daemon_main.cpp` | 3 并发 SIGTERM 修前约 1/8 卡死，修后 20/20 |
| SHM 单帧上限：`extensions.shm_capacity_mb`（缺省 4 MiB 环）经 `R2R_SHM_CAPACITY_MB` 传给 Worker；超限 `write()` 抛 `StreamFrameTooLarge`（此前静默返回 False、步骤仍 COMPLETED） | `config_loader.hpp`、`daemon_main.cpp`、`worker_zenoh_{bridge,module}.cpp`、`r2r_worker_stream.py` | E2E s_shm_huge / s_shm_too_big |

候选包：`r2r/dist/r2r-0.6.0-alpha.types-linux-x86_64-20261011.zip`（sha256 `a485af11…42f2`），20.04 容器构建，HEAD `f12a36e`。

兼容取舍：`write(bytes/str)` / `add_return_blob(bytes)` 仍按旧格式裸发（只按端口类型校验），写消息对象/dict 才成帧；`read()` 对帧返回消息对象、对旧格式返回 bytes。旧原语零改动可跑。

已知边界：
- lint 离线不 import 原语，只能检查源码里写成全名的类型；未声明 / 旧别名由 daemon 侧 `validate_plan` 拦。
- `@r2r.blob` 数据活在生产端 Worker 进程里：Worker 退出或超过 TTL/缓存上限后，未读的帧拉取会报 `BlobFetchError`。rpc-blob 端口本身已带外，不做旁路。bridge 转发给 ROS 前必须先拉回填满（`decode_frame` 默认即如此）。
- `@r2r.shape` 目前只支持 `robot.joints`。
- SHM 环缺省仍是 4 MiB（Docker 缺省 /dev/shm 仅 64 MB，不宜调大缺省）；1080p rgb8 Image 需工程设 `shm_capacity_mb ≥ 16`。Zenoh 路径无此上限。
- 20.04 容器 ctest 的 `cli_operation_scaffold` 因容器缺 pyyaml 失败，与本改动无关。
- bridge 不能直连 rmw_zenoh（zenoh-c 0.11 vs 1.x），经 DDS 接入。
- bridge 已进发布包（`bridge/` cp38–cp312 扩展模块 + `ros2/` 源码）。包 `r2r-0.6.0-alpha.bridge-…20261011.zip`（sha256 `005d0be1…`）实测：本机 Humble、Jazzy 容器、daemon 在 .187 跨机，E2E 均 PASS。扩展模块内联 header-only spdlog，避免与 ROS 已加载的 libspdlog 冲突。
