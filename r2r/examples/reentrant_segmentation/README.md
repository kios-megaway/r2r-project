# 可重入分割原语：从单机到动态跨设备副本

这个案例把视频分割分成独立推理与结果合成两部分。每个计算实例加载自己的模型并处理不同帧，任务的汇总实例则保留原始图像，接收掩码后完成叠加及有序输出。因此，新增设备可以分担推理工作，原图和掩码的关联、跨设备派发及结果归并由运行时维护，业务代码继续通过 `setup()`、`serve()` 和 Stream 接口工作。

建议先运行不依赖模型、视频及 OpenCV 的 MOCK 示例，再阅读[原语改造说明](docs/原语改造说明.md)，最后按[三机接入说明](docs/三机接入说明.md)复现实机路径。历史测试的报告、图表和逐帧数据位于交付 ZIP 的 `evidence/`，测量口径见[性能与边界](docs/性能与边界.md)。英文入口为 [README.en.md](README.en.md)。

## 1. 准备 SDK 与案例

使用包含 `replica_stage` 及公开管理 SDK WebSocket 支持的 R2R 0.8.0 运行时，并先执行发行包的 `./setup.sh` 建立 `venv/`。把本案例放在 SDK 根目录的 `examples/reentrant_segmentation/`，以下所有命令均在 **SDK 根目录**执行。源码工程对应运行文件在 `build-e2e/bin/`，发行包对应 `bin/`。

```bash
./venv/bin/python -m pip install 'websockets>=12'
./venv/bin/python examples/reentrant_segmentation/configure.py --out projects/segmentation-run1
```

第二条命令生成独立的节点配置、manifest、任务和输出目录。每轮使用新的 `--out`，使进度与结果文件属于同一个任务。MOCK 路径默认处理 60 帧，模拟模型初始化和逐帧推理，并验证原图内容、帧身份及输出顺序。

## 2. 启动并调用任务

终端 A 在 SDK 根目录启动运行时：

```bash
./bin/r2r_daemon projects/segmentation-run1/node.json
```

终端 B 仍在 SDK 根目录，通过 WebSocket 启动并等待任务：

```bash
./venv/bin/python examples/reentrant_segmentation/client.py --url ws://127.0.0.1:19340
```

客户端打印 `session_id`，任务完成后打印会话报告和调度状态。`projects/segmentation-run1/output/results.jsonl` 应包含 60 行，每行记录帧号、执行节点、汇总节点、计算阶段耗时和端到端耗时；`progress` 最终应为 `60`。MOCK 输出用于核对关联关系，不生成分割图像。

完成后可自动核对帧数、连续顺序和执行节点贡献：

```bash
./venv/bin/python examples/reentrant_segmentation/check_results.py projects/segmentation-run1/output/results.jsonl --count 60
```

动态接入验收可额外加上 `--min-executors 2`，确认新节点确实处理了输入。运行期间可在另一个终端查看状态：

```bash
./bin/r2r_cli --url ws://127.0.0.1:19340 status
./bin/r2r_cli --url ws://127.0.0.1:19340 scheduler status
```

**可选：** 客户端断开后，使用已打印的会话身份重新观察，避免再次启动同一个任务：

```bash
./venv/bin/python examples/reentrant_segmentation/client.py --url ws://127.0.0.1:19340 --session <session_id>
```

## 3. 从 menuconfig 创建自己的原语

在 SDK 根目录执行交互入口，选择接口模板 `replica-stage`，填写原语 ID、作者和参数，然后生成：

```bash
./bin/r2r_cli --locale zh new primitive
```

模板提供一个 Json Stream 输入和一个 Json Stream 输出、计算资源生命周期、`@r2r.replica_stage`、`compute.map()` 与 `serve()`。生成内容是可运行的身份映射，开发者将 `compute()` 替换为无帧间依赖的计算，并把加载和释放资源分别放进计算生命周期方法。`scheduling` 项可在菜单中编辑；正式使用前按模型实际开销填写 `ram_mb`、`vram_mb` 和副本数量范围。

在任务 menuconfig 的步骤编辑中，将计算原语的“调用方式”设为“声明共享服务”，在输入输出绑定中连接业务通道，并将“服务调度 scheduling”设为 `{"enabled": true}`。再添加一个“调用共享服务”的步骤，填写该服务名称及 `{"count": 60}` 请求。服务声明集中管理模型与端口，调用步骤表达本次工作范围。

**可选：** 自动化脚本可以使用同一生成器的参数入口：

```bash
./bin/r2r_cli new primitive R2R.Vision.Segment --kind replica-stage --author acme --package --dir projects/vision/primitives
```

C++ 支持完整原语副本及相同的 Stream 身份协议；当前 `replica-stage` 脚手架生成 Python 局部计算阶段模板。需要 C++ 时按 `docs/developer/native-replicas.md` 的完整原语方式实现，并在发布审查中保留这一范围说明。

**可选：平稳输出视频帧。** 在 `R2R_Example_Segmentation.py` 的 `scheduling.stream` 中加入 `'output_pacing': 'adaptive'`，并将更新后的原语部署到所有参与节点。保留 `partitioned` 和 `ordered`，任务配置不变。启用后，本地推理可与 `serve()` 叠加前一帧掩码并行执行。替换模型时，请确认它能在单独的计算线程中使用已加载资源。验收时除了 FPS，还要比较下游连续读到两帧的时间差，尤其是 P95、P99 和最大值。

这里的 `FrameSource` 用 `progress` 控制预取，适合核对每一帧。测试实时画面时，改用按原视频时间戳独立推进的源，在 `@r2r.replica_stage` 中设置 `input_policy="latest"`，并让 `serve()` 与 `ResultSink` 按末帧身份结束。源帧号允许跳跃，接纳序号仍然连续。按下游收到结果的实际时间更新画面，具体见[实时视频采样与渲染](../../docs/developer/scheduling-runtime.md#实时视频保留采集时钟跳过过期输入)。

## 4. 外部系统接入

公开 SDK 的 `TaskClient`、`SessionClient`、`CapabilityClient`、`DaemonClient` 都可以传入 `url='ws://host:port'`，因此任务管理和状态查询共用一套 API：

```python
from r2r import TaskClient, SessionClient, DaemonClient

options = {'url': 'ws://127.0.0.1:19340', 'timeout': 60}
# 启动命令只发送一次。保留回执后，后续查询使用 session_id。
receipt = TaskClient(**options).run('segmentation_demo')
session_id = receipt['session_id']
report = SessionClient(**options).wait(session_id, timeout=1800)
print(report['summary']['status'])
print(DaemonClient(**options).scheduler_status())
```

示例节点配置面向隔离开发网络，关闭了本地接入鉴权。部署到共享网络时配置节点鉴权，并向客户端提供 `token`，凭据由环境或调用参数提供。每个管理调用建立连接并按请求身份等待最终回执，通知和中间回执不会被当成结果；SDK 不自动重发启动、取消等操作。管理 WebSocket 用于控制与查询，图像和掩码继续走 R2R Stream。

## 5. 复核材料

`configure.py` 生成配置，`client.py` 使用公开 WebSocket SDK，`primitives/` 保存带注释的完整原语。`docs/` 解释可重入要求、生命周期、输入输出关系、跨设备部署与测试口径；交付 ZIP 的 `evidence/` 保留已完成三机测试的数据、关键原语快照及叠加图。该 ZIP 是案例和验收材料，运行时、权重、原视频和 DINO 工程按各自部署与授权条件准备。
