# ROS2 桥接（ros2_r2r_bridge）

需要与 ROS 2 交换数据时，可在原语中用 `self.publish` 和 `self.subscribe` 连接自由 topic，再由 rclpy 节点 `ros2_r2r_bridge` 把消息转发到 ROS topic。由于两端共用 ROS 2 `.msg` 类型，桥对绝大多数消息可直接转发 CDR 字节。任务图的 `outputs`、`inputs` 连线使用随会话变化的 topic，保留在会话内部。类型约定见[端口数据类型](port-types.md)。

## 1. 支持的环境

| ROS 发行版 | 系统 | ROS 的 Python | 状态 |
|---|---|---|---|
| Humble | Ubuntu 22.04 | 3.10 | 实测通过 |
| Jazzy | Ubuntu 24.04 | 3.12 | 实测通过（容器） |

桥使用与 ROS 发行版匹配的 Python 版本。R2R Worker 的 Python 版本照常可选，和桥互不影响。发布包的 `bridge/` 目录里 3.8–3.12 每个版本都有一份 Zenoh 扩展模块，ROS 的 Python 会自动加载版本匹配的那份。

## 2. 安装

发布包里有 `bridge/`（扩展模块）和 `ros2/`（两个 colcon 包：`r2r_msgs` 与 `ros2_r2r_bridge`）。

```bash
source /opt/ros/humble/setup.bash            # 或 jazzy
colcon build --base-paths <R2R包>/ros2 --install-base ~/r2r_ws/install
source ~/r2r_ws/install/setup.bash
```

> R2R daemon 与 ROS 桥分别在两个终端启动。daemon 使用 R2R 环境，桥接终端按 ROS 要求执行 source，使各自的 `PYTHONPATH` 对应所需依赖。

## 3. 配置与运行

```yaml
# bridge.yaml
r2r:
  root: /opt/r2r-0.8.0-linux-x86_64   # R2R 包根目录；也可以用环境变量 R2R_ROOT
  connect: [tcp/192.0.2.10:7447]    # R2R daemon 的 Zenoh 端点（network.zenoh.listen_port）
  key_file: ""                        # 集群开了 security.encrypt 时，填 daemon 的密钥文件
  type_check: strict
  msg_path: []                        # R2R 工程自定义 .msg 根目录
mappings:
  - { ros: /cmd_vel,          r2r: robot/cmd_vel,  type: geometry_msgs/msg/Twist,    direction: ros_to_r2r }
  - { ros: /joint_states,     r2r: robot/joints,   type: sensor_msgs/msg/JointState, direction: r2r_to_ros }
  - { ros: /camera/image_raw, r2r: robot/camera,   type: sensor_msgs/msg/Image,      direction: r2r_to_ros, qos: sensor_data }
```

```bash
ros2 run ros2_r2r_bridge bridge --ros-args -p config:=bridge.yaml
# 或 ros2 launch ros2_r2r_bridge bridge.launch.py config:=bridge.yaml
```

- `direction`：`ros_to_r2r`、`r2r_to_ros` 或 `both`。双向时按内容摘要逐条抑制近期回声；外部同内容消息仍有误抑制边界。
- `qos`：`default`、`sensor_data`，或完整的 history、depth、reliability、durability、deadline_ns、lifespan_ns、liveliness、liveliness_lease_duration_ns 对象。统计中包含 DDS QoS 事件和对端兼容诊断。
- 每 10 s 打印每条映射的统计：转发数、直通 / 重编码数、丢弃数、队列消息数/字节数和转发线程存活数。`stats_period_s:=0` 可关闭周期日志。
- 桥以 Zenoh client 显式连接 Daemon，默认关闭组播与 gossip 发现。每个端点只声明一条映射，双向使用 `both`。
- 每个方向默认最多缓存 256 帧、64MiB；可通过 `queue: {max_messages: 4, max_bytes: 16777216, overflow_policy: latest}` 调整。队列满时按策略丢帧；要求逐条确认的业务应使用带应答的交互机制。

R2R 原语这一侧：

```python
from r2r.msg import geometry_msgs
self.subscribe("robot/cmd_vel", self.on_cmd, type="geometry_msgs/msg/Twist")   # 收 ROS 发来的
self.publish("robot/joints", joint_state_msg)                                  # 发给 ROS
```

### C++ 原语

Native `Context` 使用同一 Topic 命名空间，通过独立桥接进程接入 ROS：

```cpp
ctx.subscribe("robot/cmd_vel", "geometry_msgs/msg/Twist");
auto command = ctx.receive("robot/cmd_vel", 1000);
ctx.publish("robot/joints", joint_state_json, "sensor_msgs/msg/JointState");
ctx.unsubscribe("robot/cmd_vel");
```

`TopicOptions` 设置订阅队列，`topic_stats()` 查询丢弃和排队状态。`receive(topic, -1)` 等待消息或任务取消；step 结束自动清理订阅。结构化发布使用原生 CDR，接收支持校验 Blob 引用；`publish_raw/receive_raw` 保留完整线上帧，raw 接收不自动拉取引用。完整示例及超时限制见 [桥接开发说明](../../../r2r/ros2/README.md#c-原语)。

## 4. 行为

- **类型核对：** 桥启动时比较每条映射在 R2R 注册表和本机 ROS 安装里的结构（RIHS01 哈希），结构不同的映射直接拒绝，并在日志里说明原因。例如在 Humble 上，`sensor_msgs/msg/Range` 比 R2R 内置的 Jazzy 定义少一个 `variance` 字段，所以会被拒；`nav_msgs/msg/Trajectory*` 在 Humble 里不存在。
- **错类型帧：** R2R 侧发来的帧类型与映射不符时丢弃，并限频告警。
- **`@r2r.blob` 大字段：**
  - R2R→ROS：桥先把旁路数据拉回来、校验 sha256，再发给 ROS。ROS 侧收到的总是完整消息。
  - ROS→R2R：超过阈值的字段放进桥自己的旁路，R2R Worker 按需拉取。桥退出后，还没读的引用会拉取失败。
- **加密：** 填了 `key_file` 后，Zenoh 侧与 Worker 使用同一套载荷加密。
- **自定义类型：** R2R 工程里的自定义 `.msg`，要在 ROS 侧也编成同名接口包，并把 `msg_path` 指到 R2R 的 `msgs/` 根目录。`r2r_msgs` 已随包提供。

## 5. 限制

- ROS 接入路径为 DDS（rclpy）桥接：R2R 使用 zenoh-c 0.11，rmw_zenoh 使用 Zenoh 1.x，两者协议版本不同。
- Service/Action 已提供双向请求、稳定身份、反馈、取消、终态查询及可选账本持久化。配置与示例见 [Service、Action 与受管 Topic](../../../r2r/ros2/services-actions.md)。
- 大帧双向映射需要全内容摘要，1MiB 数据一次 mark + check 微基准约 2ms；视觉遥测建议单向映射。CDR 直通过程包含内存复制。Topic 线程与摘要计算随桥接功能启用。
- 大字段跨机传输受链路带宽限制，见 [端口数据类型 §7](port-types.md#7-大字段r2rblob)。

测试方法、性能数据、回环与 QoS 边界见 [桥接开发说明](../../../r2r/ros2/README.md)。

桥节点默认采用单线程 ROS 事件循环，将网络等待、Topic 转发和反向调用放在后台线程。
可通过 ROS 参数 `executor_threads` 选择线程数量。Service 客户端默认允许提交响应携带
1 ms 内完成的结果，省去后续结果查询；可通过 `result_wait_ms=0` 关闭。
Action 默认立即返回句柄，继续支持反馈、取消和终态查询。完整接口说明见
[请求接口与执行方式](../../../r2r/ros2/services-actions.md)。

## 请求接口、受管历史与时间坐标

Python 原语通过 `self.ros_bridge("default")` 调用 `call_service()` / `send_goal()`，返回句柄提供 `status()`、`feedback()`、`cancel()`、`wait()`、`result()`。C++ 原语包含 `<r2r/ros.hpp>` 后使用 `ctx.ros_bridge()`，能力相同。反向通过 `RosProvider.service()` / `action()` 登记处理函数，并由常驻原语执行 `serve()`。

需要晚加入历史、缺口检查与显式读取确认时，配置 `transport: managed`，使用桥客户端的 `publisher()` / `subscriber()`。缓存有数量和字节上限，生存期逐条检查，读取落后时返回 `HISTORY_GAP`。DDS 的 `transient_local` 对应当前桥实例内的历史；Service/Action 结果账本可单独配置磁盘持久化。

`time` / `tf` 开启 ROS 时间与 TF 查询。`lookup_transform()` 可指定采集时间、时间域和纪元；`transform_point()` 自动按 PointStamped 采集时间变换并验证坐标系。Python `TimeAligner`、C++ `RosTimeAligner` 支持按时间不确定度进行多通道匹配。消息来源的时钟同步与时间域约定由部署配置明确声明。

详细的 YAML、接口示例、请求与提供的 QoS 匹配表、超时和恢复语义见 [桥接接口手册](../../../r2r/ros2/services-actions.md)。
