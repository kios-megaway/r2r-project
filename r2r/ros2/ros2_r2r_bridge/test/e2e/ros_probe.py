"""ROS side probe: Continuous /ros_twist (5Hz) and /ros_tensor (1 per second 4MB) recorded received
/r2r_twist /r2r_tensor /loop, drop it every second to argv[1]."""
import hashlib, json, sys, time
import rclpy
from rclpy.node import Node
from rclpy.qos import QoSProfile
from geometry_msgs.msg import Twist
from r2r_msgs.msg import Tensor


class Probe(Node):
    def __init__(self, out):
        super().__init__("bridge_probe")
        self.out = out
        self.rec = {"r2r_twist": [], "r2r_tensor": [], "loop": [], "ros_tensor_sent": [], "ros_twist_sent": 0}
        q = QoSProfile(depth=20)
        self.create_subscription(Twist, "/r2r_twist", lambda m: self.rec["r2r_twist"].append(m.linear.x), q)
        self.create_subscription(Twist, "/loop", lambda m: self.rec["loop"].append(m.linear.x), q)
        self.create_subscription(Tensor, "/r2r_tensor", self._tensor, q)
        self.tw = self.create_publisher(Twist, "/ros_twist", q)
        self.tn = self.create_publisher(Tensor, "/ros_tensor", q)
        self.i = 0
        self.k = 0
        self.create_timer(0.2, self._pub_twist)
        self.create_timer(1.0, self._pub_tensor)
        self.create_timer(1.0, self._dump)

    def _tensor(self, m):
        d = bytes(m.data)
        self.rec["r2r_tensor"].append({"len": len(d), "sha": hashlib.sha256(d).hexdigest()[:16]})

    def _pub_twist(self):
        m = Twist()
        m.linear.x = float(self.i)
        self.i += 1
        self.tw.publish(m)
        self.rec["ros_twist_sent"] = self.i

    def _pub_tensor(self):
        data = bytes([(self.k * 13 + j) & 0xFF for j in range(256)]) * (4194304 // 256)
        self.k += 1
        self.tn.publish(Tensor(dtype="uint8", shape=[len(data)], strides=[1], data=data))
        self.rec["ros_tensor_sent"].append(hashlib.sha256(data).hexdigest()[:16])

    def _dump(self):
        json.dump(self.rec, open(self.out, "w"))


rclpy.init()
p = Probe(sys.argv[1])
t_end = time.time() + float(sys.argv[2])
while rclpy.ok() and time.time() < t_end:
    rclpy.spin_once(p, timeout_sec=0.1)
p._dump()
