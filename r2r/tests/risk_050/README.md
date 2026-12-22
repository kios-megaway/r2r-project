# R2R 0.5.0 未关闭风险：复现与现场采证

完整分析：`docs/testing/2026-10-08-r2r-050-open-risk-analysis.md`。
证据：`test_reports/risk_20261008/`。这些是**诊断工具**，不是生产补丁。
原 0.5.0 修复 ZIP 不变；不能把关闭多播后压测未崩溃解释成 Zenoh 已修复。

## 无 R2R/Python 的 Zenoh 会话退出复现

从父工程目录构建（实际只链接仓库内 Zenoh 0.11 与标准系统库）：

```bash
mkdir -p /tmp/r2r-risk-repro
/usr/bin/g++ -std=c++17 -O1 -g \
  -DZENOHCXX_ZENOHC -DZENOHC_UNSTABLE_API -DZENOH_UNSTABLE_API \
  -I r2r-v050/deps/zenoh-cpp/include -I r2r-v050/deps/zenoh-c/include \
  tests/risk_050/zenoh_churn.cpp -L r2r-v050/deps/zenoh-c/lib \
  -Wl,-rpath,"$PWD/r2r-v050/deps/zenoh-c/lib" -lzenohc -lpthread \
  -o /tmp/r2r-risk-repro/zenoh_churn
```

**注意：默认多播会接触 LAN 上其它 Zenoh 节点，此用例可能触发其中的原生库缺陷。**
仅在隔离测试 LAN/网络命名空间中启动，不要在生产网执行：

```bash
# 在多个终端同时执行；每个实例反复创建/关闭会话，完整记录 Rust 堆栈。
RUST_BACKTRACE=full /tmp/r2r-risk-repro/zenoh_churn churn 120 default
```

对照（不同终端并行执行，四进程共 480 次会话）：

```bash
RUST_BACKTRACE=full /tmp/r2r-risk-repro/zenoh_churn churn 120 isolated
```

`isolated` 禁用 multicast + gossip，无网络对端，不能作为分布式功能回归。

显式端点/客户端对照：先在一个终端保持 server **持续存活**，再在多个终端 churn；
必须先等 churn 结束再停 server，否则 client 连接失败与目标 panic 会混在一起。

```bash
/tmp/r2r-risk-repro/zenoh_churn hold 10000 explicit tcp/127.0.0.1:35003
/tmp/r2r-risk-repro/zenoh_churn churn 60 explicit tcp/127.0.0.1:35003
# client 对照：hold/client 两端都用 client 参数，hold 实际仍为 peer。
/tmp/r2r-risk-repro/zenoh_churn hold 10000 client tcp/127.0.0.1:35004
/tmp/r2r-risk-repro/zenoh_churn churn 60 client tcp/127.0.0.1:35004
```

本轮 default 同机、双机触发 SIGABRT；isolated 480 次、显式 peer 180 次、
client 180 次未触发目标 panic。后两者只是有限次对照，不是修复认证。

## 应用层复现

本轮独立脚本保留在 `test_reports/risk_20261008/`，按其固定输出目录执行一次，
重跑需改成新目录。需要 PyYAML/gdb、现有 `tests/bugreport_050/reproduce.py` 和已交付包：

- `startup_probe.py`：在拥有的 n2 的显式插件加载中暂停 10 秒，
  验证 n1 list_nodes 已有三节点、n2 groups 仍为空；早提交 PRECONDITION，晚提交完成。
- `heartbeat_probe.py`：仅 n1 接收心跳 callback 丢包，6.5 秒后 1/3/3；恢复后 3/3/3。
- `heartbeat_diagnostics_probe.py`：同上，另证明节点已被 peer 表过滤时，
  已知 UUID 的 __manifest__ RPC 仍可正常返回；验证下方采证工具。
- `rpc_stall_two_links.py`：无心跳故障注入，n2/n3 同时向 n1 调用 18 秒用户原语，
  两条 rx 线程被同步 future.get 卡住，1/3/3 + PRECONDITION；结束后恢复。
- `rpc_stall_two_hosts.py`：同上，n2 在授权远端；运行配置/远端根目录需重新设置。
- `battery_integration_probe.py`：仅目标节点采样值设为 10%，节点仍 3/3/3 但竞价失败；
  恢复正常采样后完成。`source/battery_probe.cpp` 用原函数快速跑 10,002 次，确认模拟放电周期。

`slow_plugin.cpp`、`drop_heartbeat.cpp`、`low_battery.cpp` 是受控故障注入代码，
只允许加载到测试脚本拥有的 daemon，绝不放进生产包。它们与应用层复现都没有修复产品。

## 再遇到“进程活着但只看见自己”，先采证，后重启

在**每个**受影响节点上执行，使用该节点的真实 pid/socket，并指定新输出目录：

```bash
python3 tests/risk_050/collect_diagnostics.py \
  --pid <r2r_daemon_PID> --socket /你的/daemon.sock \
  --output /tmp/r2r-diagnostic-unique
```

可选：
- `--gdb`：抓全线程栈，会短暂停止目标进程；不改 ptrace 设置，同用户且有权限才成功。
- `--known-peer <对端完整UUID>`：绕过 peer 视图，主动测试 __manifest__ RPC。
  这是只读查询，但会产生网络请求，超时约 1 秒。

采集 process/thread/fd/socket 以及 status/list_nodes/list_peers/list_sessions。
不抓 environ、不输出密码/密钥；不 kill、不重启、不 cancel。
`/proc/PID/net` 按该进程 socket inode 过滤，不将整个网络命名空间当成目标 socket。
现场报告及会话日志可能包含业务信息，发送给他人前审查脱敏。

判读：
1. rx-* 栈含 on_rpc_query → rpc_handler → daemon lambda → future/futex 等待：同步回调堵塞。
2. peers 缺失但已知 UUID RPC 正常：心跳/发现路径异常，不是“requirements 真不满足”。
3. socket 断开、对端仍在发、无 callback 阻塞：补 TCP 抓包与 Zenoh trace，查链路/重连。
4. 节点仍都在，SOC≤0.15：另查模拟/真实电池竞价拒绝，不是节点掉线。
5. SIGABRT/退出：查 Rust panic 堆栈，不与“进程活着”混为一谈。

## 已修复风险回归（2026-10-09）

- `regress_new_risks.py --case rpc`：两来源并发18秒不配合取消的原语，三轮耗尽原Worker；32请求过载，确认有界拒绝、心跳视图3/3/3、补Worker后短调用和DAG恢复。`--case startup --slow-plugin <owned slow_plugin.so>`：10秒加载，提前提交任务等待就绪后完成。`--case reload`：加载坏配置失败，不广告ready；重新加载成功后恢复任务。
- `zenoh_route_stress.cpp`：原生C/C++ binding并发重建重叠subscriber/queryable，验证实际pub/query交付。
- 产品补丁源码、版本锁和构建步骤：`deps/patches/zenoh-0.11-r2r/`；不要把故障注入插件放到生产目录。
- 双机配置显式传 `--remote-host`、`--remote-root`、`--remote-runtime`、`--ssh-control`；只使用自己拥有的目录/进程。CLI harness去掉测试进程的shell代理，避免隔离namespace连接不存在的代理端口；不改生产代理设置。
- 当前关闭范围和证据索引见 `docs/testing/2026-10-09-r2r-new-risk-fixes.md`。9天历史事件不是已完成的9天稳定性验证。
