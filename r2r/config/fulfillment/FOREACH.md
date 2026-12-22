# 有界 foreach：一次任务处理一个冻结批次

状态：第一阶段实现。**单节点、单组、顺序执行；机器人/VLA仍是显式模拟后端。**
两设备交接属于第二阶段，本次没有解除角色限制或宣称多节点验收通过。

## 只新增一种配置

在普通steps中放一个有step_id的foreach组：

```yaml
- step_id: collect
  timeout_ms: 120000
  foreach:
    from: task_goal
    steps:
      - step_id: ready
        action: R2R.FC.Joint.Control
        inputs: {joints: joint_states, goal: task_goal}
        params: {pose: transport, wait_for_goal: true}
      - step_id: navigate
        action: R2R.FC.Navigation.MoveTo
        waits: {start: ready}
        inputs: {joints: joint_states, goal: task_goal}
        params: {goal_mode: stream}
      # 抓取 → Milestone → 放入容器 → Milestone → 收臂
      # 完整步骤见 foreach-tasks.yaml，不需要开发者手工复制N次。

- step_id: navigate_handoff
  action: R2R.FC.Navigation.MoveTo
  waits: {start: collect}
  inputs: {joints: joint_states}
  params: {target: handoff}
```

完整配置为 `foreach-tasks.yaml`。组前是目标/相机/关节三个background生产者。
组内第一步没有waits，其他步骤等前一个局部step；组后按普通waits.start等collect。
这不是原step.loop的别名，也没有任意回边/表达式语言。

## 目标批次

WebSocket认证和session绑定不变，foreach启动时框架自动将目标入口置为批次接收模式；
客户端ready响应的accepts为submit_batch。普通单次task仍接收submit_goal。

```json
{
  "type": "submit_batch",
  "session_id": "从ready响应获取",
  "request_id": "batch-001",
  "items": [
    {
      "instruction": "收集瓶装水",
      "target": "一瓶瓶装水",
      "navigation_target": "shelf_water",
      "arm": "right",
      "pack_target": "onboard_box",
      "placement": "bottom_left",
      "quantity": 2
    },
    {
      "instruction": "收集盒装商品",
      "target": "一个盒装商品",
      "navigation_target": "shelf_box",
      "arm": "left",
      "pack_target": "onboard_box",
      "placement": "bottom_right"
    }
  ]
}
```

数量默认1，必须是正整数。入口确定性展开为三个item，两个相同SKU不会合并。
最多16个item，空列表、超限、未知目标/位置组合拒绝。规范化批次快照最大64KiB。
同请求/内容重发幂等；同ID改内容conflict，新ID为busy，不能在本批执行中追加。

`fc.goal_batch.v1`保存session/request/revision=1、接受时间、规范化items与摘要。
框架派生`fc.item_goal.v1`，每轮有独立group_id/item_index/request_id/goal_sha256。
同一个item的动作和Milestone使用同一份目标，不读取原始批次的“最新元素”。

### item如何提供给原语

为减少通道和长期Worker，第一阶段没有为每个item再启动一个目标发布原语。
批次从已有Stream进入C++协调方，item目标由框架绑定到执行上下文；`fc_goal.read_goal`
统一读取这一绑定，原语仍使用同一个读取接口。图像、关节数据继续是Stream。

task里保留`inputs.goal: task_goal`，声明目标来源并供编译校验；具体item执行时不再订阅
整个批次队列，避免不用的重复快照积压。内部`__foreach_goal/__goal_kind`由框架生成，
用户/LLM不能填写；公开校验与普通执行入口都会拒绝伪造字段。

## 运行时实际做了什么

1. `validate_plan`、命名task、动态inject和warmup共用foreach解析/展开逻辑。
2. 执行时登记未完成的逻辑组，预编译一轮模板形状以校验能力并建立稳定Stream主题。
   只启动三个background，不执行示例item或任何有限物理动作。
3. C++协调线程从目标Stream接收第一份合法批次，冻结并校验session/摘要。
4. **收到批次后才在运行时一次性展开有界执行图**，每轮独立ID，前轮末步连到后轮首步。
   下游collect依赖内部解析到最后一轮末步；用户不需要知道生成的ID。
5. 复用已启动生产者，不重新开相机/关节/WebSocket。执行普通DAG，必要的Milestone包含在轮内。
6. 按唯一物理步骤终态记录进度，不按重复通知计数。循环组成功一次，完整后续链路成功后
   session才COMPLETED；等待输入、图展开期间不能因当前叶子集合为空提前完成。
7. 首轮/中间轮失败或取消时取消pending步骤，后续轮虽然已有等待节点，但**不会执行**。

这是在C++运行时内接收目标和展开，不是Python演示脚本提前把循环写成N份。
为保持改动小，本版本一次物化所有有界迭代，而不是每结束一轮再动态追加图节点。
协调线程不占Python Worker，结束后回收；控制快照订阅随本任务解除。

## 默认边界

- 只支持一个foreach组，组体1..8个有限步骤、最多16个item，体内和组后的依赖均为线性链。
- 禁止嵌套、并行、无限循环、执行中增加item、role/race/loop/retry/reinject等组合。
- 组前只允许无依赖的background生产者；首版所有端口必须是Stream，不支持Blob输出转发。
- 单节点执行，foreach需要空闲协调方；运行期间拒绝其他任务派发，不是多任务硬件租约。
- 组timeout_ms默认120000、上限300000，覆盖从等待输入到整个后续链路完成的时间。
  各有限动作未指定timeout_ms时使用30000；模型/图像上下文仍有各自超时。
- 使用稳定的同session Zenoh主题连接长期生产者；foreach模式暂不使用按消费者关联的SHM旁路。
- 不接受runtime_params覆盖，防止未验证的参数改变循环输入或目标绑定。
- 组后的步骤不能读取“当前item”，只用固定配置；批次交接数据接口留待第二阶段。
- 错误/取消停止后续动作，不自动补抓；没有跨进程崩溃恢复。断点续跑需另行设计。
- 模拟器可按item顺序收集多个物件，但重复SKU的物理摆放/容量/稳定性未实机验证。

## 复现

从运行时子仓目录：

```bash
/usr/bin/cmake -S . -B build-e2e
/usr/bin/cmake --build build-e2e --target r2r_daemon r2r_worker test_foreach_plan test_milestone_plan -j4
/usr/bin/ctest --test-dir build-e2e -R '^(foreach_plan|milestone_plan)$' --output-on-failure
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_foreach.py \
  --report-dir ../test_reports/2026-09-15_foreach/new-run
```

驱动需要websockets==12.0与PyYAML，与单目标样例相同。测试自动创建隔离状态/端口/进程组，
通过WebSocket在任务启动后提交批次，使用模拟相机/控制/VLA及外部评估替身。
循环本身、session、Worker、网络和Stream真实执行；不是实机验收。

## 日志

组使用原step_id（例collect），可见FOREACH_WAITING、RUNNING、FOREACH_ITEM_COMPLETED，
以及成功时的COMPLETED。物理步骤形如`fe_collect_0_grasp`；其Milestone仍用逻辑物理步骤
ID，内部action使用现有`__ms_action_`前缀。COMPILATION_COMPLETED记录每步的group/item归属。
整体停止时以SESSION_FAILED/SESSION_CANCELLED为准，不从残留background日志推断任务失败。

### 手动提交多个目标

可直接使用foreach-node.yaml（socket为/tmp/r2r-foreach.sock），显式run一次fc_foreach_collect。
原有send_goal.py会依据WebSocket ready.accepts选择单目标或批次协议：

```bash
# 同一种商品两件
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 config/fulfillment/send_goal.py \
  --target '一瓶瓶装水' --quantity 2
# 多种商品，文件内容形如下面的YAML列表
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 config/fulfillment/send_goal.py --batch /tmp/items.yaml
```

```yaml
- target: 一瓶瓶装水
  quantity: 2
- target: 一个盒装商品
  quantity: 1
```

客户端从goal配置补齐允许的站点/手臂/箱位组合，令牌仍只从FC_GOAL_TOKEN环境变量读取。

使用前按单目标README设置FC_GOAL_CONFIG、FC_ROBOT_CONFIG、FC_GOAL_TOKEN、Worker环境与
全局Milestone模型配置。单目标和foreach演示共用目标输入端口，不能同时启动两个演示。
