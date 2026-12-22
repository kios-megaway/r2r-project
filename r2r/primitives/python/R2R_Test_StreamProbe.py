"""
R2R Primitive: Test.StreamProbe
The actual mode of transtask for the functional : reporting stream (SHM vs Zenoh)
"""
import json
import os
import time
import r2r
from r2r import R2RPrimitiveBase

# Worker mode with C++ insert python_runtime directory into sys.path
try:
    import r2r_worker_stream as _ws
except ImportError:
    _ws = None


def _transport_of(port):
    """Method of transtask actually used at this port; return to unknown in case of failure to detect"""
    if _ws is None or not hasattr(_ws, "transport_of"):
        return "unknown"
    try:
        return _ws.transport_of(port)
    except Exception:
        return "unknown"


def _stream_stats():
    """Access flow statistics"""
    if _ws is None:
        return {}
    try:
        return dict(_ws.get_stats())
    except Exception:
        return {}


@r2r.primitive(
    name="R2R.Test.StreamProbe",
    cost=0.1,
    spec={
        "summary": "流传输方式探测器",
        "args": [
            {"name": "mode", "type": "string", "default": "consume",
             "summary": "模式: produce 或 consume"},
            {"name": "duration", "type": "float", "default": 6.0,
             "summary": "运行时长（秒）"},
            {"name": "rate", "type": "float", "default": 5.0,
             "summary": "produce 模式的发送频率(Hz)"},
            {"name": "timeout_ms", "type": "int", "default": 200,
             "summary": "consume 模式的单次读取超时"},
            {"name": "probe_id", "type": "string", "default": "",
             "summary": "标识（多个消费者时区分结果文件）"},
            {"name": "output_file", "type": "string", "default": "",
             "summary": "结果落盘路径"}
        ],
        "inputs": [
            {
                "name": "0",
                "summary": "输入流（consume模式）",
                "type": "r2r_msgs/msg/Bytes",
                "required": False
            }
        ],
        "outputs": [
            {
                "name": "0",
                "summary": "输出流（produce模式）",
                "type": "r2r_msgs/msg/Bytes",
                "required": False
            }
        ],
        "waits": [],
        "emits": []
    }, version="0.1.0", author="R2R Team"
)
class R2R_Test_StreamProbe(R2RPrimitiveBase):
    """Flow-transmitter detector source"""

    def execute(self):
        """Physical transfer of detected streams"""
        mode = self.params.get("mode", "consume")
        duration = float(self.params.get("duration", 6.0))
        rate = float(self.params.get("rate", 5.0))
        timeout_ms = int(self.params.get("timeout_ms", 200))
        probe_id = self.params.get("probe_id", mode)
        output_file = self.params.get("output_file", f"/tmp/r2r_probe_{probe_id}.json")

        sent = 0
        received = 0
        ids = []
        stream = None

        try:
            if mode == "produce":
                if hasattr(self, 'get_output_stream'):
                    stream = self.get_output_stream("0")
                else:
                    print(f"[Probe {probe_id}] No get_output_stream method")
            else:
                if hasattr(self, 'get_input_stream'):
                    stream = self.get_input_stream("0")
                else:
                    print(f"[Probe {probe_id}] No get_input_stream method")

            if not stream:
                return self.create_result(
                    False, f"{mode} 模式下端口 0 不可用")

            # It must be read after the statement: The transtask is declare-modified.
            transport = _transport_of("0")
            print(f"🔎 [Probe {probe_id}] 就绪: mode={mode} transport={transport} duration={duration}s", flush=True)

            start = time.time()
            interval = 1.0 / rate if rate > 0 else 0.2

            while not r2r.is_cancelled():
                if time.time() - start >= duration:
                    break

                if mode == "produce":
                    msg = {"id": sent, "probe": probe_id, "ts": time.time()}
                    try:
                        if stream.write(json.dumps(msg).encode("utf-8")):
                            sent += 1
                    except Exception as e:
                        print(f"[Probe {probe_id}] Write error: {e}")
                    time.sleep(interval)
                else:
                    try:
                        data = stream.read(timeout_ms=timeout_ms)
                        if data is None:
                            continue
                        received += 1
                        try:
                            ids.append(json.loads(data.decode("utf-8")).get("id"))
                        except Exception:
                            pass
                    except Exception as e:
                        print(f"[Probe {probe_id}] Read error: {e}")

            stats = _stream_stats()
            result = {
                "probe_id": probe_id,
                "mode": mode,
                "pid": os.getpid(),
                "transport": transport,
                "sent": sent,
                "received": received,
                # SHM has history, so consumers should see id 0 even later than producers start.
                # Zenoh has no history. This is gonna be 1 or bigger when the initial frame is lost.
                "first_id": ids[0] if ids else None,
                "shm_publishers": stats.get("shm_publishers", 0),
                "shm_subscribers": stats.get("shm_subscribers", 0),
                "shm_dropped": stats.get("shm_dropped", 0),
            }

            out_dir = os.path.dirname(output_file)
            if out_dir:
                os.makedirs(out_dir, exist_ok=True)
            with open(output_file, "w") as f:
                json.dump(result, f, indent=2)

            print(f"🔎 [Probe {probe_id}] 结束: transport={transport} sent={sent} received={received} first_id={result['first_id']}", flush=True)

            return self.create_result(
                True,
                f"probe {probe_id}: {transport} sent={sent} received={received}"
            )

        finally:
            if stream:
                stream.close()


# Gender-compatible name of Worker
UserPrimitive = R2R_Test_StreamProbe
