# 简单 Stream 通信示例

掌握任务编排和端口声明后，可以在同一个节点运行生产者和消费者，由前者发送 JSON 数字序列，再从消费端核对实际接收结果。前置说明见[应用开发实践](../../development-workflow.md)、[Stream 通信](../stream-communication.md)和[端口类型](../port-types.md)。

## 目录与运行环境

从运行时根目录（完整工作区中的 `r2r/`）启用安装阶段的 Python 环境，创建本次示例目录：

```bash
export R2R_STREAM_DAEMON="$PWD/build-e2e/bin/r2r_daemon"
mkdir -p .local/simple-stream/{primitives,config}
cd .local/simple-stream
```

Runtime ZIP 应先在包根目录启用 `venv/bin/activate`，将 `R2R_STREAM_DAEMON` 设置为包根目录下 `bin/r2r_daemon` 的绝对路径，再创建并进入示例目录。下文文件均保存在当前示例目录，结果文件也写入该目录。节点使用独立 Socket 和端口，同机多份实例应分别设置不同值。

## 生产者

保存为 `primitives/R2R_Example_SimpleProducer.py`：

```python
import json
import time
import r2r


@r2r.primitive(
    name="R2R.Example.SimpleProducer", version="0.1.0", author="R2R",
    spec={
        "summary": "Send a JSON number sequence",
        "args": [
            {"name": "rate", "type": "number", "default": 10.0, "summary": "Messages per second"},
            {"name": "duration", "type": "number", "default": 5.0, "summary": "Sending duration"},
            {"name": "output_file", "type": "string", "default": "producer.json", "summary": "Result file"},
        ],
        "inputs": [],
        "outputs": [{"name": "data_out", "type": "r2r_msgs/msg/Json", "summary": "Number sequence"}],
        "waits": [], "emits": [],
    },
)
class SimpleProducer(r2r.R2RPrimitiveBase):
    def execute(self):
        stream = self.get_output_stream("data_out")
        deadline = time.monotonic() + self.params["duration"]
        sent = 0
        while time.monotonic() < deadline and not r2r.is_cancelled():
            if not stream.write({"id": sent, "value": sent * 10}):
                return self.create_result(False, "Stream write failed")
            sent += 1
            time.sleep(1.0 / self.params["rate"])
        with open(self.params["output_file"], "w") as output:
            json.dump({"sent": sent}, output)
        return self.create_result(True, f"Sent {sent} messages")


UserPrimitive = SimpleProducer
```

原语把字典写入 `data_out`，任务再决定这个端口使用的连线名称。消费者从 Json 端口读到 UTF-8 JSON 字节后，需要先解码再访问字段。写入成功表示数据已提交给传输路径，因此还要通过下节的消费者断言检查实际处理结果。

## 消费者

保存为 `primitives/R2R_Example_SimpleConsumer.py`：

```python
import json
import time
import r2r


@r2r.primitive(
    name="R2R.Example.SimpleConsumer", version="0.1.0", author="R2R",
    spec={
        "summary": "Receive and verify a JSON number sequence",
        "args": [
            {"name": "duration", "type": "number", "default": 6.0, "summary": "Receiving duration"},
            {"name": "output_file", "type": "string", "default": "consumer.json", "summary": "Result file"},
        ],
        "inputs": [{"name": "data_in", "type": "r2r_msgs/msg/Json", "summary": "Number sequence"}],
        "outputs": [], "waits": [], "emits": [],
    },
)
class SimpleConsumer(r2r.R2RPrimitiveBase):
    def execute(self):
        stream = self.get_input_stream("data_in")
        deadline = time.monotonic() + self.params["duration"]
        ids = []
        while time.monotonic() < deadline and not r2r.is_cancelled():
            payload = stream.read(timeout_ms=100)
            if payload is None:
                continue
            message = json.loads(payload)
            if message["value"] != message["id"] * 10:
                return self.create_result(False, "Invalid message value")
            ids.append(message["id"])
        with open(self.params["output_file"], "w") as output:
            json.dump({"received": len(ids), "ids": ids}, output)
        return self.create_result(bool(ids), f"Received {len(ids)} messages")


UserPrimitive = SimpleConsumer
```

这里使用有界读取，定期检查协作取消，并在断流后按超时逻辑退出。Json 的消息对象接口与普通字节读取的区别见[端口类型](../port-types.md)。

## 能力与任务

保存为 `config/manifest.yaml`：

```yaml
uuid: simple_stream_tutorial
morphology:
  type: Generic
capabilities:
  - id: R2R.Example.SimpleProducer
    implementations:
      - name: python
        driver: python
        profiles:
          - name: default
            quality: 1.0
            costs: {latency: 0.01, energy: 0.0, compute: 0.0}
  - id: R2R.Example.SimpleConsumer
    implementations:
      - name: python
        driver: python
        profiles:
          - name: default
            quality: 1.0
            costs: {latency: 0.01, energy: 0.0, compute: 0.0}
```

保存为 `config/tasks.yaml`：

```yaml
tasks:
  - id: simple_stream_demo
    graph_version: 2
    steps:
      - step_id: producer
        action: R2R.Example.SimpleProducer
        background: true
        params: {rate: 10.0, duration: 5.0, output_file: producer.json}
        outputs: {data_out: data_stream}
      - step_id: consumer
        action: R2R.Example.SimpleConsumer
        params: {duration: 6.0, output_file: consumer.json}
        inputs: {data_in: data_stream}
```

两个步骤通过 `data_stream` 连接，生产与消费并行进行，消费者在生产者运行期间保持读取。`background` 标记持续生产步骤，本例仍用有限时长让会话自然结束。

保存为 `config/node.yaml`：

```yaml
node:
  manifest_path: manifest.yaml
  log_level: info
network:
  interface_ip: 127.0.0.1
  zenoh:
    mode: peer
    connect: []
    listen_port: 7793
  visualization:
    port: 30983
tasks:
  config_path: tasks.yaml
extensions:
  python_primitive_dir: ../primitives
  worker_pool_size: 3
  worker_pool_min: 3
  worker_pool_max: 3
collaboration:
  bidding_window_ms: 50
  silent_threshold: 0
  safety:
    min_battery_soc: 0
time_sync:
  enabled: false
daemon:
  socket_path: /tmp/r2r_simple_stream_tutorial.sock
```

## 运行与判据

在当前示例目录启动节点：

```bash
"$R2R_STREAM_DAEMON" config/node.yaml
```

另开终端，启用同一 Python 环境并进入运行时根目录下的 `.local/simple-stream`，运行：

```bash
python - <<'PYRUN'
import json
from pathlib import Path
from r2r import TaskClient, SessionClient

for filename in ("producer.json", "consumer.json"):
    Path(filename).unlink(missing_ok=True)
connection = {"socket_path": "/tmp/r2r_simple_stream_tutorial.sock"}
started = TaskClient(**connection).run("simple_stream_demo")
report = SessionClient(**connection).wait(started["session_id"], timeout=30)
assert report["summary"]["status"] == "COMPLETED", report
producer = json.loads(Path("producer.json").read_text())
consumer = json.loads(Path("consumer.json").read_text())
assert producer["sent"] > 0, producer
assert 0 < consumer["received"] <= producer["sent"], (producer, consumer)
ids = consumer["ids"]
assert ids == sorted(set(ids)), consumer
assert all(0 <= value < producer["sent"] for value in ids), (producer, consumer)
print(started["session_id"], producer, consumer)
PYRUN
```

正常运行时，先确认会话达到 `COMPLETED`，再核对消费者收到非零条消息，且载荷、数量范围和消息顺序符合断言。由于接收端从实际订阅时刻开始计数，接收数可以小于发送数。核对后，在启动节点的终端按 Ctrl+C 停止本次 Daemon。

完成应用数据通路验证后，可在对应拓扑下用传输诊断和性能探针检查实际的共享内存或跨节点路径。见[性能探针](../../../../r2r/tests/performance/README.md)。

下一步可阅读[任务端口配置](../task-configuration.md)扩展连接，或按[示例导航](../../examples.md)进入 VLA 的并行采集场景。交付前按[应用测试与交付](../../deployment.md)增加断流、取消和目标环境测试。
