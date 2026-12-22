# R2R Zenoh 0.11 maintenance patches

Pinned Zenoh-C **0.11.0**, Rust commit **c4c58423940a50d864b5a255592f7349eefa1c75**; not a protocol/version upgrade.

- Client and peer routing skip expired weak matches during subscription/query routing and disconnect cleanup. The file-transfer integration regression exercises client disconnects after serial and windowed transfers.
- Expired `Weak<Resource>` matches are skipped/pruned during route cleanup, matching and face teardown instead of `upgrade().unwrap()`.
- Gossip cannot delete its own local topology node when a self/loopback link closes; stale graph indices are not serialized; expired runtime weak references are guarded.
- Three Rust tests exercise expired weak cleanup, self-link removal and stale-index serialization. Same regression tests: upstream baseline **0/3**, patched **3/3**.
- Native C++ stress (`tests/risk_050/zenoh_route_stress.cpp`) rebuilds 360 overlapping subscriber/queryable sessions and verifies 360 publications + 361 query completions.

`build.sh [persistent-build-directory]` downloads hash-checked official archives, applies the patch and uses the provided exact dependency lock. Requirements: Rust/Cargo (tested 1.91.1), gcc, Python3, curl, patch. To retain **glibc >=2.31** support, build on Ubuntu20.04; building on22.04 does not create a compatible20.04 binary. Build flags and installed binary checksum are in `PROVENANCE.json`. Generated C ABI headers are checked against the headers already shipped by R2R.

The default build directory is `artifacts/deps/zenoh-0.11-r2r` inside the runtime project. Verified downloads, patched sources and Cargo output are retained across restarts. Repeated runs reuse them; a changed patch set requires a fresh directory.

The build script **does not install** its output. Review it, run native/application regressions, then replace `deps/zenoh-c/lib/libzenohc.so` and reconfigure CMake (CMake copies it into `build/lib`). Update daemon **and every Worker**, never mix old/new shipped libraries.

This is a targeted lifetime fix, not proof that every upstream routing race is eliminated. The historical nine-day idle incident lacks contemporaneous stacks/network evidence; it is not a completed nine-day soak test.

## keyexpr-empty-chunk.patch（2026-10-09）

在 routing-lifetime.patch 之后应用。修复 `zenoh-keyexpr` 中
`has_direct_verbatim_non_empty()` 对空 chunk 的未检查 `get_unchecked(0)` 越界读：
`LTRIncluder::includes("r2r/**/r2r", "r2r")`（右侧先耗尽）和以 `/` 开头的资源表达式
（如 `"/**"`）都会传入空切片。现象为真实多节点 default 组播下 rx 线程在
`compute_query_route → includes → non_double_wild_chunk_includes` 内 SIGSEGV /
slice_index_fail SIGABRT。改为带检查的 `matches!(self, [b'@', ..])`，语义不变。

回归：`r2r_keyexpr_regression`（3 例，原代码 ASan 下 abort，修复后通过）。
新库 SHA256 `e849861faf962bbcb15cec6ef72879939568b50cfdad83068d1ac829806a7935`（Ubuntu 20.04 构建）。

## pipeline-ready-batch.patch（2026-11-30）

发送端在写锁释放后即可发送当前批次。原实现比较两次批次字节数，字节数增加时进入
异步定时退避；短消息突发可能因此等待毫秒级定时器 tick。补丁在取得批次锁后优先
取出完整批次，再取当前部分批次，保留帧顺序、分片、拥塞控制、优先级和有界队列。
写入者每次完成写入均发送合并唤醒，锁竞争后也能及时恢复；空闲时继续阻塞等待。

补丁提供两个确定性回归：1/4/8 条消息的部分批次立即可读，以及写锁竞争后的发送唤醒。
同时执行上游分片流转和阻塞测试。`build.sh` 将 transport 测试工作区缩至该 crate，
独立解析测试依赖，发行库仍使用原有固定 lockfile，生成的 C 头文件保持一致。

当前 x86_64 库在 Ubuntu 20.04 容器内构建，最高需求符号为 `GLIBC_2.30`。
构建参数、完整补丁列表和二进制 SHA-256 见 `PROVENANCE.json`。

## transport-disconnect.patch（2026-12-11）

链路中断时，先关闭该链路的发送流水线，再调用路由清理回调。关闭与排空路径会唤醒等待空闲批次的发送线程，并让尚未开始的发送返回失败，从而释放控制消息转发占用的路由锁。关闭通知使用已有的有界通道，正常传输继续沿用原有队列与批次机制。

新增回归填满阻塞式控制消息队列，验证关闭线程和发送线程均在 2 秒内结束；上游阻塞、分片与两项批次就绪回归一并执行。部署时须同时替换所有参与设备及 Worker 使用的 `libzenohc.so`。R2R 的 `network.zenoh.link_lease_ms` 默认值为 3000，允许范围为 1000–60000 毫秒；实际故障恢复仍需计入重派、剩余节点处理和模型重载的时间。
