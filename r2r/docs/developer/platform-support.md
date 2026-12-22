# 平台与发行约定

## 产品范围

R2R Runtime 0.8.0 提供 Linux 上的节点通信、任务调度运行时和 Harness，部署方式为解压 Runtime ZIP 后执行 `setup.sh`，通过 `run.sh` 启动 Daemon，使用 CLI、SDK 或 Studio 管理。用途包括机器人能力集成、多节点任务、常驻推理服务和模型仲裁。硬件驱动、模型权重和应用依赖由部署项目声明与安装。

| 组件 | 支持范围 | 依赖与交付方式 |
| --- | --- | --- |
| Runtime | Linux x86_64、aarch64，glibc | 每个包的 `VERSION` 指定架构、glibc 符号最低要求和源码提交；glibc 由目标系统提供 |
| Python Worker | CPython 3.9、3.10、3.11、3.12 | 默认 3.10；`ENVIRONMENTS` 记录各 ABI 与完整/链接模式 |
| Python SDK | Python 3.9–3.12，Linux | Runtime 内置；也可安装 `r2r-sdk` wheel；标准管理客户端使用标准库 |
| Native Worker / C++ SDK | Linux、C++17 | ELF 架构与运行库必须匹配部署目标；SDK 头文件和示例随包交付 |
| ROS 桥 | ROS 2 Humble、Ubuntu 22.04、Python 3.10 | ROS 主机安装 `rclpy` 和消息包，扩展 ABI 与 ROS Python 一致 |
| Studio | 现代桌面浏览器 | 源码交付；构建使用 Node.js ≥22.12 和 `npm ci`，服务端依赖见 `studio/README.md` |

0.8.0 的 x86_64 ZIP 最低要求 glibc 2.35，aarch64 ZIP 最低要求 glibc 2.30，实际值记录在各包的 `VERSION` 中。x86_64 在本机运行回归；aarch64 通过容器与交叉工具链构建，并在 Orange Pi 真机验证安装、Worker 与任务执行。每次发行的验证报告分别记录实测项目。真实设备的驱动、实时性和多网段网络按项目验收。Windows/macOS 可通过 Linux 虚拟机使用 Runtime。

## 接口与配置

任务定义、原语 spec 和消息 Schema 是集成入口。公共 SDK 见[API](api.md)；原语与任务示例见[综合迎宾](../../examples/comprehensive_reception/README.md)。应用通过 task_id 选择定义，通过 session_id 查询一次执行，通过声明的输入输出与 token 连接外部程序。模型配置是仲裁原语的参数。

同一发行版本固定 Runtime、SDK、Studio 和 ROS 桥版本。原语包独立版本化。升级前对应用任务执行校验，并核对当前[更新说明](changes-0.8.0.md)。

## 构建与验收

[贡献指南](../../CONTRIBUTING.md)列出源码构建及测试依赖。[打包说明](../../packaging/README.md)提供容器、持续集成入口、离线文档与依赖材料生成方式。构建目录、Cargo 缓存和验证日志保存于工程 `artifacts/`，Git 忽略这些生成内容。

每个发行物保留 SHA-256、源码提交、构建平台、测试结果和依赖清单。性能对比应同时记录传输、QoS、消息大小、拓扑和测量口径。
