# LLM Sidecar × 真实运行时集成测试

本测试启动真实 C++ daemon 和独立 Python Worker，通过真实 WebSocket 协议调用
Sidecar。只有模型是确定性的脚本替身，**不是**真实模型端到端验收。

## 构建

从运行时子仓 `r2r/` 目录执行。先安装工程所需 C++ 开发依赖，Python 头文件、
libpython 和标准库必须对应同一个安装；以下为本机 Ubuntu 22.04 / Python 3.10 配置：

```bash
/usr/bin/cmake -S . -B build-e2e \
  -DCMAKE_BUILD_TYPE=Release -DR2R_BUILD_TESTS=ON \
  -DPYTHON_EXECUTABLE=/usr/bin/python3.10 \
  -DPython3_EXECUTABLE=/usr/bin/python3.10 \
  -DFETCHCONTENT_SOURCE_DIR_PYBIND11="$PWD/build/_deps/pybind11-src"
/usr/bin/cmake --build build-e2e --target \
  r2r_daemon r2r_cli r2r_worker r2r_py \
  test_task_journal test_task_scheduler test_type_checker_cpp test_signal_router -j4
/usr/bin/ctest --test-dir build-e2e \
  -R '^(task_journal|task_scheduler|type_checker_cpp|signal_router)$' --output-on-failure
```

`FETCHCONTENT_SOURCE_DIR_PYBIND11` 复用本地已有源码，不存在时去掉此参数，交给
CMake 获取依赖。不复用旧 CMake 缓存和旧二进制。`build-e2e/` 已忽略。

## 运行

驱动程序需要 `websockets`；不需要模型 SDK、GPU 或 PyYAML。在独立环境中安装，
也可仅将依赖放在临时目录（不修改系统 site-packages）：

```bash
python3 -m pip install --target /tmp/r2r-llm-e2e-deps 'websockets==12.0'
PYTHONPATH=/tmp/r2r-llm-e2e-deps python3 llm_agent/tests/e2e/run_runtime.py \
  --build-dir build-e2e --report-dir /tmp/r2r-agent-e2e-new-run \
  --python-home /usr --python-library-dir /usr/lib/x86_64-linux-gnu
```

报告目录必须不存在，以排除旧证据污染。脚本生成独立 manifest、任务和节点配置，
原语来自标准路径 `primitives/python/R2R_Test_AgentProbe.py`。它只暴露此测试能力，
启用本地鉴权，使用独立 socket、端口、state、XDG 配置及 journal。

脚本通过自己的进程组管理 daemon/Worker，不调用全局 `pkill`，不切换用户当前工程。
正常结束或异常均保存 `summary.json`，启动后的异常会清理自己的进程组。
端口先探测再绑定存在很小的竞争窗口，冲突时会失败而不是复用其他 daemon。

Worker 默认使用驱动 Python 的 prefix/libdir，可通过以上两个参数覆盖为构建时
选用的 Python。特别注意：本机 `/usr/local/lib` 另有同名 libpython，若动态加载器
选错库，会出现 `No module named 'math'`，即使编译已成功。

## 判据

1. 磁盘固定任务实际执行，Worker 标记文件存在。
2. Sidecar 成功执行：执行 PID 不等于驱动/daemon，session 和磁盘 journal 含 NL/context。
3. 非法 action 校验失败后修正：非法步骤未留下执行证据，合法计划执行一次。
4. 原语实际失败后重规划：两个 session/context、正确父子链、失败/成功标记各一份。
5. 重试上限：持续失败只执行两次（`max_replans=1`）。
6. 观察超时：Sidecar 返回 UNKNOWN，而原任务稍后真实完成，执行次数仍为一。
7. 逐次 transcript 和导出：7 条记录，UNKNOWN 默认过滤后剩 6 条；同一链不跨 train/val。
8. v2 原始轨迹的工具快照/消息 ID 校验，以及 8 条独立的逐决策标注。
9. 按测试模拟审核导出 3 条 SFT，completion 不包含错误历史或未来执行反馈。
10. 人工修正 fixture 的目标执行状态为 UNVERIFIED，raw 文件字节不变。

标注由脚本模拟，reviewer 明确标为 `e2e-simulated-*`；不代表专家人工标注。

产物包含 `daemon.log`、配置、`evidence/*.json`、`journal/*.jsonl`、各次
`*-session.json`、`transcripts.jsonl`、raw 的 `train.jsonl`/`val.jsonl` 和 `summary.json`。
数据契约检查额外产出 `annotations.jsonl`、`sft_train.jsonl`、`sft_val.jsonl` 和
`corrected_sample_fixture.json`，不要将 raw train/val 当成 SFT 使用。

## 2026-09-14 结果与边界

- 原有 7 项真实运行时检查在父仓 `test_reports/2026-09-14_llm-agent-runtime/run-01/`
  通过。数据契约升级后复跑 10 项（含 3 项标注/SFT 检查），报告在
  `test_reports/2026-09-14_llm-agent-training-data/run-02/`（本地产物，不入 Git）。
- 4 个相关 C++ 测试套件此前通过，本轮不改 C++；54 个 Sidecar 离线用例通过。
- 新工具链下修复两处编译阻塞：JSON → optional 显式构造，以及错误日志错传
  `ExecutionResult::error` 函数，改为实际 `message` 字段。
- `test_plan_validator.cpp` 是旧接口测试，仍调用已移除的 `PlanValidator` 类和
  protobuf `set_action`，无法编译；尚未迁移，不宣称全量 C++ 测试通过。运行时
  当前校验接口的拒绝/修正路径由此 E2E 验证。
- 没有验证真实模型、多节点或多步骤 DAG 时序；本轮未改动 start 依赖接口。
- 没有验证尝试中途强制崩溃恢复，或编译失败 session 的 metadata 透传。

## Step Milestone 共享 Stream E2E

`run_milestone_e2e.py` 使用真实 daemon/Worker，相机持续输出有元数据的图像流，
有限 VLA 替身与内部 Milestone gate 共享同一隧道；另一个并行消费者校验双订阅及模型
推理期间持续收帧。无图像 Blob/RPC，模型为本地 HTTP 测试替身。

```bash
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_milestone_e2e.py \
  --report-dir ../test_reports/2026-09-15_step-milestone-stream/new-run
```

覆盖 PASS、FAIL、UNCERTAIN、continue、服务错误、模型超时、旧帧超时、禁用、
动作失败与取消后的迟到响应。另有非法隧道、策略、依赖环和输出绕过的拒绝检查。
配置和完整边界见 `llm_agent/MILESTONE.md`。

## 动态目标前置仓单次任务

`run_fulfillment.py` 启动真实daemon/Worker、认证WebSocket和Stream，使用显式模拟的
三路相机、关节、导航、VLA抓取/打包及外部HTTP评估替身。一次session仅一个冻结目标，
测试脚本显式提交新session验证不同商品，不是新增DAG循环。

```bash
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_fulfillment.py \
  --report-dir ../test_reports/2026-09-15_fulfillment-dynamic-goal/new-run
```

覆盖目标认证/Origin/消息大小、重复/冲突/busy、跨session旧请求拒绝、晚订阅、
两个gate与动作共享目标、校验失败阻断打包、无目标超时、推理中取消。Worker同样需要
websockets==12.0，runner将驱动的依赖目录传给隔离Worker。运行说明见config/fulfillment。

## 单节点运行时foreach

`run_foreach.py`在任务已经启动后通过认证WebSocket提交批次；C++协调方进行输入冻结/
图展开/串行迭代/完成汇合。测试包含两件同SKU+一件其他商品、命名任务入口、中间失败、
无输入超时、等待输入取消及第二轮推理中取消。所有场景仍使用明确标记的机器人/VLA/VLM模拟。

```bash
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_foreach.py \
  --report-dir ../test_reports/2026-09-15_foreach/new-run
```

要求先构建r2r_daemon/r2r_worker/test_foreach_plan，配置见config/fulfillment/FOREACH.md。

## 常驻操作READY/结果链验证

run_resident_operations.py验证常驻资源加载一次、同PID/epoch处理多个请求、
动作完成→视觉校验→下游的严格次序，以及初始化失败/动作失败/校验失败/迟到结果不放行。
同时测试Python OperationPipeline API和R2R.Core.OperationPipeline的请求/结果Stream桥。

```bash
PYTHONPATH=/tmp/r2r-llm-e2e-deps /usr/bin/python3 llm_agent/tests/e2e/run_resident_operations.py \
  --report-dir ../test_reports/2026-09-15_resident-operations/new-run
```

每个负面场景的有限TEST driver成功表示正确检测并阻断，不代表被测业务操作成功。
机器人动作/资源加载/模型输出是替身，daemon/Worker/pubsub/Stream/HTTP真实执行。

## 配置文件格式（2026-09-15）

前置仓与常驻操作样例的`.yaml`文件现在均为普通块式YAML，驱动使用PyYAML读取，
新生成的node/manifest/tasks及前置仓goal/robot配置同样写为YAML。前置仓、foreach、
常驻操作和结果订阅驱动需安装`config/fulfillment/requirements.txt`中的依赖；
Worker读取goal/robot YAML也需要PyYAML。原`run_runtime.py`的独立运行要求不变。
WebSocket/HTTP消息、session报告、日志及旧测试证据仍为JSON/JSONL，不进行格式迁移。
