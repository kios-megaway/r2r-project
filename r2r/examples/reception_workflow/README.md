# 迎宾工作流 mock

本示例在 R2R 0.7 工作流基础层上运行完整迎宾顺序，能力均为模拟替身。它不会驱动机器人、
加载 VLA 权重或自动检测访客。一次输入代表一个已被上层接纳的访客。

从 R2R 源码根目录运行：

```bash
python3 -m workflow validate examples/reception_workflow/reception.yaml \
  --capabilities examples/reception_workflow/capabilities.yaml \
  --bindings examples/reception_workflow/mock-bindings.yaml \
  --subflow examples/reception_workflow/coffee-service.yaml \
  --subflow examples/reception_workflow/beverage-service.yaml

python3 -m workflow run examples/reception_workflow/reception.yaml --mock \
  --capabilities examples/reception_workflow/capabilities.yaml \
  --bindings examples/reception_workflow/mock-bindings.yaml \
  --subflow examples/reception_workflow/coffee-service.yaml \
  --subflow examples/reception_workflow/beverage-service.yaml \
  --input examples/reception_workflow/input-coffee.json \
  --request-key demo_coffee_001 --store /tmp/r2r-reception-070.sqlite

python3 -m workflow list --store /tmp/r2r-reception-070.sqlite
python3 -m workflow events RUN_ID --store /tmp/r2r-reception-070.sqlite
```

将输入换成 `input-beverage.json`、`input-none.json` 或 `input-unclear.json`，并使用新的
request key，可验证取饮料、不需要饮品和未明确选择的分支。同一个 key 和相同输入返回已有实例；
修改输入仍用旧 key 会报冲突。

`unclear` 在本例仅调用一次澄清 mock 后继续参观，不会伪造咖啡/饮料选择。
第二批的事件驱动示例已补充再次回答、离开和超时路径，见下文。

- `reception.yaml`：主流程，业务顺序和饮品条件。
- `coffee-service.yaml`、`beverage-service.yaml`：独立输入输出契约的子流程。
- `capabilities.yaml`：能力类型目录。
- `mock-bindings.yaml`：模拟结果和技能资源标识展示。
- `inspection.yaml`：巡检路径，用相同控制节点验证领域复用。

实际传感器事件接入、访客排队策略、设备授权、VLA 加载和硬件定向中断仍属后续开发范围。
具体开发流程、适配接口和持久化限制见 [工作流手册](../../workflow/README.md)。


## 事件驱动的第二批示例

新增 `reception-events.yaml` 将门状态、访客跟随、饮品回答和访客离开作为独立事件。
`drink-dialogue.yaml` 最多澄清三次，`inspection-events.yaml` 遍历有限巡检点，并在每个点汇总导航和观察结果。
这些示例继续使用隔离的 mock 能力，事件来源由下面的脚本模拟，不占用原语 Worker。

从源码根目录执行：

```bash
# 先回答“不明确”，再次回答咖啡；重复到达复用原实例，第二位访客收到 BUSY。
python3 examples/reception_workflow/run_events.py \
  --store /tmp/r2r-events-070.sqlite --request-key coffee_visit --drink coffee --clarify-first

# 取饮料 / 不需要饮品。
python3 examples/reception_workflow/run_events.py \
  --store /tmp/r2r-events-070.sqlite --request-key beverage_visit --drink beverage
python3 examples/reception_workflow/run_events.py \
  --store /tmp/r2r-events-070.sqlite --request-key none_visit --drink none

# 询问饮品时访客离开，结束服务作用域，不进入饮品和参观步骤。
python3 examples/reception_workflow/run_events.py \
  --store /tmp/r2r-events-070.sqlite --request-key departed_visit --depart

# 两个有限巡检点，使用同一引擎和节点类型。
python3 examples/reception_workflow/run_events.py \
  --store /tmp/r2r-events-070.sqlite --request-key inspection_visit --inspection
```

`--drink unclear` 验证三次不明确后的 `LOOP_EXHAUSTED`；`--timeout` 验证未收到回答的 `WAIT_TIMEOUT`，
两者均以失败状态结束，命令返回码为 1。`--timeout` 使用 0.05 秒回答期限，期限写入编译 revision。
这些失败路径不制作饮品、不进入参观阶段，也不会发起自动重试。

`event-capabilities.yaml` 和 `event-bindings.yaml` 是独立目录与绑定，原有静态分支示例保持可运行。
实际到达事件源应使用一次来访的稳定 ID 作为 `dedup_key`，不能将每个摄像头帧 ID 当作新来访。
本批入口在忙碌时明确拒绝第二位访客，尚未实现自动候客队列。

可通过 `python3 -m workflow events RUN_ID --store ...` 查询等待、接收、中断、分支选择和循环轮次。
此脚本负责模拟事件源；workflow 本身仍由通用执行器推进。


## 受管动作与资源切换

第三批新增 [managed 示例](managed/README.md)，使用固定版本的策略资源和共享机器人配置，
演示设备占用、定向停止确认、未知结果保留及显式核对。该示例同样只执行 mock，不连接实际机器人。


通过真实 Daemon 和独立 Python Worker 运行策略切换，见
[服务接入示例](service/README.md)。模板和协议见
[Workflow 服务开发](../../workflow/SERVICE.md)。
