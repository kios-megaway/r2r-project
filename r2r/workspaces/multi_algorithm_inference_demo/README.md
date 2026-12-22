# R2R 多算法推理工作区（YOLOv8 真实推理 + 显式模拟回归）

这是一个可以自己运行的**独立 R2R 工程**。`project.yaml`、节点配置、Manifest、任务定义和完整原语包均在本目录中；它不依赖另一个示例工程的包路径。包含 `yolov8_detection` 真实 YOLOv8n ONNX CPU 推理 task，以及原有 `multi_algorithm_inference` 数值模拟 task。两种后端明确区分；真实模型不表示输入来自现场摄像头。

## 可选模型资源

开源源码包只包含模拟参数、模型适配代码和资源来源记录。真实 ONNX 权重与样例图片需按 `assets/*provenance.json` 记录自行准备，并遵循相邻的 AGPL-3.0 许可。下文的真实模型路径描述资源准备完成后的本地环境；首次运行可使用 `multi_algorithm_inference` 模拟任务。

## YOLOv8 实际模型（2026-10-22）

- 推理原语 `R2R.Perception.Inference` 为 0.2.0；operations 协议仍为 `r2r.operation.v1`，runtime API 为 0.3.0。
- `config/tasks.yaml` 中的 `yolov8_detection` 包含 person 与 bus 两个过滤器，共用真实 ONNX 会话；旧默认 task 保留模拟回归用途。
- 权重位于原语包 `assets/yolov8n.onnx`，SHA256：`bd80d0824e34352205327a99a7571162c01d699f349e2d1e1f523d11656b0551`。源权重、导出参数和许可证见同目录 provenance JSON / AGPL-3.0 文件。
- 依赖：ONNX Runtime 1.20.1、ONNX 1.17.0、NumPy 1.26.4、Pillow 11.1.0。LincoNav x86 0.5.0 插件已离线打包这些依赖及 CPython/ROS/R2R，无需机器人上 pip 安装；**直接运行本工作区则须自行配齐 Worker 的 Python 环境**。
- 输入 `linconav.image-inline.v1`，JPEG/PNG 原始字节不超过 24 KiB，字段为 `schema_version`、`mime`、`image_base64`、`sha256`。`assets/bus-320.jpg` 检出 3 人 / 1 公交车，模型结果 `simulated=false`。
- 本工作区 `demo_client.py` 仍是数值特征模拟客户端，不是图片客户端。真实图片/下发/切换/回滚/结果上报验收入口是 LincoNav 的 `scripts/check_yolov8_pipeline.sh`，对应 `docs/v2/27-YOLOv8真实算法全链路回归与部署.md`。
- 随包启动器使用隔离状态、回环绑定、显式 Worker 回连、禁用自动发现，不加入宿主其他 R2R 节点，不读取宿主 token，日志落在插件 `private/log/r2r/`。

## 目录

```text
multi_algorithm_inference_demo/
├── project.yaml                       # 工程索引
├── config/
│   ├── node.yaml                      # 独立 daemon/socket/端口、Worker 池
│   ├── manifest.yaml                  # 声明 R2R.Perception.Inference 能力
│   └── tasks.yaml                     # 三个算法、包内模拟权重与 operations 任务
├── primitives/python/R2R_Perception_Inference/
│   ├── primitive.py / simulator.py    # 常驻原语与模拟后端
│   ├── assets/*.json                  # 模拟权重（随包分发）
│   ├── __init__.py / r2r_package.yaml
│   └── README.md                      # 原语接口说明
├── tools/
│   ├── demo_client.py                 # 工作区外部调用工具；不是原语包内容
│   └── requirements.txt              # 只供客户端安装
├── run.sh                             # 启动这个 R2R 工程
├── demo.sh                            # 携带本地 token 执行一次客户端调用
└── .runtime/                          # 运行时生成：token/审计/会话日志，不入 Git
```

**注意**：`tools/demo_client.py` 仅供本工作区本地体验，**不会随原语包 `pack/install` 分发**。外部应用拥有自己的工程目录，应在自己工程里维护客户端；见 [外部应用交接文档](../../examples/multi_algorithm_inference/EXTERNAL_APP_HANDOFF.md)。修改推理实现时注意这里的包是从示例复制的独立快照，改另一个目录不会自动同步。

## 1. 首次准备

从 `r2r/` 仓库目录确认已有 `build/bin/r2r_daemon` 和 `build/bin/r2r_worker`。如果缺失，请先按仓库根部 `README.md` 构建。模拟原语本身不需要安装额外 Python 包；**调用工具**需要 `websockets`：

```bash
cd r2r/workspaces/multi_algorithm_inference_demo
python3 -m venv .venv
.venv/bin/pip install -r tools/requirements.txt
```

如果已在自己的客户端 Python 环境安装 `websockets`，可以跳过 venv；`./demo.sh` 默认使用 `python3`，或者设置 `R2R_DEMO_PYTHON_BIN="$PWD/.venv/bin/python"` 使用上述 venv。本机现有 Worker 链接 `/usr/local/lib/libpython3.10.so`；`run.sh` 会从 `ldd` 自动定位对应的 `PYTHONHOME`。如果你的构建布局不同，请先设置 `R2R_WORKSPACE_PYTHON_HOME=<对应解释器前缀>`；这只影响 Worker，不要求客户端 Python 与 Worker 相同。

## 2. 启动 R2R 节点

第一个终端（留着看 daemon 和 Worker 日志）：

```bash
cd r2r/workspaces/multi_algorithm_inference_demo
./run.sh
```

`run.sh` 使用本工程的隔离状态目录 `.runtime/`，不会把你原先的 daemon 工程指向本例。默认地址：WebSocket `ws://127.0.0.1:31929`、Zenoh `127.0.0.1:17448`、Unix socket `/tmp/r2r_multi_algorithm_workspace.sock`，与仓库默认和原示例端口不同。`local_auth: true`，token 由 daemon 在 `.runtime/config/r2r/` 生成并设置为仅当前用户可读；`demo.sh` 只在本地读取它，不打印凭据。终端按 **Ctrl+C** 停止 daemon。

> 此配置供本地开发。虽然节点使用回环 IP，当前 daemon 的 WebSocket 服务可能绑定所有网卡；仅在可信网络运行，不要直接将端口暴露到公网。共享/跨机部署前单独规划网关、访问控制和 TLS。

## 3. 运行一次推理

第二个终端：

```bash
cd r2r/workspaces/multi_algorithm_inference_demo
R2R_DEMO_PYTHON_BIN="$PWD/.venv/bin/python" ./demo.sh \
  --algorithms vibration temperature pressure \
  --vibration 4.2 --temperature 79 --pressure 5.1 \
  --site P-042 --sample first-sample
```

不用 venv、已为系统 Python 安装 `websockets` 时，可直接 `./demo.sh ...`。工具自动连接 daemon、启动任务、等待模型全部 READY、提交一次请求、读取关联的识别结果，**默认在结束时停止自己创建的常驻任务会话，但 daemon 继续运行**。预期 `algorithm_count=3, anomaly_count=2`：振动 `score=0.85` 与温度 `score=1.0` 异常，压力 `score=0.08` 正常。均为模拟结果。

先查已加载算法（也会启动任务并在结束时停止）：

```bash
R2R_DEMO_PYTHON_BIN="$PWD/.venv/bin/python" ./demo.sh --action list_algorithms
```

## 4. 保持常驻、重复调用

```bash
# 第一次调用结束后保留服务；记住输出的 session_id（形如 sess_dyn_xxx）
R2R_DEMO_PYTHON_BIN="$PWD/.venv/bin/python" ./demo.sh --keep-running
# 把下面的 sess_dyn_xxx 替换为上一步的 session_id；复用内存中的模型
R2R_DEMO_PYTHON_BIN="$PWD/.venv/bin/python" ./demo.sh --session-id sess_dyn_xxx --action list_algorithms
R2R_DEMO_PYTHON_BIN="$PWD/.venv/bin/python" ./demo.sh --session-id sess_dyn_xxx --algorithms pressure --pressure 5.1
```

返回的 `runtime.load_id` 相同说明复用了同一组模型；调用 `list_algorithms` 可观察计数变化。用完从第一个终端 Ctrl+C 停 daemon；不要同时运行两个本例的 `run.sh`（端口/socket 冲突）。

## 配置修改与验证

- 改算法清单或权重选择：`config/tasks.yaml` 中各项 `weights_asset` 指向本工程原语包下的 `assets/`。改数值：`primitives/python/R2R_Perception_Inference/assets/*.json`。只改正在运行的文件**不会热更新**已加载模型；先停旧会话，再重载工程/重新启动任务。初次体验最简单的方式是停止 daemon 后重新 `./run.sh`。
- 如改 `config/node.yaml` 里的端口和 socket，请同步更新 `project.yaml`、`demo.sh` 与本文；R2R 的 `project edit` 可能根据 `project.yaml` 重写配置。
- 可从 `r2r/` 目录做静态检查：`./build/bin/r2r_cli doctor --config workspaces/multi_algorithm_inference_demo/config/node.yaml --json`；本工作区已通过。当前 `r2r_cli lint` 的离线包扫描只解析 `__init__.py`，会把包内 `primitive.py` 的 `version/author/operation_protocol` 误报为缺失；**不要为掩盖这个误报去掉运行时声明**。检查真实加载请看 `./run.sh` 日志和 `./demo.sh` 结果。
- 若更换源码、重新安装包或修改 Manifest 后希望运行中生效，需按 R2R 的工程重载/停启流程操作；本示例推荐直接 Ctrl+C 并重启，不干扰其他工程。

> **本机已知现象**：验证期间 `r2r_cli shutdown` 已关闭 daemon，但 CLI 在打印成功后自身报 `double free or corruption` 并异常退出。此例的启动终端优先用 Ctrl+C 正常退出；CLI 崩溃属于独立问题，不能据此判断推理服务失败。

**业务边界**：一次请求中多算法按顺序模拟执行；一个 Operation 实例同一时刻只处理一个请求。异常上报、调度点位及真实图像输入都留给上层应用设计，不包含在这个演示工程里。
