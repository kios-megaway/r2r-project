# ROS 2 Service、Action 与受管 Topic

ROS 桥进程承接 DDS、ROS 时钟和 TF，Python/C++ 原语通过现有 Zenoh 会话调用桥。原语无需安装或链接 ROS。普通 Topic 继续使用 CDR 转发；需要请求生命周期、历史读取或时间检查的接口按需启用。

本实现已在 ROS 2 Humble、Python 3.10、Linux x86_64 上执行真实通信测试。其他 ROS 发行版与 ARM64 需要运行本文的集成用例确认。代码版本为 0.7.5 工作树，使用这些新增接口时应同步更新运行时、SDK 和桥包。

## Python/C++ 原生通信路径

Python/C++ 客户端先通过 Zenoh 的 `describe` 发现 Provider 实例，校验接口指纹并绑定实例 epoch。
C++ 宿主通过 ABI v1 的可选能力位提供结构化 RPC，Python Worker 通过同源扩展提供该能力。
双方支持时协商 MessagePack；ROS 桥和旧 SDK/宿主保留 JSON。发现请求始终使用 JSON，
同名 Provider 冲突检查保留。原语继续调用 `call_service()`、`send_goal()`、`status()`、
`feedback()`、`cancel()` 和 `result()`，任务配置沿用现有写法。

Linux 上的新 Python/C++ Provider 在实例描述中发布本机 RPC 地址。客户端校验系统启动标识、
UID、实例 key，并通过 `SO_PEERCRED` 核对进程 PID/UID，同机可达时自动复用 Unix stream
连接。跨主机、不同 UID、不同网络命名空间、旧宿主或连接建立失败时使用 Zenoh。
认证签名、nonce、防重放和载荷加密沿用相同实现；本机传输也执行这些检查。

回退只发生在尚未发出请求字节时。请求已经发出后的超时、断连或无效回复会返回结果不明，
调用方通过原 `request_id` 查询状态，按业务恢复策略处理。实例重启继续遵循 epoch 和
`UNKNOWN` 语义。传输实现不会在结果不明时自动再次提交业务请求。

本机传输按需创建，每个实例最多保留 64 个连接，客户端最多复用 64 个连接。
服务端未完成帧共用 64 MiB 内存预算，帧大小仍受 RPC 上限约束；未完成帧和空闲连接
分别具有 10 秒和 60 秒租期。接收线程阻塞等待数据，沿用 Provider 的执行线程和控制线程。
普通 Topic 仍使用现有 Zenoh/CDR 路径，任务端口使用编译器选定的传输。

Provider 保留请求去重、冲突检查、状态和结果账本。C++ 内存账本直接保存请求 identity，
磁盘账本继续将 canonical JSON fingerprint 写入原格式，并执行原子替换与 fsync。
公开状态快照包含请求标识、目标、状态、结果、消息、取消状态、反馈及时间字段。
短 Service 提交和 `wait()` 可以暂存回复，业务完成时直接唤醒等待方，控制接收线程继续
响应状态查询和取消。Python Provider 同样由业务完成线程直接回复有界等待项，等待超时
由接收线程处理，不为每次短请求启动等待线程。保留原有 `result_wait_ms` 时间预算、反馈顺序和保留期。

Python Provider 的 `context.result()` 与普通字典返回值使用 RPC 的 4 MiB 编码上限，
其结果构造不受任务控制消息的 64 KiB 上限约束。仍返回 `PrimitiveResult`，保留结果复制隔离。
内存账本通过扩展直接计算精确 JSON 字节数和原格式 SHA-256 指纹，持久化继续使用原 JSON
表示与 SQLite FULL 同步；未安装新扩展时使用原 Python 实现。

Python Worker 的自由 Topic 对平面标量消息自动复用 C++ 的 R2RM/CDR 编解码，启用前核对两侧注册表的结构哈希。发送帧由原生对象持有并直接交给传输层，订阅回调仍收到原有 Python 消息类。嵌套消息、数组、Blob、JSON、Python 独立注册类型和类型检查回退继续使用通用编解码。大字符串接收保留 CPython 解码器。开发者继续使用现有 `publish` / `subscribe` 接口。

## 配置

```yaml
r2r:
  root: /opt/r2r
  connect: [tcp/127.0.0.1:7447]
  msg_path: [/opt/my_project/msgs]
rpc:
  endpoint: robot
  ledger: /var/lib/r2r/ros-requests.sqlite
  max_records: 4096
  max_bytes: 67108864
  retention_s: 3600
  secret_file: /etc/r2r/ros-rpc.secret
services:
  - ros: /add_two_ints
    r2r: add
    type: example_interfaces/srv/AddTwoInts
    direction: r2r_to_ros
    max_pending: 16
    timeout_ms: 30000
  - ros: /r2r/add_two_ints
    r2r: provider_add
    type: example_interfaces/srv/AddTwoInts
    direction: ros_to_r2r
    provider: computation
actions:
  - ros: /fibonacci
    r2r: fibonacci
    type: example_interfaces/action/Fibonacci
    direction: r2r_to_ros
  - ros: /r2r/fibonacci
    r2r: provider_fibonacci
    type: example_interfaces/action/Fibonacci
    direction: ros_to_r2r
    provider: computation
```

同一种接口列表中的 `ros` 和 `r2r` 名称分别唯一，反向条目的 `r2r` 名称与 Provider 登记名称一致。每个条目只映射一个方向。`ros_to_r2r` 必须指定 `provider`。

`max_pending` 限制目标在途请求；桥还限制 RPC 和结果等待的并发数。`timeout_ms` 是桥等待远端的时间预算，采用单调时钟。它与 Topic 的 DDS deadline 含义不同。

RPC 单条消息上限为 4 MiB，包含协议包裹及所协商编码的开销。大块传感数据优先使用普通 Topic 的 CDR/Blob 路径。

请求接口从 `<root>/<package>/srv/*.srv` 和 `action/*.action` 加载，依赖消息从同一类型路径加载。桥启动时检查 R2R 定义与本机 ROS 接口的各组成消息，生成 `R2RI01_` 接口指纹。消息继续使用 `RIHS01_`。自定义接口需要在 ROS 侧构建同源接口包，并加入 `r2r.msg_path`；客户端运行时也应能发现这些定义。

## Python 原语

```python
from r2r.ros import RosProvider

# 在原语方法中调用 ROS。
bridge = self.ros_bridge("robot")
request = bridge.call_service("add", {"a": 20, "b": 22})
response = request.result(timeout_s=5)
goal = bridge.send_goal("fibonacci", {"order": 10})
feedback = goal.feedback(after=0)  # feedback、sequence、gap
state = goal.status()
cancel_response = goal.cancel()
final = goal.wait(timeout_s=5)
```

将处理函数作为 ROS Server 暴露时，登记 Provider 并在常驻原语中运行：

```python
provider = RosProvider(self, endpoint="computation",
                       ledger="/var/lib/r2r/computation.sqlite")
provider.service("provider_add", "example_interfaces/srv/AddTwoInts",
                 lambda request, ctx: {"sum": request["a"] + request["b"]})

def fibonacci(goal, ctx):
    sequence = [0, 1]
    for _ in range(max(0, goal["order"] - 2)):
        if ctx.cancelled():
            return ctx.canceled({"sequence": sequence})
        sequence.append(sequence[-1] + sequence[-2])
        ctx.feedback({"sequence": list(sequence)})
    return {"sequence": sequence[:goal["order"]]}

provider.action("provider_fibonacci", "example_interfaces/action/Fibonacci", fibonacci)
provider.serve()
```

处理函数在 `serve()` 所在线程顺序执行；独立控制线程接收取消、状态查询和反馈读取。长循环应检查 `ctx.cancelled()`。已有事件循环可使用 `start()`、`process_one(timeout_s)` 和 `close()`。任务中的 Provider 使用原语取消状态结束常驻循环。

## C++ 原语

```cpp
#include <r2r/ros.hpp>

auto bridge = ctx.ros_bridge("robot");
auto request = bridge.call_service("add", {{"a", 20}, {"b", 22}});
auto response = request.result(5);
auto goal = bridge.send_goal("fibonacci", {{"order", 10}});
auto feedback = goal.feedback();
auto cancellation = goal.cancel();
auto final = goal.wait(5);

r2r::RosProvider provider(ctx, "computation", "",
                          "/var/lib/r2r/computation.json");
provider.service("provider_add", "example_interfaces/srv/AddTwoInts",
    [](const r2r::Json& request, r2r::RosInvocation& invocation) -> r2r::RosOutcome {
        return r2r::Json{{"sum", request.at("a").get<int64_t>() + request.at("b").get<int64_t>()}};
    });
provider.serve();
```

`action()` 登记长任务，`RosInvocation` 提供 `cancelled()`、`feedback()`、`canceled()`、`abort()`。C++ 与 Python 均提供客户端句柄、Provider、受管发布订阅、时钟查询、带时间戳的坐标变换和采集时间对齐。C++ Provider 在自身控制线程处理查询，业务函数由 `serve()` 或 `process_one()` 驱动。

## 请求身份、取消和恢复

`call_service()`、`send_goal()` 自动生成 32 位十六进制请求 ID，也可传入稳定 ID。Action 使用同一 128 位 ROS goal UUID。相同 ID 和相同负载返回原记录；改变目标或负载会得到 `REQUEST_CONFLICT`。发现端点只接受 `describe`，客户端随后绑定具体桥实例；同名桥发现冲突不会向多个实例提交业务请求。

短 Service 默认在提交响应中等待至多 1 ms 的业务结果。结果已完成时，`result()` 直接读取
提交响应中的终态；尚未完成时返回请求句柄，继续使用 `status()`、`wait()` 和 `result()`。
Python/C++ Provider 使用有界的暂存回复，业务完成时直接回复；达到容量上限时立即返回当前状态。
ROS 桥使用有界的后台等待槽。实例 RPC 接收线程继续处理状态和取消，等待预算耗尽后返回当前状态。`result_wait_ms=0` 可关闭短等待，
允许范围为整数 0–10；`send_goal()` 默认值为 0，以便尽早取得可取消的 Action 句柄。
Python 使用关键字参数，C++ 将该值作为类型和请求 ID 后的第五个参数。
旧 Provider 忽略此附加字段，客户端照常等待结果。`UNKNOWN` 仍向服务端查询后续结果。

独立桥节点默认使用单线程 ROS 事件循环，Topic 转发、RPC 等待和反向 Provider 调用
由后台线程处理。ROS 接纳、结果和反馈回调保持短时异步执行；反向取消调用也在后台执行。
需要多个 ROS 回调并行时，可通过 `--ros-args -p executor_threads:=4` 选择多线程执行器。
将桥节点嵌入其他 ROS 进程时，由宿主进程选择执行器并安排耗时业务回调。

状态包括 `PENDING`、`EXECUTING`、`CANCELING`、`SUCCEEDED`、`ABORTED`、`CANCELED`、`REJECTED`、`UNKNOWN`。反馈最多保存最近 64 条，并返回序号和缺口标记。正常终态保持稳定。等待超时只结束客户端等待；桥的远端执行超时记为 `UNKNOWN`。随后收到真实结果时允许核实并更新为已确认终态。

Service 没有 ROS 取消协议，`cancel()` 返回未接受。ROS 调用 R2R Service 时，处理失败会记录诊断并让调用方按其超时策略处理。桥不会生成看似成功的默认业务响应。Action 将取消请求、取消接纳和最终 `CANCELED` 分开记录；设备实际停止仍需业务确认。

配置 `rpc.ledger` 后，Python 桥以 SQLite FULL 同步保存记录；Python Provider 使用同样的数据库，C++ Provider 使用原子替换并同步到磁盘的 JSON 文件。每份账本仅允许一个进程持有。重启后的未决请求恢复为 `UNKNOWN`，终态在保留期内可查询。桥重启后先调用 `describe()` 绑定新实例，再用 `request(id)` 查询已有记录。记录具有数量和字节上限。结果提交遇到存储或容量错误时保留 `UNKNOWN`，避免把已经执行的操作误报为成功或业务失败。执行副作用与结果落盘之间仍存在故障窗口，业务命令应使用自身幂等凭据；桥不会自动重发未知命令。

`rpc.secret_file` 为 ROS RPC 提供 HMAC 校验与防重放。客户端和 Provider 可通过 `R2R_ROS_SECRET_FILE` 或构造参数设置同一密钥文件。密钥在进程内缓存，轮换后需重启对应进程。载荷加密仍由现有 R2R `key_file` 控制。

## QoS 配置和匹配

Topic 的 `qos` 支持命名配置 `default`、`sensor_data`，或以下完整对象：

```yaml
qos:
  history: keep_last
  depth: 10
  reliability: reliable
  durability: transient_local
  deadline_ns: 100000000
  lifespan_ns: 500000000
  liveliness: automatic
  liveliness_lease_duration_ns: 1000000000
```

| 策略 | 值与兼容规则 |
| --- | --- |
| reliability | `reliable` 发布者满足两种订阅者；`best_effort` 满足 `best_effort` |
| durability | `transient_local` 满足两种订阅者；`volatile` 满足 `volatile` |
| history / depth | `keep_last` / `keep_all` 和缓存深度，不参与请求与提供的端点匹配 |
| deadline | 提供的周期不大于请求的周期；未指定的提供周期不能满足有限请求周期 |
| lifespan | 发布者的消息生存期，不参与端点匹配 |
| liveliness | `manual_by_topic` 满足两种请求；`automatic` 满足 `automatic` |
| liveliness lease | 提供的租约不大于请求的租约 |

Service 条目同样接受 `qos` Profile，配置应用到桥上的 ROS Client/Server。Action 可分别配置五类内部端点，未填写的端点保留 ROS 原有默认值：

```yaml
actions:
  - ros: /fibonacci
    r2r: fibonacci
    type: example_interfaces/action/Fibonacci
    direction: r2r_to_ros
    qos:
      goal: {reliability: reliable, durability: volatile, depth: 10}
      result: {reliability: reliable, durability: volatile, depth: 10}
      cancel: {reliability: reliable, durability: volatile, depth: 10}
      feedback: {reliability: best_effort, depth: 10}
      status: {reliability: reliable, durability: transient_local, depth: 1}
```

Action Client 的 feedback/status 配置应用到订阅端，Action Server 对应发布端。Service 及 Action 内部服务的默认策略由 ROS 保持，显式覆盖时应同时核对对端配置；反馈订阅者要求的可靠性应不高于发布者提供的可靠性。Topic 的 `qos_peers` 诊断使用 ROS 图提供的发布订阅端点信息，Service 的远端 QoS 发现能力随 ROS/RMW 接口而定。

SDK 的纳秒值为 0 时，受管接口按无限期处理；ROS Profile 中保持 RMW 默认值。实际 DDS 默认兼容性由 RMW 决定，桥通过真实 `qos_check_compatible()` 返回 `OK`、`WARNING`、`ERROR` 与原因。每条普通映射统计 QoS 事件和发现到的端点兼容状态。

`transport: topic` 使用原有 CDR/有界队列转发。这里的 QoS 配置约束桥上的 ROS 端点，队列溢出仍按现有策略处理。需要历史及缺口检查时选择 `transport: managed`：

```yaml
mappings:
  - ros: /status
    r2r: status
    type: std_msgs/msg/String
    direction: ros_to_r2r
    transport: managed
    qos: {durability: transient_local, depth: 10}
  - ros: /commands
    r2r: commands
    type: std_msgs/msg/String
    direction: r2r_to_ros
    transport: managed
```

```python
from r2r.ros_contracts import QoS
with bridge.subscriber("status", qos=QoS(durability="transient_local")) as reader:
    sample = reader.read(timeout_s=1)
    metrics = reader.stats()
# 对 r2r_to_ros 受管映射：
with bridge.publisher("commands", qos=QoS()) as writer:
    writer.publish({"data": "command"})
    writer.assert_liveliness()
```

C++ 对应 `RosQoS`、`bridge.subscriber()`、`bridge.publisher()`，返回 RAII 句柄。受管发布者的 QoS 必须与配置一致；订阅者按上述请求与提供规则匹配。受管映射启动时同样核对 ROS/R2R 消息结构哈希，并在能力描述中返回类型指纹。

受管历史受映射的 `queue.max_messages/max_bytes` 和 QoS 深度共同约束。`keep_all` 满容量返回 `RESOURCE_EXHAUSTED`；慢订阅者丢失保留区间得到 `HISTORY_GAP`。`transient_local` 允许晚加入的读取者读取桥当前历史，`volatile` 从加入位置开始。消息按生存期逐条过期，SDK 保守扣除读取 RPC 耗时，避免返回已经过期的缓存样本。`transient_local` 历史属于桥实例内存，重启后清空；请求账本的磁盘持久化单独配置。

每个受管句柄有一个按需创建的保活线程，默认每 20 秒更新所有权，60 秒无更新自动回收。有限自动 liveliness 租约会缩短发送周期；手动 liveliness 由显式 `assert_liveliness()` 或写入维持，所有权保活不会替它断言活性。每映射最多 64 个写入者、1024 个读取者。普通 Topic 和未使用 ROS 的任务均不创建这些线程。

受管确认表示桥已接收或向 ROS 发布，不表示所有 DDS 订阅者已处理。DDS 上游发布者身份、其原始发送时间和租约不会透明延伸到整个 R2R 网络；需要源数据约束时按下一节配置采集时间检查。

## 时间和空间一致性

```yaml
time:
  clock_id: robot-clock
  use_sim_time: false
  uncertainty_ns: 1000000
# epoch: 1  # 仅在多个进程已约定同一时间纪元时显式配置
tf: {cache_s: 10}
```

`clock()` 返回 ROS 时间、clock ID、epoch、仿真状态、初始化状态和时间不确定度。纳秒和 epoch 另带十进制字符串，供 JavaScript 无损读取。默认 clock ID 包含 ROS_DOMAIN_ID；默认 epoch 每个桥实例独立。ROS 时间倒退或时钟源变化时推进 epoch 并清理 TF 缓存。RPC 超时、维护定时器、缓存过期均使用单调时钟，仿真暂停时仍可超时和回收。

`lookup_transform(target, source, stamp_ns=...)` 按采集时间查询 TF。`stamp_ns=0` 显式查询最新变换；传入采集时间时，不退回最新变换。客户端可同时指定 clock ID 和 epoch，旧纪元被拒绝。`transform_point(target, point_stamped)` 自动使用消息的采集时间并核对 frame，保留输出时间戳。四元数和坐标数值经过有效性检查。

Python `Stamp` / `TimeAligner`、C++ `RosStamp` / `RosTimeAligner` 按源时间对齐多个通道。`match(reference)` 消费最早的参考样本，缺失或超出误差范围的通道以空值返回，调用方可据此选择接受部分结果或等待下一组。它们要求共同的 clock ID 和 epoch，并把两路时间不确定度计入容差；跨域或跨纪元需显式重置。该接口执行匹配，主机间时钟同步应由部署的 PTP、NTP 或硬件时钟方案提供，并据实填写不确定度。

受管映射可追加采集边界检查：

```yaml
temporal:
  clock_id: robot-clock
  frame_id: camera_optical_frame
  max_age_ns: 100000000
  future_tolerance_ns: 2000000
```

此时消息必须携带有效 `header.stamp/frame_id`，时间域、坐标系、源数据年龄或未来时间超限时拒绝。年龄检查要求显式配置 `time.uncertainty_ns`。消息 header 本身不携带时间域与 epoch，映射中的 clock ID 是部署方对上游时间来源的约定。只有确认来源使用该时钟后才能启用源年龄计算。

## 验证

纯逻辑测试覆盖 QoS 规则、历史与容量、账本恢复、迟到结果、时间匹配与变换。真实 ROS 测试覆盖双向 Service/Action、反馈、拒绝、取消、超时恢复、ROS 服务处理失败、受管历史、活性、仿真时钟回退与 TF。Native 用例会构建 C++ 原语，启动隔离 Daemon 和 Worker。

```bash
export R2R_ROOT=/path/to/r2r
export R2R_BRIDGE_EXT_DIR=$R2R_ROOT/build/bridge
export PYTHONPATH=$R2R_ROOT/r2r_core/python_runtime:$R2R_ROOT/ros2/ros2_r2r_bridge
python3 -m pytest "$R2R_ROOT/ros2/ros2_r2r_bridge/test" --ignore="$R2R_ROOT/ros2/ros2_r2r_bridge/test/e2e"
source /opt/ros/humble/setup.bash
ROS_DOMAIN_ID=174 python3 "$R2R_ROOT/ros2/ros2_r2r_bridge/test/e2e/compatibility.py"
python3 "$R2R_ROOT/ros2/ros2_r2r_bridge/test/e2e/rpc_transport.py"
python3 "$R2R_ROOT/ros2/ros2_r2r_bridge/test/e2e/duplicate_instances.py"
python3 "$R2R_ROOT/ros2/ros2_r2r_bridge/test/e2e/native_requests.py" --build "$R2R_ROOT/build"
```

性能比较使用 `tests/performance/benchmark_ros_compatibility.py`，分开记录原生 ROS、R2R 请求端点、普通桥和受管桥的延迟、CPU 与 RSS。该测试使用独立进程和回环通信，结果不代表跨机器、丢包链路或整个任务调度性能。固定 QoS、持久化方式、负载、RMW、采样数和预热后再做部署比较。
