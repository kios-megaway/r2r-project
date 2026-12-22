# 集群原语自动分发

[部署与运行](README.md) · [English](../../en/developer-guide/system/primitive-distribution.md)

集群任务可以在分配步骤时补齐执行节点缺少的原语。例如，开发节点保存了图像处理原语，而相机节点已经声明这项能力、配置了相机参数和 Python 环境，却还没有原语代码。启用自动分发后，相机节点会向集群中的其他节点获取对应实现，在本机完成验证后参与调度，随后执行原来的步骤。

这项功能负责传递原语代码和包内资源。接收节点继续使用自己的 Manifest、设备绑定和运行环境，因此应先按[配置模型](configuration-model.md)准备能力声明，再按[Python 环境](environments.md)准备解释器与依赖。任务协调节点也需要能够解析任务引用的原语契约，当前编译与校验仍使用协调节点的能力目录。

## 启用分发

在协调节点、接收节点和提供代码的节点上，将以下配置合并到各自的节点配置中。自动分发默认关闭，配置通过工程加载生效。调整已运行工程的分发配置后，在每个节点上使用其实际 WebSocket 地址重新加载工程：

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 project reload
```

集群鉴权和网络参数属于 Daemon 启动配置，首次启用或调整这些参数时，应在保存配置后重启节点。

```yaml
extensions:
  python_primitive_dir: ../primitives/python
  cpp_primitive_dir: ../primitives/cpp
  primitive_distribution:
    enabled: true
    max_bytes: 67108864  # 单个原语包最多 64 MiB
    max_files: 1024     # 单个原语包最多 1024 个文件
    max_peers: 3        # 每次最多尝试 3 个来源节点
```

`max_bytes` 的有效范围为 1～268435456，`max_files` 为 1～4096，`max_peers` 为 1～8。接收节点会串行处理安装请求，来源节点每次导出一个包，避免并发解包和导出放大内存占用。节点按 UUID 排序尝试来源，某个来源缺少目标版本、导出失败或提供的包未通过验证时，接收节点会继续尝试后续来源，直到成功或达到上限。

生产集群应同时按[集群安全与节点分组](security-and-grouping.md)配置 RPC 鉴权，使参与分发的节点属于同一个受信任集群：

```yaml
security:
  require_auth: true
  cluster_secret: "replace-with-your-cluster-secret"
```

自动分发会加载其他节点提供的代码，因此集群密钥需要只提供给受信任设备。启用了本地鉴权的节点同时要求启用集群 RPC 鉴权。用于本地测试、明确关闭 `local_auth` 的开发集群可以按既有无鉴权模式运行。

## 声明接收端能力

接收端的 Manifest 应包含待执行能力及其本机实现、参数和成本配置。例如，下面的节点具备运行字符串处理能力的条件，但其原语目录可以在首次调度前保持为空：

```yaml
uuid: edge-text
morphology:
  type: Generic
capabilities:
  - id: R2R.Example.PeerEcho__acme
    implementations:
      - name: Python
        driver: python
        profiles:
          - name: Default
            quality: 1.0
            params: {}
            costs:
              compute: 0.01
```

Manifest 中的能力声明表达设备愿意承接的工作，原语目录保存具体实现。自动分发将二者连接起来，同时保留接收端的设备配置。例如 USB 相机原语仍从相机节点自己的 profile 或任务参数读取相机 ID，来源节点的相机 ID、分组和硬件访问配置会留在来源节点。

## 型号准入

硬件原语通过 `compatible` 声明适配的机器人型号，接收端通过 Manifest 的 `robot` 声明自身型号。任务中的 `requirements.robot` 与原语声明取交集，接收节点在本地竞价、安装和执行前按同一规则检查。例如，支持 `Unitree/G1` 的原语要求接收节点也匹配 G1；将任务要求改为 `Unitree/Go2` 会在校验时报告型号冲突。已安装实现也接受本机契约检查，通用实现则可显式使用 `compatible: []`。声明格式和审核字段见[适配机型](../primitives/primitive-spec.md#12-可选字段compatible适配机型)。

## 准备原语并指定执行位置

在协调节点的 `python_primitive_dir` 下保存 `R2R_Example_PeerEcho__acme.py`。协调节点同时可以作为来源节点，文件内容如下：

```python
import os
import r2r


@r2r.primitive(
    name="R2R.Example.PeerEcho__acme",
    version="1.0.0",
    author="acme",
    spec={
        "summary": "Return text with the executor identity",
        "args": [{"name": "text", "type": "string", "required": True}],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
        "result_channels": [
            {"name": "text", "type": "string"},
            {"name": "node", "type": "string"},
        ],
    },
)
class PeerEcho(r2r.R2RPrimitiveBase):
    def execute(self):
        # 返回执行节点身份，以便核对实际执行位置。
        return (
            self.create_result()
            .add_data("text", self.params["text"])
            .add_data("node", os.environ["R2R_NODE_UUID"])
        )
```

把下面的任务加入协调节点的任务文件，并将 `requirements.uuid` 替换成接收节点的运行时 UUID。运行时 UUID 由节点状态返回，可能带有实例后缀；应使用实际发现的完整值。

```yaml
tasks:
  - id: peer_echo
    graph_version: 2
    steps:
      - step_id: echo
        action: R2R.Example.PeerEcho__acme@1.0.0
        requirements:
          uuid: REPLACE_WITH_EXECUTOR_RUNTIME_UUID
        params:
          text: hello from cluster
```

版本引用决定此次需要获取和执行的版本。需要完整锁定接口时，可继续使用任务的 `requires.version` 与 `requires.contract`，自动分发会核对包含作者信息在内的完整契约。对于没有指定版本的引用，获取缺失实现时使用协调节点已解析的版本和契约；已有本地实现仍按现行的普通调度规则使用。因此，多节点版本必须一致的任务应使用明确版本引用或契约锁。

## 执行与检查

以下命令均在发行包根目录执行，地址按实际部署调整。先检查节点发现与协调节点的原语目录，再重载任务并启动执行：

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 status
./bin/r2r_cli --url ws://127.0.0.1:30928 list nodes
./bin/r2r_cli --url ws://127.0.0.1:30928 list primitives
./bin/r2r_cli --url ws://127.0.0.1:30928 task reload
./bin/r2r_cli --url ws://127.0.0.1:30928 run peer_echo
```

常规调度会先寻找已经具备实现且满足约束的节点。如果没有合适的执行节点，协调节点再发起允许获取原语的调度，符合节点约束、能力声明和本机调度条件的接收节点才会请求代码。接收节点完成安装后返回竞价结果，原任务继续执行。首次获取包含传输和本机加载验证，耗时会比复用本地实现更长。

运行命令返回会话 ID 后，可以继续检查执行位置和步骤状态；接收节点的能力目录也会立即包含新安装的原语。

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID events 0 100
./bin/r2r_cli --url ws://EXECUTOR_HOST:30928 list primitives
```

接收节点日志中会出现 `PrimitiveDistribution` 记录，成功记录包含安装的完整版本引用和来源节点 UUID。文件会持久保存到接收端配置的原语目录，后续任务直接复用；节点重启后，目录扫描仍能发现这些实现。

## 包内容与机器兼容性

| 实现形式 | 分发内容与验证方式 |
| --- | --- |
| 独立 Python 文件 | 传递该 `.py` 文件，在目标解释器中加载并核对契约 |
| Python 包 | 传递以 `__init__.py` 为入口的包目录及其辅助模块、资源，支持包内相对导入 |
| 已构建 C++ 原语包 | 传递 Manifest、`native-build.json`、动态库和包内资源，在 Native Worker 中核对 ABI、架构及实际加载结果 |

Python 包会保留来源的命名环境选择，接收节点需要配置同名环境，其路径和解释器可以按本机布局设置。纯 Python 源码可以在不同架构间传递；包含 `.so`、`.pyd` 或 C++ 动态库的包要求系统和 CPU 架构匹配，并且实际通过目标进程的加载验证。glibc、libstdc++ 和外部驱动是否兼容，最终由本机加载结果决定。

依赖应预先安装到接收节点所选的环境中。自动分发保留目标机器的解释器和虚拟环境，也不会运行 `pip install`。独立文件需要的同级辅助模块应整理为 Python 包，并通过包内相对导入使用；原语包之外的模型、系统库和设备驱动由部署流程准备。嵌入运行时的原语和旧式进程内插件保留各自的本机安装方式。

## 安装保护与故障定位

接收端会先核对包格式、文件数量、总字节数、相对路径与每个文件的 SHA-256，再写入临时目录。包内的符号链接、特殊文件和明确的凭据文件会被拒绝，缓存、Git 元数据和虚拟环境目录会被跳过。通过目标环境的加载验证及契约核对后，临时内容才以原子操作发布到正式目录并加入能力目录；失败时会清理临时内容。

已有文件会保留。如果基础名称已安装另一个版本，新版本使用 `R2R_Example_PeerEcho__acme@1.0.0.py` 或对应的版本化包目录并存。相同目标路径已经存在时，自动安装会拒绝覆盖，已有版本升级和人工替换仍通过显式安装流程完成。

当任务无法启动时，先从接收节点的 `PrimitiveDistribution` 日志查看各来源节点的失败原因，再按下表检查部署条件。

| 现象 | 检查位置 |
| --- | --- |
| 节点没有参与获取 | 启用配置、节点 UUID／分组约束、Manifest 能力、调度资源与就绪状态 |
| 来源没有目标原语 | 来源节点的版本、作者后缀、完整声明和可分发源码／包目录 |
| 目标环境未配置 | 接收端同名 Python 环境及对应原语目录 |
| `probe failed` | 接收端 Python 依赖、包内导入、动态库依赖与机器 ABI |
| `primitive-contract-mismatch` | 任务契约锁、来源声明与实际加载声明 |
| 安装路径已存在 | 接收端现有版本与文件，按显式升级流程处理 |
| 所有来源都不可用 | 节点发现、集群鉴权、包大小及尝试来源数量上限 |

节点约束在获取前检查，调度不会通过安装代码改变设备的分组、机型或已声明能力。任务取消期间可能已经完成代码缓存，但任务调度仍会检查取消状态。需要进一步核对调度与会话记录时，继续阅读[执行流程](execution-flow.md)和[常见问题与排障](troubleshooting.md)。
