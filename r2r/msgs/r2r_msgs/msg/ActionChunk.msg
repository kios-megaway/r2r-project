# Action block (VLA output): horizon step x dofD, line order
std_msgs/Header header
string[] joint_names  # @r2r.shape robot.joints
uint32 horizon
float64 dt            # @r2r.unit s  @r2r.range [0, 10]
float64[] actions     # 长度 = horizon * len(joint_names)
