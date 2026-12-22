# 通用资源开发

原语可以通过资源层管理模型权重、配置、标定数据、查找表，也可以管理数据库连接、设备句柄或远程服务客户端。业务加载器决定实际资源类型，SDK 负责解析来源、标记资源、缓存实例，并在使用期间持有和释放资源。如果要从外部应用安装资源包并更新实例绑定，请参阅[资源 API](../api/resources.md)。

Python 通过 `r2r.resources` 接入，C++17 则使用 `<r2r/resources.hpp>` 和 `r2r::resources`。两种实现共用 `r2r.resource.v1` 描述，在解析器、加载器、管理器和句柄上采用相同的模型。资源 SDK 的依赖独立于模型框架和网络下载库，C++ SDK 可单独编译。

## 资源描述

下面的 JSON 可以放在原语包中，也可以由部署配置提供。资源描述属于资源层，与 `r2r_package.yaml` 中的原语身份分别管理。

```json
{
  "schema_version": "r2r.resource.v1",
  "id": "grasp-precision",
  "kind": "policy",
  "version": "2",
  "uri": "package://assets/grasp-precision",
  "loader": "vla-policy",
  "options": {
    "device": "cuda:0",
    "dtype": "float16"
  },
  "files": {
    "weights.bin": "0123456789abcdef0123456789abcdef0123456789abcdef0123456789abcdef"
  },
  "cost": 8
}
```

示例中的摘要是占位值，需要替换为实际文件的 SHA-256。可省略 `files`，本地解析器仍会计算资源内容指纹；发布时建议填写摘要，以便拒绝意外替换的文件。

| 字段 | 要求 | 含义 |
|---|---|---|
| `schema_version` | 必填，固定 `r2r.resource.v1` | 描述协议版本 |
| `id` | 必填，非空字符串 | 资源逻辑名称，与原语 ID 分开管理 |
| `kind` | 必填，ASCII 名称 | 应用定义的类型，如 `policy`、`calibration`、`camera` |
| `version` | 必填，非空字符串 | 发布版本或部署修订号 |
| `uri` | 必填，显式小写 scheme | 来源，解析方式由已注册解析器决定 |
| `loader` | 必填，ASCII 名称 | 已注册加载器名称 |
| `options` | 可选，JSON 对象，默认 `{}` | 所有影响创建结果的选项，如设备、精度、连接参数 |
| `sha256` | 可选，64 位十六进制字符串 | 本地文件内容摘要或整个目录的内容指纹 |
| `files` | 可选，默认 `{}` | 目录内相对文件名到 SHA-256 的映射 |
| `cost` | 可选，`0..2^63-1` 整数，默认 `1` | 用于容量准入的估算成本，单位由应用统一约定 |

`kind` 和 `loader` 使用 `[A-Za-z0-9][A-Za-z0-9_.-]{0,127}`。字符串应使用合法内容，控制字符会被拒绝；描述使用已声明的顶层字段、有限数值和合法文件相对路径。JSON Schema 位于发行包的 `schemas/resource-v1.schema.json`；SDK 还会执行路径和内容校验。Python `ResourceSpec` 会保存不可变的 JSON 快照，读取 `options` 或 `to_dict()` 得到独立副本。

资源的缓存标识由规范化描述、解析后的内容指纹和加载器版本共同计算，因此更换内容、版本、设备、加载选项或加载器版本都会形成不同的实例。管理器按该标识复用实例，不根据 `id` 自动选择“最新版本”。

Python 与 C++ 使用相同的身份组成规则，但分别管理进程内缓存。缓存 key 不作为跨语言交换协议；需要跨语言核对资源时，应使用资源描述和内容指纹。

## 创建资源包脚手架

`r2r new resource` 生成版本化资源目录、`resource.json` 和 Python/C++ 接入说明。命令在本地执行，默认使用可供不同原语引用的独立资源包，也可以将资源直接嵌入原语包。

### 可视化向导

在终端运行 `r2r new resource`，或给已有命令增加 `--wizard`，进入资源向导。可填写名称、类型、版本、源文件或目录、加载器、JSON 加载选项、估算成本和覆盖方式，并预览目标目录。

```bash
r2r new resource
r2r new resource grasp-policy --version v2 --wizard
```

使用方向键移动、Enter 编辑、`s` 生成、`q` 取消。默认“独立共享资源”模式；切换为“嵌入原语包”后可以选择工程中已有的 Python/C++ 原语包，或手动输入包路径。向导与命令行参数共用校验和生成器，错误会留在界面供修正。

`r2r project create/edit` 的主菜单中也有“资源包”入口，可以列出现有共享及嵌入资源、查看引用位置、创建新资源。进入工程菜单创建的独立资源默认落在 `<工程>/resources/`。直接从工程内部启动资源向导时也会识别工程根目录。工程导出、导入会携带 `resources/`。

### 独立资源目录

先创建一个可直接加载的 JSON 配置骨架：

```bash
r2r new resource calibration --kind calibration --dir resources
```

生成结构如下：

```text
resources/calibration/1.0.0/
├── resource.json
├── README.md
└── files/
    └── config.json
```

默认配置内容为 `{}`，加载器为内置 `json`，URI 为 `bundle://files/config.json`。导入已有单文件时，默认加载器为 `bytes`；JSON 文件应显式指定 `--loader json`：

```bash
r2r new resource calibration --kind calibration --version 2 \
  --source ./calibration.json --loader json --dir resources
```

模型权重和配套配置可以作为一个目录导入。目录资源必须指定原语已注册的加载器名称：

```bash
r2r new resource grasp-policy --kind policy --version v2 \
  --source ./models/grasp-policy --loader vla-policy \
  --option 'device="cuda:0"' --option 'dtype="float16"' \
  --cost 8 --dir resources
```

生成器将源文件复制到 `files/`，使生成目录可以独立搬迁，并为单文件记录 `sha256`，为目录记录各文件的 `files` 摘要映射。源文件和目录内部的符号链接、特殊文件会被拒绝。生成器只处理本地资源，不下载资源，也不导入或生成具体模型后端。

独立资源的 `bundle://` 相对**资源描述文件所在目录**定位。Python 的 `ResourceSpec.from_file()` 和 C++ 的 `ResourceSpec::from_file()` 会先将其解析为绝对文件 URI，再交给管理器，因此整体搬迁资源目录后，重新读取描述即可按新位置解析原有 URI。解析过程会拒绝路径越界、符号链接、query 和 fragment。

同一份资源可以由多个原语读取，每个原语保持自己的包目录和资源管理器。例如两个不同 Python 原语的 `init(config)` 都可以使用：

```python
from r2r.resources import ResourceSpec

self.resources = self.create_resource_manager(max_entries=2)
self.shared_policy = ResourceSpec.from_file(config["resource_file"])
# 目录资源还应在这里注册与描述对应的自定义加载器。
```

执行时取得资源句柄：

```python
with self.resources.acquire(self.shared_policy) as lease:
    policy = lease.value
```

两个原语的初始化配置指向同一个 `/opt/r2r-resources/grasp-policy/v2/resource.json`。由部署提供描述文件路径，`bundle://` 的定位与调用方包目录、工作目录无关。C++ 原语也可读取相同的描述，并用各自管理器申请：

```cpp
auto spec = rr::ResourceSpec::from_file(resource_file);
auto lease = resources.acquire(spec, [&ctx] { return ctx.cancelled(); });
```

多个原语可以复用同一份资源描述和磁盘文件，但加载后的对象仍由各自的管理器、原语实例和进程管理，模型加载选项及后端兼容性也由各原语负责。若需要共享同一个运行中的模型实例，应由一个常驻推理原语提供服务。

`bundle://` 需要描述文件的位置，应通过 `from_file()` 读取后再申请，由描述文件的位置确定资源根目录。已有 `package://` 描述继续保持相对原语包目录的含义。旧版独立包如果使用 `package://files/...`，可重新生成，或将该前缀显式改为 `bundle://files/...` 后通过 `from_file()` 使用。

### 嵌入 Python/C++ 原语包

先创建原语包，再创建资源：

```bash
r2r new primitive R2R.VLA.Inference --author acme --package --dir primitives/python
r2r new resource grasp-policy --kind policy --version v2 \
  --source ./models/grasp-policy --loader vla-policy \
  --option 'device="cuda:0"' \
  --package-dir primitives/python/R2R_VLA_Inference__acme
```

资源位于 `assets/resources/grasp-policy/v2/`，URI 为 `package://assets/resources/grasp-policy/v2/files`。生成器会将描述、README 和全部资源文件登记到原语包的 `r2r_package.yaml.assets`。已有清单中的其他资源、元数据及其引号会保留。

Python 原语在 `init()` 中创建管理器、注册加载器并读取描述，执行时取得句柄：

```python
from r2r.resources import ResourceSpec

# init(config) 中；VLAPolicyLoader 是开发者按后端实现的加载器。
self.resources = self.create_resource_manager(max_entries=2, budget=16)
self.resources.register_loader("vla-policy", VLAPolicyLoader())
self.policy_spec = ResourceSpec.from_file(
    self.asset_path("assets/resources/grasp-policy/v2/resource.json"))

# execute() 或一次操作请求中。
with self.resources.acquire(self.policy_spec) as lease:
    policy = lease.value
    # 在句柄作用域内调用 policy。
```

C++ 原语使用相同命令，`--package-dir` 指向 C++ 原语源码包目录。读取描述和申请资源的流程为：

```cpp
namespace rr = r2r::resources;
auto root = rr::package_directory();
auto spec = rr::ResourceSpec::from_file(
    root / "assets/resources/grasp-policy/v2/resource.json");
// manager 以 root 为根，且已注册 vla-policy 加载器。
auto lease = manager.acquire(spec, [&ctx] { return ctx.cancelled(); });
```

Python 资源随原语 `pack/install` 分发；C++ 资源增加或修改后，应先重新执行 `r2r build`，使构建目录中的资源与源码包一致，再执行 `pack/install`。独立资源目录则由部署系统整体分发，`r2r pack/install` 仍处理原语包，不直接接受独立资源目录。

### 参数、命名和更新

| 参数 | 含义 |
|---|---|
| `NAME` | 资源包名称，同时写入描述的 `id` |
| `--kind NAME` | 资源类型，默认 `data` |
| `--version VERSION` | 版本目录，默认 `1.0.0` |
| `--loader NAME` | 加载器名称；默认骨架用 `json`、单文件用 `bytes`，目录须显式指定 |
| `--source PATH` | 要复制的单文件或目录 |
| `--option KEY=JSON` | 加载选项，可重复；例如 `'device="cuda:0"'`、`batch=2` |
| `--cost INTEGER` | 估算成本，`0..2^63-1`，默认 `1` |
| `--dir PATH` | 独立资源的输出根目录，默认 `resources` |
| `--package-dir PATH` | 嵌入现有 Python/C++ 原语包，与 `--dir` 互斥 |
| `--force` | 替换同名称、同版本的既有资源目录 |
| `--wizard` | 将已有参数预填到可视化向导 |

脚手架的名称、版本、类型和加载器采用 `[A-Za-z0-9][A-Za-z0-9_.-]{0,127}`，用于生成安全的目录名和描述字段。资源 ID 与原语 ID 分别管理，不自动拼接原语作者后缀。加载选项的值必须是 JSON，同名选项重复声明会报错。

资源内容变化后，优先生成新版本；开发阶段可用相同命令加 `--force`，从更新后的源重新复制并计算摘要。只有包含匹配 `id/version` 的 `resource.json` 的目标目录允许覆盖。生成先在临时目录完成，失败会保留原有资源；覆盖时清理本版本旧文件和旧 `assets` 登记，其他版本保持原样。

加载器的后端构造、预热、部分初始化失败清理和卸载仍按下文的标准开发流程实现。`--loader` 声明加载器名称，原语代码负责注册对应实现。

## 标准开发流程

开发一个带资源的原语，按以下顺序实现：

1. **确定资源边界。** 将需要一起校验和切换的文件组成一个目录资源。模型、预处理配置和动作归一化参数通常属于一个资源包；机器人标定可以是独立资源。把抓取历史、动作队列等单次执行状态保留在会话中。
2. **创建资源描述。** 使用 `r2r new resource` 导入文件并生成摘要，明确 `kind`、版本、来源和所有加载选项。包内资源使用 `package://`，外部文件使用绝对 `file://` URI。需要其他来源时显式注册解析器。
3. **实现加载器。** 在 `load()` 中校验内容、创建后端对象并完成必要预热。成功返回才转交所有权；返回前发生异常时，加载器负责释放已分配的部分资源。在 `unload()` 中释放成功返回的对象。
4. **创建并注册。** 在原语 `init()` 或常驻服务启动时创建一个管理器，注册应用加载器和解析器，设置条目数与预算。
5. **按操作取得句柄。** 每次请求明确选择资源，在一次操作或会话内持有句柄。句柄存活期间，缓存不会淘汰对应实例。结束时关闭句柄，实例可留在缓存中供后续复用。
6. **处理退出和错误。** 关闭管理器；已释放句柄的实例立即卸载，仍被句柄持有的实例延迟到最后一个句柄关闭。测试加载失败、部分初始化失败、切换失败和取消。
7. **验证分发。** 将原语包安装到新目录，从不同工作目录执行，确认文件定位、摘要校验和释放流程正确。

## Python 实现

下面的加载器仅打开一个文件句柄，展示不依赖模型框架的通用流程。真实模型、设备和连接遵循相同接口。

```python
from r2r import R2RPrimitiveBase
from r2r.resources import ResourceConfigError, ResourceLoader


class FileHandleLoader(ResourceLoader):
    version = "1"  # 修改加载语义时同步修改

    def load(self, resource, context):
        context.check_cancelled()
        if resource.path is None or not resource.path.is_file():
            raise ResourceConfigError("file-handle loader requires a file")
        stream = resource.path.open("rb")
        try:
            # 校验或初始化；发生异常时自行清理部分资源。
            context.check_cancelled()
            return stream
        except BaseException:
            stream.close()
            raise

    def unload(self, value):
        value.close()


class MyPrimitive(R2RPrimitiveBase):
    def init(self, config):
        self.resources = self.create_resource_manager(max_entries=2, budget=4)
        self.resources.register_loader("file-handle", FileHandleLoader())
        self.resource_spec = config["resource"]

    def execute(self):
        with self.resources.acquire(self.resource_spec) as lease:
            stream = lease.value
            stream.seek(0)
            header = stream.read(32)
            return self.create_result(True, "read completed").add_data(
                "resource", {"key": lease.key, "fingerprint": lease.fingerprint,
                             "header_hex": header.hex()})
```

原语装饰器和 spec 按 [Python 定义与生命周期](primitive-basics.md) 声明。任务通过 `preload.resource` 提供对应描述，`params` 提供单次操作参数。

`self.create_resource_manager()` 将管理器绑定到当前原语实例，默认使用原语包目录和 R2R 的取消检查。Worker 会在用户 `cleanup()` 之后调用 `close_resources()`，即使用户清理抛出异常或初始化失败，也会尝试关闭资源管理器。

自行管理生命周期时，需要显式安排释放：直接构造的 `ResourceManager(package_dir, ...)` 应通过 `with` 或 `finally` 中的 `close()` 关闭；直接在应用中实例化的原语，应在应用退出时调用 `close_resources()`。

常驻服务通常在启动时创建管理器，再在每条操作请求内取得句柄。如果整个服务都需要同一个连接，也可让句柄覆盖服务的完整生命周期，并在服务退出的 `finally` 中关闭。无论采用哪种持有方式，都应在资源确实就绪后再报告操作服务 `READY`。

内置 `json` 加载器返回解析后的 JSON，`bytes` 返回文件字节。它们会把整个文件载入内存；大型权重应实现支持后端加载、流式读取或映射的加载器。

## C++ 实现

C++ 使用 `std::any` 承载加载器返回的任意值；建议用 RAII 类型或 `std::shared_ptr<T>` 管理后端对象。句柄 `ResourceLease` 采用移动语义，离开作用域自动释放持有引用。

```cpp
#include <r2r/primitive.hpp>
#include <r2r/resources.hpp>

namespace rr = r2r::resources;

class FileHandleLoader final : public rr::ResourceLoader {
public:
    std::any load(const rr::ResolvedResource& resource,
                  const rr::ResourceContext& context) override {
        context.check_cancelled();
        auto stream = std::make_shared<std::ifstream>(resource.path, std::ios::binary);
        if (!*stream) throw rr::ResourceLoadError("cannot open resource file");
        return stream;
    }
    void unload(std::any& value) override {
        value.reset();
    }
};

class MyPrimitive final : public r2r::Primitive {
    std::unique_ptr<rr::ResourceManager> resources_;
    r2r::Json spec_;
public:
    void init(const r2r::Json& config) override {
        resources_ = std::make_unique<rr::ResourceManager>(rr::package_directory(), 2, 4);
        resources_->register_loader("file-handle", std::make_shared<FileHandleLoader>());
        spec_ = config.at("resource");
    }
    r2r::Json execute(r2r::Context& ctx) override {
        auto lease = resources_->acquire(spec_, [&ctx] { return ctx.cancelled(); });
        auto& stream = *lease.value<std::shared_ptr<std::ifstream>>();
        stream.clear();
        stream.seekg(0);
        return {{"resource_key", lease.key()}, {"fingerprint", lease.fingerprint()}};
    }
    void cleanup() override {
        if (resources_) resources_->close();
    }
};

R2R_EXPORT_PRIMITIVE(MyPrimitive)
```

`package_directory()` 从当前原语共享库的位置向上查找 `r2r_package.yaml`，可以定位安装后的包目录。它不依赖当前工作目录。独立应用和测试可直接传入资源根目录。

`ResourceManager` 析构时会尝试关闭资源，但析构函数不抛异常，因此需要观察卸载错误时应显式调用 `close()`。`acquire()` 的取消回调只在本次调用和加载期间使用，其生命周期应与当前 `Context` 保持一致。

## 来源解析与任意资源类型

内置文件解析器支持：

| URI | 解析方式 |
|---|---|
| `bundle://files/config.json` | 由 `ResourceSpec.from_file()` 相对描述文件目录定位，适合跨原语复用 |
| `package://assets/config.json` | 相对原语包目录定位，拒绝路径越界 |
| `package://assets/policy` | 目录资源，校验整个目录内容 |
| `file:///opt/r2r-resources/policy/v2` | 节点上独立安装的目录资源 |

文件 URI 不接受 query 或 fragment；非本地主机的 `file://` 地址会被拒绝。目录内部拒绝符号链接和特殊文件。路径百分号转义会先解码再检查边界。

文件指纹为内容 SHA-256。目录指纹为全部普通文件的 `[相对路径, 文件摘要]` 列表按相对路径排序、编码为紧凑 UTF-8 JSON 后的 SHA-256，空格不参与编码。`files` 声明的条目必须存在且摘要匹配；未声明的文件仍参与整个目录指纹。加载前后会重新解析并核对身份，检测加载期间的文件变化。资源目录在使用期间应保持内容固定，更新时创建新版本目录。

本地解析器每次解析都流式计算文件内容。高频推理应在一次操作、一个批次或一个模型会话开始时调用 `acquire()`，在句柄生命周期内复用资源处理各帧。磁盘下载缓存与文件快照由应用或自定义解析器管理。

其他来源可实现 `ResourceResolver.resolve(spec, context)` 并注册 scheme。例如设备资源：

```python
from r2r.resources import ResolvedResource, ResourceResolver


class CameraResolver(ResourceResolver):
    def resolve(self, spec, context):
        context.check_cancelled()
        # 在真实实现中检查设备描述和部署修订号；打开设备交给 loader。
        return ResolvedResource(spec, fingerprint="camera-123-driver-config-v2",
                                data={"serial": "123"})


manager.register_resolver("camera", CameraResolver())
```

对应描述使用 `uri: camera://123`，加载器从 `resource.data` 获取连接信息，在 `load()` 中打开设备，在 `unload()` 中关闭；远程客户端、数据库连接和其他非文件对象可采用相同方式。

解析器负责返回稳定、完整的身份信息，加载器统一管理活跃句柄及其释放。远程解析器还应自行实现下载、认证、摘要校验和本地落盘，并保证解析过程可重复；SDK 不会自动导入 URI 中的代码或 Python 模块。

解析器和加载器由原语代码显式注册。任务通过已注册名称选择解析器和加载器；依赖库按 Python 环境或 C++ 动态库分发机制安装。

## 容量、并发与失败语义

| 情况 | 处理 |
|---|---|
| 同标识已有实例 | 增加持有引用并复用实例 |
| 多线程同时申请同一资源 | 成功加载的实例复用；同一管理器串行处理缓存未命中的加载 |
| 达到条目数或预算 | 按最近使用顺序淘汰空闲实例 |
| 容量全部被活跃句柄持有 | 抛出 `ResourceBusy`，保留活跃资源 |
| 加载失败 | 不发布缓存条目，后续可重新申请 |
| 成功返回后发现取消、关闭或内容变化 | 卸载新对象，不发布缓存条目 |
| 卸载失败 | 报告 `ResourceCleanupError`，管理器停止接纳新的申请 |
| 关闭管理器 | 禁止新申请，卸载空闲条目，活跃条目延迟到最后一个句柄释放 |

`max_entries` 限制已加载条目数，`budget` 根据描述中的 `cost` 估算是否允许加载。实际内存、显存和 GPU 配额由部署侧与后端管理。Python 的 `budget=None` 和 C++ 的 `budget=0` 只关闭成本限制，条目数限制仍然生效。

管理器保证缓存和引用计数的线程安全，返回对象的并发访问则由加载器或业务负责。同一资源可能被多个句柄使用，因此可变模型状态、文件游标和设备读写需要相应加锁。

需要一起加载的内容可组成资源包，或在 `load()` 外按明确顺序取得多个句柄。同一管理器中的递归申请会触发重入限制。取消检查由解析器、加载器和 SDK 在边界协作执行，第三方阻塞函数应配置自身的超时或取消机制。

容量不足时，管理器会先卸载空闲资源，再加载新资源，因此新资源加载失败时，旧资源可能已经释放。需要保留旧模型时，应为两个模型预留容量，在持有旧句柄的同时申请新模型，成功后再切换业务引用；若申请失败，则继续使用旧句柄，并向调用方报告切换失败。

`lease.value` 的所有权属于管理器，对象访问应在句柄有效期内完成，释放统一交给加载器。Python 通过显式关闭句柄或 `with` 及时释放设备。C++ 中泄漏句柄或复制其内部 `shared_ptr` 同样会破坏预期生命周期。进程强杀会跳过清理流程，设备应配置独立的失联保护。

管理器负责原语实例内的资源缓存，不同 Worker、进程和节点分别持有各自的资源。GPU 分配、调度亲和性和业务持久状态由对应部署与业务机制管理。任务的每个步骤应完整声明初始化配置；高成本模型切换可采用常驻原语，由操作请求显式选择模型。

## 可运行示例和验收

发行包的 `examples/resource_inference/` 同时包含 Python 和 C++ 示例。两个实现都按请求选择 `general` 或 `precision` 模拟策略，并独立加载标定 JSON：

- 预算为 `5` 时，两组策略和标定同时缓存，`general → precision → general` 复用最初的实例。
- 预算为 `3` 时，切换会淘汰空闲策略，返回原策略时重新加载。
- 请求包含 `episode_id`，结果记录实际内容指纹、缓存 key 和加载实例标识。示例通过模拟推理结果展示资源选择与缓存行为。

源码树中可运行：

```bash
python3 -m unittest discover -s examples/resource_inference/tests -p test_inference.py -v
python3 examples/resource_inference/tests/run_workers.py --build build
# 如本机 Worker 使用 /usr/local 的 Python，可追加 --python-home /usr/local
```

Worker 验收会复制独立 C++ SDK，构建、打包并安装两个原语，然后通过真实 Python/Native Worker 验证模型复用、切换、错误恢复、实例清理和预算淘汰。SDK 单元测试另覆盖引用持有、并发申请、取消、内容变化、路径边界和跨语言描述校验。

开发者接入实际后端时，应保持这些验收项，并补充后端自己的输入输出契约、部分初始化清理和资源释放验证。
