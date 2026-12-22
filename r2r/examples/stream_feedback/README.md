# 双向 Stream 反馈

仿真原语发布观测值 `41`，策略原语读取后返回命令 `42`。两个步骤并行执行，仿真原语收到命令后结束。示例使用整数消息模拟观察、推理和控制，运行只需本机 Daemon 及两个 Python Worker。

```text
仿真 observation ── simulator_observations ──► 策略 observation
仿真 command     ◄── policy_commands ────────── 策略 command
```

[tasks.yaml](tasks.yaml) 中的键是原语 `spec` 声明的端口名，值是任务内的隧道名。两端都使用 `std_msgs/msg/Int32`。两个步骤同时启动，各自使用有超时的读操作等待数据。数据可以双向流动，步骤的执行依赖须保持无环。

从 Runtime ZIP 根目录使用 `setup.sh` 创建的环境运行。

```bash
./venv/bin/python examples/stream_feedback/run_demo.py --build .
```

从运行时源码根目录运行时，将 `--build` 指向已完成的构建目录。

```bash
PYTHONPATH=python_sdk python3 examples/stream_feedback/run_demo.py --build build-e2e
```

运行结束时打印会话 ID、`COMPLETED` 和 `command=42`。原语的端口声明和读写操作见[仿真原语](primitives/R2R_Demo_FeedbackSimulator.py)和[策略原语](primitives/R2R_Demo_FeedbackPolicy.py)。
