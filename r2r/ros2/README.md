# ROS2 ↔ R2R 桥接

两个 ROS2 包：

- `r2r_msgs`：R2R 扩展消息（Tensor、BlobRef、ActionChunk、Audio、Detections2D…）的 ROS 接口包。`msg/` 是指向 `r2r/msgs/r2r_msgs/msg` 的符号链接，与 R2R 运行时是同一份定义。
- `ros2_r2r_bridge`：独立 rclpy 进程，提供双向 Topic、Service、Action，以及 ROS 时钟和 TF 查询。普通 Topic 复用 R2R 自由 pub/sub（Zenoh key `r2r/pubsub/<topic>`），请求与受管 Topic 按需启用。

DAG 流（`outputs/inputs` 连线）不经桥：它的 topic 带会话号，每次运行都变。

## 构建

本次集成验证使用 ROS 2 Humble（Ubuntu 22.04、Python 3.10、x86_64），且 R2R 已构建（`r2r/build`）。发布包里已带 `bridge/`（cp38–cp312 各一份扩展模块）和 `ros2/` 源码，只需 colcon 编 ROS 包。

```bash
# 1. R2R 侧：构建桥用的 Zenoh 扩展模块（与 Worker 同一份源码，产物 build/bridge/）
cmake --build build --target r2r_bridge_zenoh

# 2. ROS 侧（不要在带 ROS 环境的 shell 里启动 R2R daemon，PYTHONPATH 会混进 Worker）
source /opt/ros/humble/setup.bash
colcon build --base-paths ros2 --install-base /path/to/ws/install
source /path/to/ws/install/setup.bash
```

扩展模块要求与 rclpy 同一 Python 小版本（Foxy = 3.8，Humble = 3.10，Jazzy = 3.12）。其他 ROS 发行版和架构需运行对应集成用例验证。

## 运行

```bash
export R2R_ROOT=/path/to/r2r          # 开发树或发布包根目录
ros2 run ros2_r2r_bridge bridge --ros-args -p config:=/path/to/bridge.yaml
# 或 ros2 launch ros2_r2r_bridge bridge.launch.py config:=/path/to/bridge.yaml
```

配置示例见 [config/bridge.yaml](ros2_r2r_bridge/config/bridge.yaml)：

```yaml
r2r:
  connect: [tcp/127.0.0.1:7447]   # R2R daemon 的 Zenoh 端点
  key_file: ""                    # 集群开了 security.encrypt 时填 daemon 的密钥文件
  type_check: strict
mappings:
  - { ros: /cmd_vel, r2r: robot/cmd_vel, type: geometry_msgs/msg/Twist, direction: ros_to_r2r }
  - { ros: /camera/image_raw, r2r: robot/camera, type: sensor_msgs/msg/Image, direction: r2r_to_ros, qos: sensor_data }
```

`direction`：`ros_to_r2r` | `r2r_to_ros` | `both`（双向时自动抑制回环）。

## 行为

- **字节直通**：R2R 的 CDR 帧剥掉 R2RM 头就是 ROS 线上字节，反之包一层头即可。只有 JSON 帧、旧格式裸数据、带 `@r2r.blob` 引用的帧才解码再编码。
- **类型核对**：启动时用 RIHS01 比较每条映射在 R2R 注册表和本机 ROS 安装里的结构，不同就拒绝该映射（如 Jazzy 的 `sensor_msgs/Range` 比 Foxy/Humble 多一个 `variance`）。运行时按帧头类型名 + 哈希核对，错类型帧丢弃并限频告警。
- **`@r2r.blob`**：R2R→ROS 时桥先拉回旁路数据、校验 sha256 再发给 ROS；ROS→R2R 时超阈值字段放进桥自己的旁路，R2R Worker 按需拉取。桥退出后，未读的引用会拉取失败。
- **加密**：Zenoh 侧与 Worker 同一套载荷加密，填 `key_file` 即可。

## 测试

```bash
# 转换逻辑（不需要 ROS）
PYTHONPATH=r2r_core/python_runtime:ros2/ros2_r2r_bridge python3 -m pytest ros2/ros2_r2r_bridge/test

# 端到端：真实 daemon + Worker + 桥 + ROS 探针（同机）
bash ros2/ros2_r2r_bridge/test/e2e/run.sh   # R2R_ROS_WS 指 colcon 工作区，缺省 /tmp/r2r-ros-ws
```

可选环境变量：

```bash
R2R_E2E_PKG=<解压的发布包>                 # daemon 与 bridge 都用包内产物，ROS 工作区从包内 ros2/ 现编
R2R_E2E_ROS=docker:ros:jazzy-ros-base      # ROS 侧放进容器（需 R2R_E2E_PKG）
R2R_E2E_REMOTE=user@host R2R_E2E_REMOTE_PKG=<远端包根> SSHPASS=...   # daemon 放到另一台机器
```

E2E 覆盖：R2R→ROS（含错类型丢弃）、ROS→R2R、4 MB Tensor 双向经 `@r2r.blob` 旁路、双向映射无回环、结构不一致类型被拒。

## C++ 原语

Native SDK 提供与 Python 自由 Topic 对接的接口，不需要在原语中链接 ROS：

```cpp
#include <r2r/primitive.hpp>

r2r::Json execute(r2r::Context& ctx) {
    r2r::TopicOptions options;
    options.queue_max_messages = 4;
    options.queue_max_bytes = 1024 * 1024;
    options.overflow_policy = "latest";
    ctx.subscribe("robot/state", "std_msgs/msg/String", options);
    ctx.publish("robot/cmd_vel", {{"linear", {{"x", 0.2}}}},
                "geometry_msgs/msg/Twist");
    auto state = ctx.receive("robot/state", 1000);
    auto stats = ctx.topic_stats();
    ctx.unsubscribe("robot/state");
    return {{"received", state.has_value()}, {"topics", stats}};
}
R2R_PRIMITIVE(execute)
```

配置中分别把 `robot/cmd_vel` 映射为 `r2r_to_ros`、`robot/state` 映射为 `ros_to_r2r`。订阅类型必须存在于 R2R 消息注册表，自定义类型需同时安装在 ROS 端并加入 R2R 的消息搜索路径。

`publish` 生成带类型名与结构哈希的 R2RM CDR 帧；`receive` 支持 CDR、R2RM JSON、兼容旧格式和带 Blob 引用的帧。未填写的字段按消息定义补默认值；未知字段、范围越界和类型不符会报错。`publish_raw/receive_raw` 传输完整线上帧，不是裸 ROS CDR 的自动包装接口；`receive_raw` 不拉取 Blob，调用者需自行处理引用。

`receive` 的超时以毫秒计：`0` 非阻塞，`-1` 等待直到有消息或任务取消。等待按最长 50ms 的片段检查取消；返回空值时应结合 `ctx.cancelled()` 区分超时与取消。收到 Blob 帧后的旁路拉取另有每帧总计 2 秒的截止时间，不包含在接收等待超时内。最多解析 64 个引用，累计旁路数据不超过 64MiB，并核对大小、摘要和字段边界。Native 当前不自动把发布数据拆成 Blob；大型字节数组转 JSON 会增加内存占用，已有编码器可直接使用 raw 接口。

订阅和发布句柄在当前 step 结束后释放，不随原语实例缓存保留。SDK 不为每个订阅创建用户回调线程；由原语在执行线程主动读取。原语清单的必填契约保持不变，自由 Topic 不属于 DAG `inputs/outputs`，也不会自动出现在 DAG 端口抓包列表中。

## 队列、回环与连接

桥以 Zenoh **client** 显式连接 `r2r.connect` 指定的 Daemon。默认关闭组播与 gossip 发现；在禁用 peer mesh 发现的网络中，不应把桥改回 peer 并期待不同 peer 自动互相转发。`scouting_multicast` 可显式开启，但不能替代明确的连接与集群隔离配置。`ROS_DOMAIN_ID` 仍只作用于 ROS 一侧。

ROS 回调只把已序列化的帧放进有界队列，转换与 Zenoh 发布在专用转发线程执行。R2R 入站也使用消息数和字节数双重限制。每个方向默认最多 256 帧、64MiB，可按映射配置：

```yaml
mappings:
  - ros: /camera/image_raw
    r2r: robot/camera
    type: sensor_msgs/msg/Image
    direction: ros_to_r2r
    qos: sensor_data
    queue:
      max_messages: 4
      max_bytes: 16777216
      overflow_policy: latest  # drop_oldest | drop_newest | latest
```

超出单帧字节预算的帧直接丢弃。`latest` 只保留最新待处理帧，适合视觉和状态遥测；需要逐条处理的业务命令应采用有响应的请求协议，不应依赖会丢帧的 Topic。ROS QoS 和 Zenoh 队列是不同层级：ROS 的 `reliable/transient_local` 不构成跨桥端到端可靠交付或历史缓存承诺。

统计输出包含转换、转发、错误丢弃、排队数量/字节和转发线程存活数；`stats_period_s` 控制周期，设为 0 关闭日志。单帧转换或发送失败不会结束整个转发线程。关闭时先停止准入并唤醒队列，再等待转发线程，最后关闭连接；未转发的缓存会丢弃。桥端 Blob 拉取默认超时 2000ms，可用 `r2r.blob_fetch_timeout_ms` 调整。

同一 ROS 或 R2R 端点只能有一条映射；需要双向时使用 `direction: both`，不要通过两条相反方向映射组合。双向回环保护为线程安全、有界、逐条计数的内容摘要缓存，可处理连续相同消息并在发送失败时撤销标记。不过它不能区分桥自己的回声与外部完全相同的消息，也无法在 TTL 之外或缓存溢出后保证消环。高频大帧、可靠命令和多桥环形拓扑应优先设计成单向、无环的数据流，不应把摘要保护当作消息身份协议。

## 性能验证

应用接口对照分别提供 Python 与 C++ 基线，构建与运行命令见
[通信性能测试](../tests/performance/README.md)。C++ 基线直接比较 R2R SDK 与
`rclcpp` / `rclcpp_action`，覆盖 Topic、不同载荷的 Service、短 Action、反馈和取消，
并分别记录 Cyclone DDS 与 Fast DDS。按同一套测试、载荷、并发窗口与执行器配置比较；
底层字节传输、类型化 SDK 调用和普通 ROS 桥接分别报告。
2026-11-30 的首轮 Topic 优化双端 C++ 基线完成 162 组、43,605 次业务校验，每种配置均运行三轮。
默认类型化 Topic 已采用结构化宿主接口、直接 CDR 编码和接收缓冲借用。1 MiB 完整 RTT
P50 为 2.637 ms，对照 Cyclone DDS 为 2.198 ms、Fast DDS 为 2.851 ms；P95 分别为
4.577 ms、105.074 ms 和 21.862 ms。窗口 4 的完成率分别为 736.4、47.3 和 201.5 次/s。
同构建的 18 组 JSON 接口 A/B 验证中，1 MiB P50 从 26.782 ms 降至 2.637 ms。
该轮小消息和 64 KiB 延迟仍落后于 ROS C++，后续原生 RPC 的协商与性能见下文。
实测汇总、资源占用与适用条件见
[优化后的 C++ 基线](../tests/performance/baselines/2026-11-30-linux-x86_64-cpp-topic-optimized.json)，
优化前的结果保存在 [历史 C++ 基线](../tests/performance/baselines/2026-11-30-linux-x86_64-cpp.json)。
更新 Runtime 并使用新 SDK 重新构建原语后自动启用此路径，原语 API、任务配置与 R2RM/CDR
线上格式保持一致；旧插件继续走 JSON 接口。以上数据来自同机 x86_64 的 String Topic，
跨主机、ARM64、图像数组和实际任务图需分别测试。

`tests/performance/benchmark_ros_topic_bridge.py --baseline-ref 14c5434` 可复现转换与队列交接微基准。一次同机 9 轮测量结果如下，数字仅用于观察实现开销，不代表 ROS 网络吞吐承诺：

| 操作 | 修改前 | 当前 |
| --- | ---: | ---: |
| Twist ROS→R2R | 1.45µs | 1.57µs |
| Twist R2R→ROS | 4.03µs | 4.36µs |
| 1MiB Image ROS→R2R | 24.17µs | 26.36µs |
| 1MiB Image R2R→ROS | 29.55µs | 28.98µs |
| Twist 回环缓存 mark + check | 1.22µs | 1.92µs |
| 1MiB 回环缓存 mark + check | 2.01ms | 2.05ms |

队列线程交接中位数约 9µs，P95 约 27µs。CDR 快路径不做消息反序列化，但仍有内存复制；双向模式的全内容摘要是额外线性成本，图像建议单向映射。JSON 转码、Blob 拉取、Native Json 字节数组转换与 DDS/Zenoh 网络开销不包含在快路径数字中。

普通任务另用 `tests/performance/benchmark_channel_capture.py --build build-e2e --samples 12` 做 12 轮交错复测，当前普通模式原语执行中位数为 455.49ms，调试空闲为 452.18ms、开启采集为 465.90ms。此前普通模式记录约 451.60ms；该跨轮记录不是严格同条件配对基准，不能据此声明零回退或归因于 Topic 改动。

未使用自由 Topic 时不会开启 Native Topic 连接或订阅；原有 DAG `read/write` 在 Topic 分发判断之前返回，原热路径未添加序列化、摘要或后台采样。性能验证应分别检查普通任务基线和实际桥接负载，不能用转换微基准推断整任务无开销。

新增真实互通测试使用独立 Daemon、ROS domain、端口和进程组，不会按全局进程名清理 Worker：

```bash
python3 ros2/ros2_r2r_bridge/test/e2e/native_topics.py \
  --build artifacts/ros-e2e --ros-install "$PWD/artifacts/r2r-topic-ros-ws/install/setup.bash"
```

在 ROS Humble 同机验证中，收到 79–80 条 Twist、16 条 64KiB Tensor 和 20 条连续相同的双向消息，无回环放大。Twist 往返中位数约 21.6–22.6ms、P95 约 53ms；此测试的原语含 30ms 主动轮询间隔，结果不能解释为桥本身的转发延迟或硬实时保证。

## Service 与 Action

已提供双向 Service/Action、稳定请求 ID、反馈与取消、超时及终态查询、可选持久化账本。Python 使用 `self.ros_bridge()` / `RosProvider`，C++ 使用 `<r2r/ros.hpp>` 中的 `ctx.ros_bridge()` / `RosProvider`。桥负责 ROS 依赖，原语复用现有 Zenoh 连接。

完整配置、Python/C++ 示例、QoS 兼容规则、受管历史、ROS 时间和 TF 接口见 [Service、Action 与受管 Topic](services-actions.md)。该文同时说明确认范围、时间源约定和故障恢复方式。

普通 Topic 保留现有 CDR 转发路径。需要历史和可靠读取确认时，使用 `transport: managed`，通过 SDK 发布订阅句柄访问有界缓存。QoS 可配置 history、depth、reliability、durability、deadline、lifespan、liveliness 及活性租约。Service 支持 Profile 覆盖，Action 支持 goal、result、cancel、feedback、status 分别配置。`transient_local` 缓存保留于当前桥实例，请求结果可另行落盘。

`time` 与 `tf` 配置提供 ROS 时钟、仿真回退纪元、采集时间检查和坐标变换。Python/C++ 均可按共同时间域及不确定度对齐多路采样。

新增真实 ROS 测试位于 `ros2_r2r_bridge/test/e2e/compatibility.py`，原生 C++/Daemon 测试位于 `native_requests.py`，认证与有界 RPC 测试位于 `rpc_transport.py`。性能工具 `tests/performance/benchmark_ros_compatibility.py` 比较原生 ROS、原生 R2R 请求端点、普通桥和受管桥。

Python/C++ 原生 RPC 自动协商结构化值传递、MessagePack 和 Linux 本机 Unix stream 传输，
旧宿主及跨主机连接继续通过 Zenoh 通信。认证、请求去重、结果查询、取消和磁盘
账本沿用现有语义，详见 [Service 与 Action](services-actions.md#pythonc-原生通信路径)。
性能结果按 Topic、RPC 的实际传输分别记录，见 [C++ 基准](../tests/performance/README.md)。

[后续 RPC 与小消息基线](../tests/performance/baselines/2026-11-30-linux-x86_64-cpp-rpc-optimized.json)
包含三轮 162/162 组主矩阵、同构建 Service A/B 以及独立的持续小消息诊断。
持续运行的 256 B 串行 P50（µs）为：Topic R2R 28.36 / Cyclone 17.69 / Fast DDS 19.11；
Service R2R 37.86 / Cyclone 21.11 / Fast DDS 20.31。这些结果来自相同 CPU affinity 与
3,000 条样本、300 条预热、三轮重复。小消息与 Service 全部优于 ROS C++ 的目标尚未达到。
完整的默认调度结果、尾延迟、完成率及测量条件见 [性能说明](../tests/performance/README.md#native-rpc-and-small-message-follow-up-2026-11-30)。
