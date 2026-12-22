# 受管 VLA 策略切换 mock

本例在同一流程中使用同一个 mock VLA 后端，先加载开门策略，再切换到咖啡策略，两次调用共用
同一个机器人配置。资源使用现有 `r2r.resource.v1` 包、JSON Loader 和 ResourceManager，
策略文件为可查看的小型 JSON，不包含真实模型权重。

从 R2R 源码根目录执行：

```bash
python3 examples/reception_workflow/managed/demo.py \
  --store /tmp/r2r-managed-normal.sqlite --request-key visit_001

python3 examples/reception_workflow/managed/demo.py \
  --store /tmp/r2r-managed-cancel.sqlite --mode confirmed-cancel

python3 examples/reception_workflow/managed/demo.py \
  --store /tmp/r2r-managed-unknown.sqlite --mode unconfirmed-cancel

python3 examples/reception_workflow/managed/demo.py \
  --store /tmp/r2r-managed-reconcile.sqlite --mode reconcile
```

- 默认模式完成两个动作，输出分别标明 `press_door` 和 `make_coffee`。两份 `resource_facts` 中 policy
  缓存键不同，robot 缓存键相同，全部结束后 `held_devices` 为空。
- `confirmed-cancel` 在第一个动作期间取消，后端确认停止后实例为 `CANCELLED`，不进入咖啡步骤。
- `unconfirmed-cancel` 模拟设备暂时无法确认停止，实例为 `NEEDS_ATTENTION`，输出取消当时保留的设备占用。
  脚本随后模拟设备独立完成，以便清理本次演示；工作流不会因为迟到完成而自动推进。
- `reconcile` 在相同未知路径上，等设备后续完成后显式核对旧实例，得到 `FAILED/RECONCILED_STOPPED`，
  不重做开门、不进入咖啡步骤。

每种模式建议使用独立状态库。相同 request key、相同定义与输入返回旧实例，方便验证去重；
需要新的业务执行时使用新的 request key。

文件组织：

- `workflow.yaml`：顺序调用与类型化输出。
- `capabilities.yaml`：统一输入输出契约。
- `bindings.yaml`：相同目标实现、同一机械臂、不同 policy 资源和相同 robot 配置。
- `resources/<名称>/1/resource.json`：独立可复用资源包，`bundle://` 相对描述文件定位。
- `demo.py`：三方法设备后端、资源目录和控制器注册、取消及核对示例。

只读查看执行事实：

```bash
python3 -m workflow calls RUN_ID --store /tmp/r2r-managed-normal.sqlite
python3 -m workflow devices --store /tmp/r2r-managed-normal.sqlite
python3 -m workflow events RUN_ID --store /tmp/r2r-managed-normal.sqlite
```

mock 后端自行声明已停止。接真实设备时，必须由设备控制器确认状态，并在设备命令入口校验授权，
接入契约和生命周期见 [受管动作开发](../../../workflow/MANAGED_ACTIONS.md)。
