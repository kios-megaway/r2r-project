import time
import r2r
from r2r import R2RPrimitiveBase
from r2r.msg import geometry_msgs

@r2r.primitive(name="R2R.Demo.TwistPub", cost=0.1, spec={
    "summary": "自由 topic 发布 geometry_msgs/Twist", "args": [
        {"name": "topic", "type": "string", "default": "demo/cmd_vel"},
        {"name": "wrong", "type": "bool", "default": False, "summary": "混发一条 Pose 验证订阅端拦截"}],
    "inputs": [], "outputs": [], "waits": [], "emits": []}, version="0.1.0", author="R2R Team")
class R2R_Demo_TwistPub(R2RPrimitiveBase):
    def execute(self):
        topic = self.params.get("topic", "demo/cmd_vel")
        time.sleep(1.5)
        for i in range(5):
            if self.params.get("wrong") and i == 2:
                self.publish(topic, geometry_msgs.Pose())
            else:
                self.publish(topic, geometry_msgs.Twist(linear=geometry_msgs.Vector3(x=float(i))))
            time.sleep(0.1)
        return self.create_result(True, "published")
