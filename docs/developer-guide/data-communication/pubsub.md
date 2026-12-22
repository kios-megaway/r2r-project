# 自由 topic 发布/订阅（pub/sub）

如果发布方和接收方在编排时已经确定，可在任务图中用 `emits`、`waits` 连接信号，或用 `inputs`、`outputs` 连接 Stream 和 Blob，任务编译时即可解析两端的关系。

订阅者需要在运行期间加入或退出时，可改用自由 topic 发布／订阅。发布方按自定义 topic 名发送消息，当前订阅该 topic 的原语再按各自的接收队列策略消费。
当前订阅该 topic 的原语按接收队列策略消费，订阅者可在运行期间加入或离开。

## 通信方式选择

Pub/Sub 适合**订阅关系动态变化、按 topic 广播**的场景：

- **遥测 / 状态广播**：机器人持续发布位姿和电量，监控原语按需订阅，
  发布与消费分别管理。
- **事件总线**：多个互不相关的原语监听同一类事件（如「检测到障碍」），订阅者集合
  在运行时才确定。
- **松耦合传感器分发**：传感器原语持续发布，下游原语通过 topic 订阅消费。

结合依赖方式、载荷形态和消费模型选择接口：

| 需求 | 用 | 原因 |
|------|-----|------|
| 步骤 B 必须等步骤 A 完成才启动 | **signal**（`waits`） | signal 通过编译期 Wire 表确定投递目标；启动依赖使用 `waits` |
| 固定的生产者→消费者连续数据流 | **stream** | DAG 连线明确、同节点自动走 SHM 加速、有背压/顺序保证 |
| 一次性传一个大数据块给下游 | **blob** | 完整性校验、按端口路由 |
| 动态订阅、广播、发布者不关心消费者 | **pub/sub** | 零 DAG 声明、运行时来去自由 |

## API

三个方法挂在原语基类 `R2RPrimitiveBase` 上，`execute()` 里直接 `self.publish(...)` /
`self.subscribe(...)` 调用：

```python
self.publish(topic: str, data)          # 发布一条消息
self.subscribe(topic: str, callback)    # 订阅，每条消息触发 callback(data)
self.unsubscribe(topic: str)            # 退订
```

- **topic**：任意字符串，如 `"telemetry/pose"`、`"events/obstacle"`。命名空间是
  `r2r/pubsub/<topic>`，与 signal/stream/心跳等内部前缀互不冲突。
- **data**：`dict` / `list` 按 JSON 编码，`bytes` 直传（遥测二进制帧），`str` 按
  UTF-8 编码。订阅端自动解码：能按 JSON 还原就给 `dict`/`list`，否则给原始 `bytes`。
- **callback**：签名 `callback(data)`，`data` 是解码后的对象。

### 发布示例（常驻原语周期广播位姿）

```python
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Telemetry.PosePublisher", version="0.1.0", author="R2R", cost=0.1,
               spec={"summary": "周期广播位姿", "args": [],
                     "inputs": [], "outputs": [], "waits": [], "emits": []})
class PosePublisher(R2RPrimitiveBase):
    def execute(self):
        while not r2r.is_cancelled():
            pose = self._read_pose()  # {"x":..., "y":..., "yaw":...}
            self.publish("telemetry/pose", pose)
            self.sleep(0.1)  # 10 Hz
        return self.create_result(True, "stopped")

UserPrimitive = PosePublisher
```

### 订阅示例（另一节点上监听位姿）

```python
import threading
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="R2R.Telemetry.PoseMonitor", version="0.1.0", author="R2R", cost=0.1,
               spec={"summary": "监听位姿", "args": [],
                     "inputs": [], "outputs": [], "waits": [], "emits": []})
class PoseMonitor(R2RPrimitiveBase):
    def execute(self):
        self._latest = None
        self._lock = threading.Lock()

        def on_pose(pose):                 # 在后台线程被调用
            with self._lock:               # 与 execute 主线程共享状态要加锁
                self._latest = pose

        self.subscribe("telemetry/pose", on_pose)

        while not r2r.is_cancelled():
            with self._lock:
                latest = self._latest
            if latest is not None:
                self.logger.info(f"pose: {latest}")
            self.sleep(0.5)
        # 订阅随步骤结束自动清理；也可显式 self.unsubscribe("telemetry/pose")
        return self.create_result(True, "stopped")

UserPrimitive = PoseMonitor
```

这两个原语分别作为独立任务下发，例如通过 `probe` 或 `execute_task` 启动，
运行时使用相同的 topic 名建立发布与订阅关系。

## 关键约束

### callback 跑在后台线程

`subscribe` 的 callback 在 SDK 为该订阅创建的**后台线程**中执行，
与 `execute()` 主线程并发。因此：

- **callback 应及时返回**：耗时计算或阻塞 I/O 交给有界业务队列处理，
  使该 Topic 的后续消息继续消费。
- **访问原语的共享状态要自己加锁**（见上例的 `self._lock`）——callback 线程与
  `execute()` 主线程并发。
- callback 抛异常不会带垮后台线程（会记一条日志继续），但异常会丢掉那条消息。

这是 callback 式 pub/sub 的固有性质：底层取数走的是成熟的「C++ 缓冲 + Python 主动
读」骨架（回调只写 C++ deque、不碰 GIL），SDK 用一个后台线程把「主动读」包装成
「回调」，对你透明。

### 即时发布与订阅时序

pub/sub 基于 Zenoh 原生发布订阅，按当前已建立的订阅分发消息：

- **订阅建立后开始接收消息**：晚加入的订阅者从订阅生效时开始接收，历史数据与
  最新值快照由应用保存和补发。
- **启动依赖使用 signal**：signal 通过编译期 Wire 表确定投递目标。pub/sub 的首帧
  接收受订阅建立时序影响，关键首帧应配合应用级就绪握手。
- **无背压**：发布快于消费时，未消费的消息会在订阅端缓冲区堆积。周期性遥测这类
  「只关心最新」的场景无妨；若必须每条都处理，控制好消费速度。

### 生命周期绑步骤

订阅（后台线程 + 底层 Zenoh 订阅）随**步骤结束自动清理**——`execute()` 返回时
SDK 统一停掉本步骤起的所有订阅。常驻原语（`execute()` 不返回、轮询取消）在运行
期间订阅一直存活。也可以在运行途中显式 `unsubscribe(topic)` 退订单个 topic。

## 跨节点

pub/sub 天然跨节点：只要两个节点在同一 Zenoh 网络里，一个节点 `publish` 的消息
各节点上订阅同一 topic 的原语通过 Zenoh 接收消息，同一节点内的订阅者也使用
相同的分发机制。

## 与其它通信方式的对比小结

| | signal | stream | blob | **pub/sub** |
|---|---|---|---|---|
| 需在 DAG 声明连线 | 是 | 是 | 是 | **否** |
| 路由模型 | 编译期 Wire 表 | 端口→topic | 点对点 RPC | **自由 topic 广播** |
| 订阅者可运行时增减 | 否 | 否 | 否 | **是** |
| 投递保证 | 有（Wire） | 有（连接） | 有（RPC） | **无（fire-and-forget）** |
| 跨节点 | 是 | 是 | 是 | **是** |
| 典型场景 | 启动依赖、同步 | 连续数据流 | 大数据块 | 遥测广播、事件总线 |

---

**相关**：[通信机制概览](overview.md) · [Stream 流式数据传输](stream-communication.md) ·
[信号与同步](../primitives/signals-and-sync.md)


## C++ 与 ROS Topic

Native 原语通过 `Context::publish/subscribe/receive/unsubscribe` 使用相同的自由 Topic 命名空间；C++ 订阅采用主动读取，不创建 Python 式 callback 线程。可选 `TopicOptions` 限制排队消息数、字节数与溢出策略，`topic_stats()` 返回当前订阅统计。

ROS 桥对接这些固定 Topic，不接入带 session 的 DAG 连线。Python 原语使用类型化消息，C++ 原语用 `publish(topic, Json, type)` 发布 CDR 帧，两者通过桥接进程管理 ROS 依赖。完整配置、C++ 示例、双向回环和性能边界见 [ROS2 桥接](../../../r2r/ros2/README.md)，双向请求、长时目标、受管 QoS 历史与时间坐标接口见 [Service、Action 与受管 Topic](../../../r2r/ros2/services-actions.md)。
