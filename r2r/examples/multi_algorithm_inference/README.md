# 多算法常驻推理原语包（模拟版）

**不改 R2R 核心，不实现巡检业务。**此工程提供 `R2R.Perception.Inference`，使用当前 `r2r.operation.v1` 常驻调用机制，接收算法对象列表，启动时一次加载所有模拟权重，再按每次请求选择算法。

**独立应用工程接入交接**：请先阅读 [EXTERNAL_APP_HANDOFF.md](EXTERNAL_APP_HANDOFF.md)。外部客户端在应用自己的工程里部署/维护，`client.py` 只是独立参考实现，不属于原语包。

三个示例算法是振动、温度、压力异常评分。权重只是包内 JSON 测试参数；推理是确定性公式 `min(1, abs(value-baseline)*scale)`，不是训练模型，不访问相机、GPU、网络模型或机器人。

## 文件

```text
multi_algorithm_inference/
├── primitives/python/R2R_Perception_Inference/
│   ├── __init__.py / primitive.py   # spec、READY、请求循环、结果、取消清理
│   ├── simulator.py                # 算法清单校验、加载、模拟后端
│   ├── assets/*_mock_weights.json   # 三组模拟权重
│   ├── r2r_package.yaml / README.md # 可独立分发的包清单与调用契约
├── config/node.yaml                # 独立端口与两个 Worker
├── config/manifest.yaml             # 声明原语能力
├── config/tasks.yaml                # 算法对象列表与 operations 编排
├── run.sh                          # 隔离本例状态的 daemon 启动器
├── client.py                       # 上层应用客户端，不是额外原语
└── tests/                          # 单元/操作循环测试、真实 daemon E2E
```

原语只依赖 Python 标准库和现有 R2R runtime。`client.py`、E2E 的 WebSocket 客户端需要 `python3 -m pip install -r requirements-client.txt`（建议在独立客户端 venv 安装）。

## 运行

以下命令从 `r2r/` 子仓目录执行：

```bash
./examples/multi_algorithm_inference/run.sh
```

启动器把工程恢复状态、机器标识及审计目录隔离到本例 `logs/`，不改默认 daemon 的工程配置。使用独立 Unix socket `/tmp/r2r_inference_example.sock`、WebSocket 31928 和 Zenoh 17447；不要同时启动两个本例。`config/node.yaml` 可按部署情况修改。

**本机源码构建的注意事项：**当前 `build/bin/r2r_worker` 实际加载 `/usr/local/lib/libpython3.10.so.1.0`，直接启动可能错误寻找系统 Python 标准库而报 `No module named math`。本机已验证使用以下命令修正；其它环境必须选择与 Worker ABI 对应的 Python 前缀，不能一律照抄 `/usr/local`：

```bash
R2R_INFERENCE_PYTHON_HOME=/usr/local ./examples/multi_algorithm_inference/run.sh
```

另一个终端启动服务并推理：

```bash
python3 examples/multi_algorithm_inference/client.py \
  --algorithms vibration temperature pressure \
  --vibration 4.2 --temperature 79 --pressure 5.1 \
  --site P-042 --route north-loop --sample sample-0001
```

预期：振动分数 0.85、温度 1.0，二者异常；压力分数 0.08，正常。结果始终带 `simulated=true`。

客户端默认结束它自己创建的任务会话，避免两个 Worker 被遗留服务占满；daemon 保持运行。若要同一组模型连续处理多个请求：

```bash
# 输出 session_id，保留模型服务
python3 examples/multi_algorithm_inference/client.py --keep-running
# 用输出的会话 ID（替换 sess_dyn_xxx），不重新加载权重
python3 examples/multi_algorithm_inference/client.py --session-id sess_dyn_xxx --action list_algorithms
python3 examples/multi_algorithm_inference/client.py --session-id sess_dyn_xxx --algorithms pressure --pressure 5.1
# 按会话停止；最后对启动器终端 Ctrl-C 停 daemon
./build/bin/r2r_cli cancel sess_dyn_xxx --socket /tmp/r2r_inference_example.sock
```

应用可直接导入 `InferenceClient`，按 `start → wait_ready → submit → wait_result → stop` 调用。不要重复创建多个服务会话而不释放；当前示例两个 Worker 分别由算法原语与内置 TaskService 占用。

该任务展开后的 `inference` 与 `r2r_task_service` 均为 `background` 步骤。会话在编译和派发后保持活动，`wait_ready()` 等待资源就绪，每次 `wait_result()` 仅等待对应请求完成，最后由 `stop()` 或 `cancel` 结束会话。`COMPILATION_COMPLETED` 是编译事件，不能作为服务就绪或推理完成的依据。

## 参数与请求

算法对象列表位于 `config/tasks.yaml` 的 `params.algorithms`。每项包含 `id`（调用名称）、`description`、`version`、`input_format`、`output_format`、`weights_asset`。路径相对**包目录**，不是 daemon cwd；运行时校验路径、权重结构和输入。嵌套对象字段由包校验，而不是声称 R2R spec 已有完整嵌套 schema 支持。

一次调用的 payload：

```json
{
  "action": "infer",
  "algorithm_ids": ["vibration", "temperature"],
  "observation": {
    "schema_version": "r2r.features.v1",
    "features": {"vibration_rms": 4.2, "temperature_c": 79.0}
  },
  "metadata": {"sample_id": "sample-1"}
}
```

省略 algorithm_ids 执行配置中的全部算法；`{"action":"list_algorithms"}` 查询算法、权重 SHA256 和累计推理计数。meta 原样附在结果，只是关联信息，不证明真实证据来源。

控制调用链：

```text
上层应用 client.py
 → daemon start_task / submit_goal / goal_status
 → 内置 TaskService（请求协调）
 → 现有 OperationEndpoint
 → 已加载模型的 InferenceEngine
 → 关联操作结果记录
 → session_report(include_business=true) → 客户端取得推理数据
```

当前成功请求的 `goal_status` 只有请求终态，**不包含推理数据**。客户端从操作记录分页读取结果，核对 request_id/operation_id/service_id/instance_id 与 applied 状态，不把“已接收”误作“已推理”。设置 daemon 本地 token 时，调用终端可通过环境变量 `R2R_DAEMON_TOKEN` 提供；不把密钥写在 task 或包里。

推理响应 `ok=true` 表示推理成功，`anomaly=true` 表示发现异常，这两者不矛盾。输入错误返回 `ok=false,error.code=INVALID_INPUT`，本条操作已完成校验，资源仍可用于后续请求；意外资源/程序/传输故障才走 FAULT。本客户端打印输入错误并以失败退出。

## 边界

- 同实例串行接单；一次请求的多算法也串行，不宣称 GPU 并发/资源隔离或每算法独立调度。
- 模拟版输入是小型数值特征 JSON，不实现图片/音频读取。格式名称是本包契约，不是自动注册的 ROS `.msg` 类型。真实大数据需对接 R2R 数据通道和后端适配器。
- current OperationEndpoint 的结果历史有 **256 条**上限，协调器也有容量限制；需要排空/换会话，不是无限运行的推理服务器。没有持久队列或 daemon 重启恢复保证。
- 传输超时不代表未执行；先查询原 session_id/request_id，不能盲目换 ID 重做。实例内重复 ID 去重不等于跨重启 exactly-once。
- daemon 当前 WebSocket 绑定所有网卡，Zenoh peer 可能发现其它节点；这是开发样例。共享网络部署前配置认证、集群隔离和访问控制，不直接暴露公网。

## 测试与打包

```bash
python3 -m unittest discover -s examples/multi_algorithm_inference/tests -v
# 本机真实 pack/install → daemon → Worker → 推理 → 结果回读
python3 examples/multi_algorithm_inference/tests/run_e2e.py --python-home /usr/local
# 已配置正确 Worker Python 环境的其它机器省略 --python-home
mkdir -p examples/multi_algorithm_inference/dist
./build/bin/r2r_cli pack examples/multi_algorithm_inference/primitives/python/R2R_Perception_Inference \
  --out examples/multi_algorithm_inference/dist/R2R_Perception_Inference.tar.gz
```

E2E 用临时目录、独立状态、随机端口和关闭网络发现的回环 Daemon，验证归档安装后的原语。生成 `logs/e2e-report.json`（不入 Git）。生产替换模型时，只需在 `simulator.py` 的加载/推理/close 处接真实后端，保留当前操作协议。

端到端测试可通过 `--build /path/to/build` 或 `R2R_TEST_BUILD` 选择同一构建目录中的 Daemon、CLI 和 Worker，默认使用 `build/`。测试覆盖常驻就绪、连续推理、请求重放与冲突、输入校验、模型复用和会话取消。
