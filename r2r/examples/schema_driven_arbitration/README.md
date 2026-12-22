# 服务契约驱动的饮品仲裁

本例将对话点单和外部按钮点单接到同一个常驻服务。原语作者在 `request_schema` 中描述一次调用所需的数据，任务作者只需选择仲裁器和服务，R2R 自动向仲裁器提供参数契约，并将选出的参数传给服务。订单由 Mock 原语登记，返回模拟回执。

## 文件与职责

| 文件 | 职责 |
| --- | --- |
| [tasks.yaml](tasks.yaml) | 推荐配置，服务意图省略重复的 `slots` 和 `request` |
| [tasks.explicit.yaml](tasks.explicit.yaml) | 等价的显式参数与请求映射，用于改名、固定值或定制转换 |
| [primitives/R2R_Acme_ReceptionArbiter.py](primitives/R2R_Acme_ReceptionArbiter.py) | 继承 `r2r.Arbitrator`，复用模型调用、上下文协议和文本流输出 |
| [primitives/R2R_Acme_DrinkOrder.py](primitives/R2R_Acme_DrinkOrder.py) | 声明订单请求契约，在 `serve(request, context)` 中登记订单 |
| [interaction.json](interaction.json) | 外部应用身份、端口权限、任务路由与部署状态路径 |
| [client.py](client.py) | 显式向 `dialogue` 提交文本，查询状态和公开回复 |
| [external_order.py](external_order.py) | 向 `drink_orders` 点单并按游标读取新增回执 |

## 任务绑定

```yaml
arbitrators:
  reception:
    primitive: R2R.Acme.ReceptionArbiter@0.1.0
    params:
      model:
        endpoint: https://model.example/v1/chat/completions
        model: your-arbitration-model
        api_key_env: ROBOT_MODEL_API_KEY
        stream: true
services:
  drinks:
    primitive: R2R.Acme.DrinkOrder@0.1.0
steps:
- step_id: order_drink
  description: 登记访客选择的饮品订单
  arbiter: reception
  service: drinks
```

此片段属于 `graph_version: 2` 任务，完整文件还包含公开数据源与外部事件绑定。`arbiter: reception` 指向本作用域的命名仲裁器，意图名默认为 `order_drink`。模型连接属于原语初始化参数 `params.model`；如果仲裁绑定通过 `service: brain` 引用常驻服务，则模型参数放在 `services.brain.params.model`。

运行时在编译阶段读取 `drinks` 对应原语的完整 `request_schema`，将它作为 `order_drink` 的参数契约。模型收到 `beverage` 的枚举、说明、必填规则，以及 `quantity` 的整数类型、范围和默认值。用户说“两杯咖啡”时，仲裁器可返回 `{"beverage":"coffee","quantity":2}`，R2R 将该业务对象作为 `request` 传给 `DrinkOrder.serve()`。省略数量时补为 `1`，原语直接读取 `request["quantity"]`。

自动推导适用于图版本 2 中直接调用服务的意图入口，要求服务原语或组合服务声明对象型 `request_schema`，入口同时省略 `slots` 和 `request`。默认值、可选字段、嵌套约束及 `additionalProperties` 按完整契约保留。显式提供任一字段时沿用显式语义，适合任务自定义映射；多步子流程仍自行配置内部数据流。推导结果只进入编译产物，原任务 YAML 保持精简。

## 内外部数据流

```text
用户文本 → dialogue → reception → order_drink → drinks.serve(request, context)
按钮点单 → drink_orders → drinks.on_event → 同一服务队列 → order_receipts
```

`dialogue` 使用标准 `r2r_msgs/msg/Prompt`，数据为 `{"text":"两杯咖啡"}`，通过 `target: arbitrators.reception` 进入仲裁。R2R 汇总当前活动、历史上下文和可用能力，模型只负责作出决定，执行、取消与恢复由运行时处理。模型启用流式输出后，公开文本通过交互端点的输出事件异步返回，可由外部程序转交 TTS。

按钮点单使用 `std_msgs/msg/String`，输入 `{"data":"coffee"}`。服务的 `on_event.request.beverage: ${data_sources.drink_orders}` 根据标准消息类型提取字符串，形成 `{"beverage":"coffee"}` 后进入同一请求队列。事件请求的具名参数可以对 `Bool`、`String` 这类只含一个原始类型 `data` 字段的消息省略 `.data`。这一路直接调用服务，无需模型判断。

只有事件触发的成功调用通过 `publish.source: order_receipts` 发布回执。通过仲裁意图进行的普通步骤调用沿步骤结果返回，供运行时和后续仲裁使用。事件回执的业务对象位于 `read("order_receipts")` 返回记录的 `message["data"]["receipt"]`；公开仲裁文本位于 `read("reply")` 中标准 Json 消息的 `message["data"]["json"]`，客户端按各自声明的类型解码。

外部程序通过授权 token 和端口名称访问。此例有两个文本类输入，故使用 `write("dialogue", ...)` 或 `write("drink_orders", ...)` 明确目标。输入接纳回执代表进入队列，业务结果通过输出或管理事件确认。输入 ID 用于去重；并发业务应在消息契约中加入业务关联 ID。`external_order.py` 演示同一身份一次只挂起一笔订单，并检查输出游标的覆盖标记。

服务在进入处理函数前拒绝不符合契约的请求，并保留原实例以继续接收后续请求。例如 `tea` 不在枚举内，本次事件产生 `COMPOSITION_EVENT_FAILED`，会话保持 `RUNNING`；随后合法订单继续复用原来的 `load_id`。处理函数内部异常继续采用既有服务故障策略。

## 接入流程

1. 将本目录两个 Python 原语安装到目标工程的原语目录，在节点 manifest 中发布对应能力。安装入口、能力发现和版本规则沿用普通原语。
2. 修改 `tasks.yaml` 的模型地址、名称与凭据环境变量名，在执行节点的 Worker 环境中提供凭据，然后通过 `r2r_cli task load <tasks.yaml路径>` 加载任务。当前仲裁默认超时为 5000 ms，模型默认请求超时为 2000 ms，可按部署时延调整。
3. 调整 `interaction.json` 的 Daemon socket 和本机状态路径，运行 `python3 -m r2r.interaction_gateway --config <interaction.json路径>`。网关管理交互会话。
4. 以同一操作系统用户执行 `r2r_cli interaction token drink_app --config <interaction.json路径>` 查询应用令牌，并设置客户端环境变量 `R2R_APP_TOKEN`。令牌与模型凭据分别管理。
5. 运行 `python3 examples/schema_driven_arbitration/client.py` 进行对话，或运行 `python3 examples/schema_driven_arbitration/external_order.py coffee --message-id order-001` 模拟按钮点单。以上命令在 `r2r` 仓库目录运行。

在 Studio 中选择“契约仲裁 · 饮品点单”示例，或导入 `tasks.yaml`。选择 `order_drink` 可查看自动推导的字段、必填规则、枚举、默认值和完整 Schema；选择 `reception` 可编辑模型参数。引用服务的仲裁器会修改实际服务拥有者的 `params.model`。导出继续保留省略的配置，查看预览不会写入重复映射。

## 多步骤服务

`tasks.composed.yaml` 将公共 `drinks` 服务替换为两个内部步骤：`normalize` 使用接待 Mock 文本原语整理饮品名称，`create_order` 调用 `order_backend` 登记订单。安装本目录两个原语后，还需安装 `examples/reception_arbitration/primitives/R2R_Mock_Reception_Text.py`。修改交互配置中的任务 ID 为 `drink_reception_composed`，其他端口和客户端保持一致。

公共 `request_schema` 放在组合服务上。内部使用 `${request.beverage}`、`${request.quantity}` 读取输入，并通过 `${steps.normalize.result.text}` 自动建立执行依赖；`result.receipt` 将内部订单结果作为服务公开结果。`order_drink` 继续只写 `arbiter: reception` 与 `service: drinks`，不重复声明参数。对话和按钮使用同一条内部流程，按钮路径的回执由 `publish` 发布。

Studio 的“服务契约仲裁 · 多步骤饮品服务”可直接打开该配置。命令行生成对应结构的方法见 [原语类型与脚手架](../../../docs/developer-guide/primitives/scaffolding.md)。

## 自动化验证

在 `r2r` 仓库目录执行本地单元测试：

```bash
PYTHONPATH="$PWD/python_sdk:$PWD/examples/schema_driven_arbitration/primitives:$PWD/examples/schema_driven_arbitration" \
  python3 -m unittest discover -s examples/schema_driven_arbitration/tests -p 'test_*order*.py' -v
PYTHONPATH="$PWD/python_sdk:$PWD/examples/schema_driven_arbitration/primitives" \
  python3 -m unittest discover -s examples/schema_driven_arbitration/tests -p test_reception_arbiter.py -v
```

已有 Daemon 和 Worker 构建时，运行真实调度端到端测试：

```bash
R2R_TEST_BUILD="$PWD/build" R2R_TEST_PYTHON_HOME=/usr/local \
  python3 examples/schema_driven_arbitration/tests/test_e2e.py
# 或 ctest --test-dir build -R '^schema_driven_arbitration_e2e$' --output-on-failure
```

`R2R_TEST_PYTHON_HOME` 选择与构建匹配的 Worker Python 安装。测试启动本地 Daemon、6 个 Worker、HTTP 网关和模型 Mock，覆盖精简配置、显式配置、仲裁器引用已有服务、多步骤组合服务、内外部共享实例、默认值、去重、模型调用边界、非法请求隔离及后续恢复。报告默认写入 `build/test-results/schema-driven-arbitration/`，可用 `R2R_TEST_OUTPUT` 指定目录。模型 Mock 用于确定性验证接口和调度；在线模型质量与实际机器人动作另行测试。

请求契约规范见 [公共 SDK API](../../docs/developer/api.md)；交互端口和凭据见 [交互端点](../../../docs/developer-guide/tasks/interaction-endpoint.md)。
