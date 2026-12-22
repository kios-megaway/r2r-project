# VLA 输出动作命令，Milestone 仍属于 VLA

2026-09-15。已在 `tasks.yaml` 单目标模拟样例中接入。**没有接入真实关节驱动或真实VLA模型。**

## 职责

```text
相机 / 关节状态 / 用户目标
         ↓
VLA.Grasp / VLA.Pack ── commands Stream ──→ 常驻 Joint.Control
         ↑                                      │
         └────────── feedback Stream ────────────┘
         │ 收到本次命令的完成反馈后，VLA行为完成
         ↓
本 VLA step 的 Milestone
         │ PASS
         ↓
下一个业务步骤
```

VLA 输出预测不代表操作结束。当前模拟 VLA 生成一条有界轨迹命令，等待匹配的控制反馈后
才返回成功；后续可以在此生命周期内实现多次预测/反馈循环，不要把每次预测当成step成功。
Milestone **不移到 joint_controller**，仍配置在 grasp/pack。

## 实际连线

- grasp.outputs.commands → `grasp_joint_commands` → joint_controller.inputs.grasp_commands。
- pack.outputs.commands → `pack_joint_commands` → joint_controller.inputs.pack_commands。
- joint_controller.outputs.feedback → `joint_feedback` → grasp/pack.inputs.feedback。
- joint_controller 是独立启动的 background 服务，没有 waits.start: grasp，否则会因
  VLA等待反馈而死锁。它收到有效关节状态并初始化后持续发布本实例READY。
- ready/retract仍使用同一Joint.Control能力的`control_mode: pose`做有限收臂，不接命令流。

默认 VLA `execution_mode: joint_stream`；Joint.Control 的 `control_mode: stream` 处理
命令。历史 foreach 样例显式标记 `legacy_direct`，保留原实验行为，因为该版本组体不允许
outputs且尚未迁移命令流。不要把legacy路径当作推荐的实机控制方案。

## 命令契约与执行归属

命令是 JSON Stream，`fc.joint_command.v1` 包含：

- 当前session、robot_id、controller_id与初始化epoch。
- producer_step、唯一command_id、目标快照和摘要。
- 创建时间/过期时间、kind=grasp/pack。
- 固定joint_names顺序、trajectory数组、每点time_from_start_ms/positions/gripper。
- 全命令command_sha256绑定字节语义，不宣称摘要可以替代来源鉴权。

控制器检查session/设备/实例、端口对应的动作种类、摘要、过期、关节顺序、数组长度、
数值有限/模拟范围、时间递增和最终夹爪动作。仅控制器进程调用模拟执行接口并更新状态。
模拟器最终关节位置取命令中的预测值，而不是由VLA进程直接改状态。

当前轨迹是合成的模拟目标，不是经过实机校准的关节角；simulator只验证并执行最终状态
与模拟业务转移，不实现真实多点插补/动力学/碰撞检测。实机适配必须另行验证控制周期、
限制和终态确认，不能切mode=real冒充已经可用。

## 完成、去重和失败

反馈`fc.joint_feedback.v1`携带同一session/controller epoch/producer/command/goal摘要，
终态为COMPLETED/FAILED/CANCELLED，并包含完成时间和最终positions。

- VLA必须收到完全匹配且最终positions一致的COMPLETED，才能报告本次VLA操作完成。
- 默认控制等待5秒，可用control_timeout_ms限制，范围1..30000ms。
- 启动信号不是READY；只在收到所选controller实例READY后才生成命令。
- 同一command重复发送只是补发同一条命令，控制器精确比较并重放原反馈，**不重复执行**。
  冲突内容拒绝；本实例历史最多256条，不自动淘汰去重记录。
- 结果丢失导致VLA有界失败，不新建一个command来重抓；已经发生的物理/模拟动作不自动回滚。
- 错session/实例/哈希/端口、过期和非法位置命令不执行。错误/取消保留反馈或拒绝审计，
  不默认为成功。任务取消经现有取消通道处理，并不保证真实硬件瞬时停止。
- 控制器在命令执行后写joint_command_result；VLA确认后写vla_operation_completed；
  可据此与Milestone.started/finished时序独立核验。

## Milestone 编译支持变化

此前所有带Milestone步骤一律禁止outputs；本轮仅放开**已声明的Stream outputs**：
它们留在内部action上，gate不伪造输出转发。实时输出可以在校验前送达关节控制服务，
因此每个消费者必须独立启动且background，不能等待该VLA结束后才开始消费。

图像仍是已有相机Stream，Blob/RPC输出转发仍拒绝。下游普通`waits.start: grasp`仍等待
逻辑step（含Milestone）通过，不是等待原始命令产生。

## 文件

- `primitives/python/R2R_FC_VLA_Grasp.py`、`R2R_FC_VLA_Pack.py`：预测与反馈等待入口。
- `primitives/python/R2R_FC_Joint_Control.py`：姿态模式/常驻Stream模式。
- `r2r_core/python_runtime/fc_joint_stream.py`：命令校验、实例去重与模拟控制执行。
- `r2r_core/src/collab/milestone_plan.cpp`：有限Milestone实时Stream输出支持。
- `config/fulfillment/tasks.yaml`：10个步骤的单目标例子，新增1个常驻joint_controller。

模型API与凭据仍沿用节点全局配置。本轮没有把前置仓迁移为常驻OperationService请求系统；
当前是在已有有限VLA业务step内等待控制完成，操作层常驻样例仍单独保留。
