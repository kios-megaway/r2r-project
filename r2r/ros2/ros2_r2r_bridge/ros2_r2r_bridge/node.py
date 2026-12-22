"""ROS 2 and R2R bridge with optional requests, managed history, clock and TF.

Ordinary topics use r2r/pubsub/<topic>; session-specific DAG streams remain separate.
The config parameter selects the mapping YAML.
"""

import json
import os
import sys
import threading
import time

import rclpy
from ament_index_python.packages import get_package_share_directory
from rclpy.executors import ExternalShutdownException
from rclpy.node import Node
from rclpy.qos import (DurabilityPolicy, HistoryPolicy, QoSProfile, ReliabilityPolicy,
                       qos_profile_sensor_data)
from rosidl_runtime_py.utilities import get_message

from .bootstrap import setup_paths
from .config import load_config, zenoh_config
from .queues import ForwardQueue

PUBSUB_PREFIX = "r2r/pubsub/"
DIRECTIONS = ("ros_to_r2r", "r2r_to_ros", "both")


def create_executor(threads=1):
    from rclpy.executors import MultiThreadedExecutor, SingleThreadedExecutor
    return SingleThreadedExecutor() if threads == 1 else MultiThreadedExecutor(num_threads=threads)


from .qos import make_qos


class Mapping(object):
    def __init__(self, node, idx, spec, converter, zenoh):
        from .convert import BridgeDrop, EchoGuard

        self.node = node
        self.spec = spec
        self.conv = converter
        self.zenoh = zenoh
        self.BridgeDrop = BridgeDrop
        self.label = "%s <-> %s" % (spec["ros"], spec["r2r"])
        self.key = PUBSUB_PREFIX + spec["r2r"]
        self.both = spec["direction"] == "both"
        # Both sides will deliver the message from the bridge themselves, and both directions will have to be blocked, or there will be no limit to the flow.
        self.ros_echo = EchoGuard() if self.both else None
        self.r2r_echo = EchoGuard() if self.both else None
        self.drop_log_at = 0.0
        self._stop = threading.Event()
        self._threads = []
        queue = spec["queue"]
        self._incoming = ForwardQueue(queue["max_messages"], queue["max_bytes"], queue["overflow_policy"])
        msg_cls = get_message(converter.type_name)
        qos = make_qos(spec.get("qos"))
        self.qos = qos
        from collections import Counter
        self.qos_events = Counter()
        publisher_options, subscriber_options = {}, {}
        if hasattr(node, "get_publishers_info_by_topic"):
            from .qos import event_callbacks
            publisher_options["event_callbacks"] = event_callbacks("publisher", self.qos_events)
            subscriber_options["event_callbacks"] = event_callbacks("subscriber", self.qos_events)
        d = spec["direction"]
        self.sid_pub = "__bridge_pub__:%d" % idx
        self.sid_sub = "__bridge_sub__:%d" % idx
        self.ros_pub = None
        if d in ("r2r_to_ros", "both"):
            self.ros_pub = node.create_publisher(msg_cls, spec["ros"], qos, **publisher_options)
            zenoh.declare_subscriber(self.sid_sub, self.key,
                                     queue_max_messages=queue["max_messages"],
                                     queue_max_bytes=queue["max_bytes"],
                                     overflow_policy=queue["overflow_policy"])
            self._threads.append(threading.Thread(target=self._r2r_loop, name="r2r->ros %s" % spec["r2r"], daemon=True))
        if d in ("ros_to_r2r", "both"):
            zenoh.declare_publisher(self.sid_pub, self.key)
            node.create_subscription(msg_cls, spec["ros"], self._on_ros, qos, raw=True, **subscriber_options)
            self._threads.append(threading.Thread(target=self._ros_loop, name="ros->r2r %s" % spec["ros"], daemon=True))

    def start(self):
        for thread in self._threads:
            thread.start()

    def request_stop(self):
        self._stop.set()
        self._incoming.close()

    def stop(self):
        self.request_stop()
        for thread in self._threads:
            if thread.is_alive():
                thread.join()

    def stats(self):
        result = dict(self.conv.stats)
        if hasattr(self.node, "get_publishers_info_by_topic"):
            from .qos import peer_compatibility
            result["qos_events"] = dict(self.qos_events)
            result["qos_peers"] = {}
            if self.spec["direction"] in ("ros_to_r2r", "both"):
                result["qos_peers"]["publishers"] = peer_compatibility(self.node, self.spec["ros"], self.qos, "subscriber")
            if self.ros_pub is not None:
                result["qos_peers"]["subscribers"] = peer_compatibility(self.node, self.spec["ros"], self.qos, "publisher")
        result["ros_receive_queue"] = self._incoming.snapshot()
        result["forwarders_alive"] = sum(t.is_alive() for t in self._threads)
        queues = self.zenoh.input_queue_stats()
        if self.sid_sub in queues:
            result["r2r_receive_queue"] = queues[self.sid_sub]
        return result

    def _drop(self, why):
        self.conv.stats["dropped"] += 1
        now = time.monotonic()
        if now - self.drop_log_at > 5:  # No frequency. Bad data flood without screens.
            self.drop_log_at = now
            self.node.get_logger().warning("[%s] 丢弃: %s" % (self.label, why))

    def _on_ros(self, cdr):
        if not self._stop.is_set():
            self._incoming.put(cdr)

    def _ros_loop(self):
        while not self._stop.is_set():
            cdr = self._incoming.get()
            if cdr is None:
                break
            token = None
            try:
                if self.ros_echo is not None and self.ros_echo.is_echo(cdr):
                    continue
                out = self.conv.ros_to_r2r(cdr)
                if self.r2r_echo is not None:
                    token = self.r2r_echo.mark(out)
                if not self.zenoh.publish(self.sid_pub, out):
                    raise self.BridgeDrop("Zenoh 发布失败")
                self.conv.stats["to_r2r"] += 1
            except Exception as error:
                if token is not None:
                    self.r2r_echo.discard(token)
                self._drop(error)

    def _r2r_loop(self):
        while not self._stop.is_set():
            token = None
            try:
                raw = self.zenoh.read(self.sid_sub, 200)
                if raw is None:
                    continue
                if self.r2r_echo is not None and self.r2r_echo.is_echo(raw):
                    continue
                cdr = self.conv.r2r_to_ros(raw)
                if self._stop.is_set():
                    break
                if self.ros_echo is not None:
                    token = self.ros_echo.mark(cdr)
                self.ros_pub.publish(cdr)
                self.conv.stats["to_ros"] += 1
            except Exception as error:
                if token is not None:
                    self.ros_echo.discard(token)
                self._drop(error)
                # A broken transport must not turn the forwarder into a busy loop.
                self._stop.wait(0.01)


class BridgeNode(Node):
    def __init__(self):
        super().__init__("ros2_r2r_bridge")
        self.mappings = []
        self.zenoh = None
        self.gateway = None
        try:
            self._configure()
        except BaseException:
            self.shutdown()
            self.destroy_node()
            raise

    def _configure(self):
        self.declare_parameter("config", "")
        self.declare_parameter("r2r_root", "")
        self.declare_parameter("stats_period_s", 10.0)
        self.declare_parameter("executor_threads", 1)
        cfg_path = self.get_parameter("config").value
        if not cfg_path:
            cfg_path = os.path.join(get_package_share_directory("ros2_r2r_bridge"), "config", "bridge.yaml")
        r2r_cfg, maps = load_config(cfg_path)

        root, runtime, ext = setup_paths(self.get_parameter("r2r_root").value or r2r_cfg.get("root"))
        self._export_env(r2r_cfg)
        import r2r_worker_zenoh as zenoh  # Noqa: E402 - Path added by setup_paths
        from r2r.msg import default_registry
        from r2r.msg import port as msgport
        import r2r_worker_stream  # noqa: F401 - Injecting @r2r.blob side end (serve/fetch)

        from .convert import Converter
        from .typecheck import check_type

        self.get_logger().info("R2R 运行时 %s，扩展模块 %s" % (runtime, ext))
        connect = list(r2r_cfg.get("connect") or ["tcp/127.0.0.1:7447"])
        # daemon only enters the cluster: the default closed group finds that the nodes of the other R2R clusters in the network are not drawn in.
        zenoh.open(json.dumps(zenoh_config(r2r_cfg)))
        self.zenoh = zenoh
        self.get_logger().info("Zenoh 已连接 %s（R2R key 前缀 %s）" % (connect, PUBSUB_PREFIX))

        reg = default_registry()
        mode = msgport.check_mode()
        self.mappings = []
        for i, spec in enumerate(maps):
            if spec["transport"] == "managed":
                continue
            from r2r.msg.registry import normalize_type_name
            tname = normalize_type_name(spec["type"])[0]
            ok, detail = check_type(tname, reg, get_package_share_directory)
            if not ok:
                self.get_logger().error("映射 %s <-> %s 已跳过: %s" % (spec["ros"], spec["r2r"], detail))
                continue
            try:
                get_message(tname)
            except Exception as e:  # noqa: BLE001
                self.get_logger().error("映射 %s 已跳过: ROS 侧无法加载 %s（%s）" % (spec["ros"], tname, e))
                continue
            m = Mapping(self, i, spec, Converter(tname, reg, mode), zenoh)
            self.mappings.append(m)
            self.get_logger().info("映射 [%s] ROS %s <-> R2R %s (%s, %s)" % (
                spec["direction"], spec["ros"], spec["r2r"], tname, detail[:19]))
        options = r2r_cfg.get("bridge_options", {})
        if any(options.values()) or any(m["transport"] == "managed" for m in maps):
            from .gateway import Gateway
            time_options = options.get("time")
            if isinstance(time_options, dict) and "use_sim_time" in time_options:
                from rclpy.parameter import Parameter
                self.set_parameters([Parameter("use_sim_time", value=time_options["use_sim_time"])])
            self.gateway = Gateway(self, zenoh, options, maps)
        if not self.mappings and self.gateway is None:
            raise RuntimeError("没有可用的映射（见上面的错误）")
        for m in self.mappings:
            m.start()
        period = float(self.get_parameter("stats_period_s").value)
        if period > 0:
            self.create_timer(period, self._log_stats)

    @staticmethod
    def _export_env(c):
        """r2r.msg / Zenoh extension module reading configuration from environmental variables, same as Worker"""
        os.environ.setdefault("R2R_NODE_UUID", "ros2_bridge")  # blob out-of-band path key node
        os.environ["R2R_TYPE_CHECK"] = str(c.get("type_check", "strict"))
        if c.get("key_file"):
            os.environ["R2R_KEY_FILE"] = os.path.expanduser(str(c["key_file"]))
        if c.get("msg_path"):
            os.environ["R2R_MSG_PATH"] = os.pathsep.join(os.path.expanduser(p) for p in c["msg_path"])
        if "blob_threshold_kb" in c:
            os.environ["R2R_BLOB_THRESHOLD_KB"] = str(int(c["blob_threshold_kb"]))
        os.environ["R2R_BLOB_FETCH_TIMEOUT_MS"] = str(c.get("blob_fetch_timeout_ms", 2000))

    def stats(self):
        return {m.label: m.stats() for m in self.mappings}

    def _log_stats(self):
        for label, s in self.stats().items():
            if s:
                self.get_logger().info("[%s] %s" % (label, json.dumps(s, sort_keys=True)))

    def shutdown(self):
        if self.gateway is not None:
            self.gateway.close()
            self.gateway = None
        for m in self.mappings:
            m.request_stop()
        for m in self.mappings:
            m.stop()
        try:
            if self.zenoh is not None:
                self.zenoh.close()
        except Exception:  # noqa: BLE001
            pass


def main(argv=None):
    rclpy.init(args=argv)
    node = None
    try:
        node = BridgeNode()
        threads = node.get_parameter("executor_threads").value
        if type(threads) is not int or threads < 1:
            raise ValueError("executor_threads must be a positive integer")
        executor = create_executor(threads)
        executor.add_node(node)
        try:
            executor.spin()
        finally:
            executor.shutdown(timeout_sec=5)
    except (KeyboardInterrupt, ExternalShutdownException):
        pass  # Ctrl-C / SIGTERM(launch stop) is normal exit
    except Exception as e:  # noqa: BLE001 - failed to start giving a line of reasons, not to dump.
        print("[ros2_r2r_bridge] 启动失败: %s" % e, file=sys.stderr, flush=True)
        return 1
    finally:
        if node is not None:
            node.shutdown()
            node.destroy_node()
        if rclpy.ok():
            rclpy.shutdown()
    return 0


if __name__ == "__main__":
    sys.exit(main())
