# 穿刺 PoC：跨 Python ABI 的独立 Worker 进程可行性验证

## 这个 PoC 证明什么

客户的原语要跑在不同 Python 版本（3.8~3.11），甚至两个原语必须用两个不同版本。
但当前 R2R 架构里所有 Worker 都由 daemon `fork()` 派生、继承 daemon 那份
`libpython3.8`——版本写死在进程模型里。要解开，方向是把 Worker 从 fork 改成
**exec 独立进程**，并把信号/流/blob 的 C++ 桥从链死 3.8 的 `libr2r_core` 里剥离、
按 ABI 各编一份（详见 memory `r2r-worker-single-interpreter-fork-model`）。

这是跨多个子系统的大工程。本 PoC 用最小垂直切片，只回答一个问题：

> **一个独立的 3.11 进程，能不能加载一份 cp311 编译的信号桥，并与 3.8 侧
> 通过共享内存跑通信号收发？**

咬得动 → 值得投入完整改造；咬不动 → 及早调整，不至改了一大半才发现。

## 结论（已实测，全绿）

**成立。** 关键证据：

1. **跨 ABI 内存布局一致**（最担心的风险项）：`QueueHeader`/`SignalEntry` 在 3.8
   与 3.11 工具链下 `sizeof`/`alignof` **完全相同**（88/8、4104/8）。含
   `std::atomic<bool>` 的 POD 结构跨 ABI 布局中性 → 两个 ABI 的进程能共享同一个
   `shm_open("/r2r_signal_<session>")` 段。
2. **双向信号互通**：3.8 编的进程 emit → 3.11 编的进程 wait 到，payload 字节完整；
   反向亦然。
3. **成本中心可咬动**：独立 3.11 进程 `import` 一份 **cp311 编译、且不链
   libr2r_core** 的信号扩展，经它 emit，3.8 侧收到。
4. **依赖隔离成立**：`ldd` 确认该扩展未链 libr2r_core（否则会把 3.8 拖进来）。
5. **反证有区分力**：不同 session（不同 shm 段）如期超时，证明测试不是恒绿。

## 为什么 shm 就够、不用起 daemon/zenoh

生产代码里 `emit_signal`/`wait_signal` 都**优先**走 `ShmSignalQueue`（zenoh 仅
fallback），而 `ShmSignalQueue` 完全自包含（只依赖 `<sys/mman.h>`/`<atomic>`，无
任何 `r2r/` 依赖）。所以跨 ABI 进程间信号这个核心主张，只用它就能证明——把风险
验证成本降到最低。PoC **只读复用** `r2r_core/src/core/shm_signal_queue.{cpp,hpp}`，
不修改任何生产代码。

## 怎么跑

```bash
./build.sh      # 探针 + 3.8/3.11 两套编译 + cp311 扩展；探针不一致会硬失败
./run_poc.sh    # 6 项判据：双向信号、反证、Level B、ldd；全绿退出 0
```

前提：系统 `python3.8`+头文件；`/usr/local/bin/python3.11`（源码编译、
`--enable-shared`）；该 3.11 已装 `pybind11>=2.11`（系统 pybind11 2.4 太老、
不支持 3.11 的不透明 PyFrameObject——这也是完整方案打包时要注意的：3.11 侧扩展
必须用新版 pybind11 头编）；gcc 9.4。

## 产物与文件

- `poc_emit.cpp` / `poc_wait.cpp` — Level A，直连 `ShmSignalQueue`，各编 3.8/3.11 两份
- `poc_signal_ext.cpp` — Level B，最小 cp311 pybind 信号扩展，**只链 shm .o +
  libpython3.11，不链 libr2r_core**
- `build.sh` — 含跨 ABI 布局探针（先验前提再编译）
- `run_poc.sh` — 编排 + 6 项判据 + 结论；跑完清理自己建的 shm 段
- `build/` — 编译产物（不入库）

## 边界（诚实声明）

- **只证了信号（emit/wait）**。流（stream）、blob 未在本 PoC 覆盖。但三者都走同类
  具名 shm / POD 机制（`shm_ring_buffer` 亦 `shm_open`），信号通对其余是**强正向
  信号，非等价证明**。
- **PoC 通过 ≠ 多版本可用**。它只解锁「继续投入」的决策。完整方案仍需各自立项：
  ① Worker fork→exec（取消标志 `worker_cancel.cpp` 的匿名 mmap 改具名 shm、zenoh
  配置从 `setenv` 改显式传参）；② zenoh 桥完整剥离 + 多 ABI 打包矩阵；③ 进程池按
  环境分池 + `build_dist.sh` 打多解释器 + `r2r_cli env` 命令族（create/install/list）。
- **不碰生产代码**：全部在 `poc/`，`shm_signal_queue.*` 只读复用。PoC 失败也不影响
  现有 3.8 单版本链路。
