# R2R 开发速查指南

[English](../en/developer-guide/quick-reference.md) · [简体中文](quick-reference.md)

本指南从 Linux Runtime ZIP 开始，使用同一个 `textlab` 工程完成 SDK 安装、示例运行、CLI 状态查询、原语与任务创建、外部调用和交付。业务只处理文本，执行结果可以直接核对。代码采用当前源码的公共接口，安装前通过包内 `VERSION` 核对版本、架构和运行库要求。管理接口默认监听本机 WebSocket 并启用令牌鉴权。

AI 参与开发时，先按 [AI 编写原语](primitives/ai-authoring.md)核对字段归属、显式失败、调用身份及连续数据边界，再按[AI 编写任务与人工审核](tasks/ai-authoring.md)校验依赖、服务实例和契约摘要。原语指南配有可执行的连续推理参考与测试，供生成代码后逐项验证。

## 目录与操作约定

| 开发阶段 | 本文入口 | 完成效果 |
| --- | --- | --- |
| 安装与验证 | [1. 安装发行包与 SDK](#1-安装发行包与-sdk) | Python 能导入 SDK，CLI 可以执行 |
| 首次运行 | [2. 启动示例并查询状态](#2-启动示例并查询状态) | 加法任务完成，结果为 5 |
| 创建应用 | [3. 通过脚手架创建工程](#3-通过脚手架创建工程) | 得到独立的配置、能力清单和源码目录 |
| 实现能力 | [4. 创建与测试原语](#4-创建与测试原语) | 普通原语、请求原语和规则仲裁器可用 |
| 编排业务 | [5. 创建任务与组合服务](#5-创建任务与组合服务) | 普通步骤图、共享服务、组合服务和仲裁任务齐备 |
| 运行与排查 | [6. 执行任务并检查结果](#6-执行任务并检查结果) | CLI 能定位会话、步骤、结果和事件 |
| 应用接入 | [7. 通过外部接口调用](#7-通过外部接口调用) | Python 应用和 WebSocket 客户端能调用运行时 |
| 脚手架速查 | [8. 脚手架参数与生成文件](#8-脚手架参数与生成文件) | 按原语类型选择模板，并找到对应的源码与任务配置 |
| 交付与复现 | [9. 完成开发到重新安装的闭环](#9-完成开发到重新安装的闭环) | 原语归档和应用工程能在新目录运行 |
| 日常查找 | [10. 常用命令与问题定位](#10-常用命令与问题定位) | 按现象选择查询、重载和恢复操作 |
| 分布式扩展 | [11. 可重入计算与动态副本](#11-可重入计算与动态副本) | 保留原图，分发计算并核对动态接入效果 |

按章节顺序完成主流程，标有“可选”的步骤按实际需要执行。安装完成后，两个终端都保持在解压后的 SDK / Runtime 包根目录，使用 `./bin/r2r_cli`、`./venv/bin/python` 和 `./run.sh` 执行命令。工程位于包内 `projects/textlab/`，下文文件路径均从包根目录起算。CLI 通过 `ws://127.0.0.1:30928` 连接节点；Shell 代码块中的 `${steps...}` 使用单引号或带引号的 heredoc 保留给 R2R 解析。

## 1. 安装发行包与 SDK

### 选择并解压发行包

先确认机器架构和 glibc，再下载对应的 Runtime ZIP。ZIP 已包含 SDK；已有 Python 应用需要单独接入时，可下载同版本的 SDK wheel，安装方式见本章的可选步骤。

```bash
uname -m
getconf GNU_LIBC_VERSION
```

以下以 x86_64、版本 `0.8.0` 为文件名示例。在保存 ZIP 的目录执行安装，aarch64 机器使用对应的 `linux-aarch64.zip`。

```bash
mkdir -p "$HOME/r2r-runtime"
unzip r2r-0.8.0-linux-x86_64.zip -d "$HOME/r2r-runtime"
cd "$HOME/r2r-runtime/r2r-0.8.0-linux-x86_64"
cat VERSION
./setup.sh
```

`setup.sh` 使用包内解释器建立 `venv/`，从包内 wheel 安装基础工具和 SDK。后续直接使用包内可执行文件即可运行，终端 A 保持在当前目录，用于启动节点；终端 B 在第 2 章进入同一个包目录，用于开发工程和调用节点。

### 校验下载文件与 SDK 导入（可选）

需要确认下载完整性时，在保存 ZIP 和对应 `.sha256` 文件的目录执行以下命令，预期显示 `OK`：

```bash
sha256sum -c r2r-0.8.0-linux-x86_64.zip.sha256
```

检查 SDK 导入路径时，在包根目录执行：

```bash
./venv/bin/python -c 'import r2r; from r2r import TaskClient, SessionClient; print(r2r.__file__)'
```

输出路径应位于本次安装的 `venv/` 中。NumPy、模型框架和设备驱动等业务依赖，按实际原语的要求安装到选定的 Worker 环境。

### 在独立应用环境安装 SDK（可选）

已有 Python 应用需要在自己的环境中调用 R2R 时，安装同一版本随发行提供的 `r2r_sdk-*.whl`。准备已提供 `venv` 和 `pip` 的 Python，再在自己的虚拟环境中执行下列命令，其中 wheel 路径替换为实际下载位置。Debian/Ubuntu 的系统 Python 可通过 `python3-venv` 软件包补齐虚拟环境工具；Runtime ZIP 的 `setup.sh` 则使用包内工具完成安装。

```bash
python3 -m venv .venv
./.venv/bin/python -m pip install /path/to/release/r2r_sdk-0.8.0-py3-none-any.whl
./.venv/bin/python -c 'from r2r import TaskClient; print(TaskClient)'
```

独立 wheel 提供原语开发接口和管理客户端，Daemon 与 Worker 使用前面安装的 Runtime ZIP。这组命令在单独终端执行；后续练习在终端 B 使用 `./venv/bin/python`。

## 2. 启动示例并查询状态

### 在终端 A 启动节点

```bash
./run.sh config/quickstart_single.yaml
```

该配置加载加法原语和 `quickstart_add` 任务。Daemon 在前台打印原语发现、Worker 启动与监听信息，终端 B 通过 `ws://127.0.0.1:30928` 连接这个节点。

### 在终端 B 执行任务

另开终端 B，进入同一个解压目录。下面以默认安装位置为例，路径按实际位置调整。设置当前节点的令牌文件后，通过 WebSocket 查询节点并执行任务：

<!-- verify: quickstart-cli -->
```bash
cd "$HOME/r2r-runtime/r2r-0.8.0-linux-x86_64"
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_quickstart_sock"
./bin/r2r_cli --url ws://127.0.0.1:30928 status
./bin/r2r_cli --url ws://127.0.0.1:30928 task list
./bin/r2r_cli --url ws://127.0.0.1:30928 run quickstart_add --wait
```

`status` 用来确认连接和节点状态，`task list` 应包含 `quickstart_add`。`run --wait` 等待这次有限任务完成，输出中可取得 `session_id`。**可选：查看执行结果与事件。** 将该 ID 填入查询命令，查看步骤状态和 `result.sum`，预期结果为 `5` 或 `5.0`。

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID events 0 100
```

任务 ID 用来选择业务定义，`session_id` 则定位某一次执行。同一个任务连续启动两次会得到两个会话，后续查询、日志读取和取消都使用对应的会话 ID。验证完成后，在终端 A 按 Ctrl+C，释放示例节点占用的端口。

### 管理监听与凭据

包含本轮默认配置修复的运行时采用以下设置：

```yaml
network:
  visualization:
    host: 127.0.0.1
    port: 30928
security:
  local_auth: true
```

`visualization` 配置管理 WebSocket，`network.interface_ip` 配置 Zenoh。Daemon 为当前用户生成管理令牌，CLI 用 `R2R_LOCAL_TOKEN_FILE` 读取对应文件，认证通过后经 WebSocket 执行管理命令。令牌文件权限为 `0600`，Daemon 重启后文件内容更新，因此指定文件路径可以继续使用最新凭据。

本例的文件名由节点配置中的内部 Socket 标识生成。`token__tmp_r2r_quickstart_sock` 对应首次运行的示例节点，工程节点使用 `token__tmp_r2r_textlab_sock`，第 6 章启动工程后切换一次。CLI 的传输方式始终由 `--url` 指定为 WebSocket。自定义 `XDG_CONFIG_HOME` 时，两个终端使用相同设置；跨用户或跨机器接入时，由部署方提供目标节点的凭据。

## 3. 通过脚手架创建工程

在终端 B 的包根目录执行以下命令，打开工程配置菜单（menuconfig）。第 3～5 章沿用这一入口，依次创建工程、原语和任务。

<!-- verify: create-project -->
```bash
./bin/r2r_cli --locale zh project create projects/textlab
```

菜单中用 ↑/↓ 移动、Enter 进入或编辑字段，选项对话框用 ←/→ 选择，文本输入后按 Enter 确认。各层按键以底部提示为准：子菜单用 q/Esc 返回，原语或任务向导用 s 生成，工程主菜单用 s 保存工程并退出。

| 菜单位置 | 填写值或操作 |
| --- | --- |
| 工程名 | `textlab` |
| 网络 → interface_ip | `127.0.0.1` |
| 网络 → 可视化端口 | `30928` |
| 网络 → socket 路径 | `/tmp/r2r_textlab.sock` |
| 工程主菜单 | 从网络子菜单按 q 返回，再按 s 保存。 |

其余字段保留初始值，其中形态沿用默认的 Humanoid，与任务向导的默认角色要求保持一致。保存后生成以下主要文件：

```text
projects/textlab/
  project.yaml
  config/
    node.yaml
    manifest.yaml
    tasks.yaml
  primitives/
    python/
    cpp/
```

![终端中的工程配置菜单](assets/quick-reference/cli-project.png)

后续每次创建时，使用下面的命令重新进入同一工程，在“能力与原语”中生成源码，在“任务”中添加任务。下文各节均在生成后保存并退出，便于依次完成业务实现和验证。

```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

原语子菜单生成后会立即写入源码，保存工程时更新 Manifest 中的能力。通过工程菜单创建的任务追加到已登记的 `config/tasks.yaml`；第 8 章可选的独立 `new task` 命令则生成单独的 `<id>_tasks.yaml`。

本工程的管理 WebSocket 为 `ws://127.0.0.1:30928`。同机部署多份工程时，在各自节点配置中为 Zenoh、管理端口和内部 Socket 标识分配独立值。

## 4. 创建与测试原语

原语提供实际可执行能力，任务则组织这些能力的依赖、服务和仲裁关系。下面创建三类实现：用 `execute()` 完成一次有限计算，用 `serve()` 处理可复用请求，用 `arbitrate()` 根据外部事件选择任务入口。多个原语封装为公共业务接口的做法放在第 5 章的组合服务中。

### 4.1 普通原语：通过 execute() 统计文本长度

普通原语在任务步骤中通过 `action` 调用，由运行时执行 `execute()`。本例从任务的 `params.text` 取得文本，统计长度后返回命名结果 `count`。先通过工程菜单生成普通原语骨架，并声明必填参数：

<!-- verify: scaffold-execute -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

进入“能力与原语 → ＋ 新建原语（向导）”，填写以下字段：

| 字段 | 填写值 |
| --- | --- |
| 原语 ID | `R2R.Acme.Count` |
| 作者 author | `acme` |
| 版本 version | `0.1.0` |
| 摘要 | `统计文本字符数` |
| 接口模板 | `execute` |
| 参数 → ＋ 新增参数 | 名称填 `text`，类型选 `string`，必填选“是”，默认值留空。 |

参数编辑和参数列表分别按 q 返回。核对原语后按 s 生成，再从原语列表按 q 返回工程主菜单，按 s 保存并退出。

`execute` 模板生成 `execute()` 入口，参数菜单声明必填的字符串参数 `text`。保存工程后，能力 `R2R.Acme.Count__acme` 登记到 Manifest。将生成的 `projects/textlab/primitives/python/R2R_Acme_Count__acme.py` 替换为以下完整实现：

<!-- verify: implement-execute -->
```bash
cat > projects/textlab/primitives/python/R2R_Acme_Count__acme.py <<'PY'
import r2r


@r2r.primitive(
    name="R2R.Acme.Count__acme", version="0.1.0", author="acme",
    spec={
        "summary": "统计文本字符数",
        # 普通步骤的 params 按 args 声明传给原语。
        "args": [{"name": "text", "type": "string", "required": True,
                  "summary": "待统计文本"}],
        # 此处通过步骤结果返回整数，流端口和信号声明保留为空。
        "inputs": [], "outputs": [], "waits": [], "emits": [],
        "result_channels": [{"name": "count", "type": "int"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        # 任务 params.text 已解析到实例的 self.params 中。
        text = self.params["text"]
        count = len(text)

        # 返回结果的 data.count；下游通过 ${steps.count.result.count} 读取。
        return self.create_result().add_data("count", count)
PY
```

**可选：本地运行普通原语。** 保存后，可在包根目录测试这个实现；第 4.4 节还会将它纳入工程的本地测试脚本：

<!-- verify: execute-check -->
```bash
./venv/bin/python - <<'PY_EXECUTE'
import sys
from pathlib import Path
from r2r.testing import invoke

# 从工程源码目录加载能力，本地测试在当前 Python 进程中执行。
sys.path.insert(0, str(Path("projects/textlab/primitives/python").resolve()))
from R2R_Acme_Count__acme import UserPrimitive

# params 对应任务步骤的初始化参数，data 对应返回的命名结果。
result = invoke(UserPrimitive, params={"text": "hello R2R"})
assert result["success"] is True, result
assert result["data"] == {"count": 9}, result
print(result["data"])
PY_EXECUTE
```

预期输出 `{'count': 9}`。这里验证实现和参数契约；第 5.1 节会把同一能力编排成独立的 `count_once` 任务，第 6 章通过 WebSocket CLI 在真实 Worker 中执行，第 7.1 节再用 SDK 读取该步骤的结果。

### 4.2 请求原语：整理文本

从包根目录重新进入工程菜单，创建请求原语并声明请求和返回通道：

<!-- verify: scaffold-handler -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

进入“能力与原语 → ＋ 新建原语（向导）”，填写以下字段：

| 字段 | 填写值 |
| --- | --- |
| 原语 ID | `R2R.Acme.Normalize` |
| 作者 author | `acme` |
| 版本 version | `0.1.0` |
| 摘要 | `清除文本首尾空白` |
| 接口模板 | `handler` |
| request_schema | `{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}` |
| result_channels | `[{"name":"text","type":"string"}]` |

分别进入“请求契约 request_schema”和“返回通道 result_channels”，粘贴表中的 JSON 并确认。按 s 生成请求原语，再按 q 返回工程主菜单，按 s 保存并退出。

![在原语菜单中配置请求原语](assets/quick-reference/cli-primitive.png)

命令生成 `projects/textlab/primitives/python/R2R_Acme_Normalize__acme.py`，能力 ID 为 `R2R.Acme.Normalize__acme`。把该文件替换为下面的完整实现：

<!-- verify: implement-handler -->
```bash
cat > projects/textlab/primitives/python/R2R_Acme_Normalize__acme.py <<'PY'
import r2r


@r2r.primitive(
    name="R2R.Acme.Normalize__acme", version="0.1.0", author="acme",
    spec={
        "summary": "清除文本首尾空白",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        # 每次 serve() 的请求都需包含 text，校验通过后才进入业务方法。
        "request_schema": {
            "type": "object", "required": ["text"],
            "additionalProperties": False,
            "properties": {"text": {"type": "string"}},
        },
        # 返回字典中的 text 是可供其他步骤引用的命名结果。
        "result_channels": [{"name": "text", "type": "string"}],
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def serve(self, request, context):
        # 共享服务每次收到请求时都检查当前调用的取消状态。
        if context.cancelled():
            return context.result({}, success=False, message="Cancelled")
        # request 是本次调用的数据，返回值由框架封装为步骤结果。
        return {"text": request["text"].strip()}
PY
```

传入 `{"text": "  hello R2R  "}` 后，业务结果为 `{"text": "hello R2R"}`。请求契约负责检查输入，`result_channels` 声明可供下游引用的命名结果。本例可以用于有限步骤，也可以绑定为共享服务，由框架复用同一个实例处理多次请求。接入模型或设备时，在 `setup()` 中初始化资源，在 `teardown()` 中完成释放，`serve()` 保持处理单次业务请求。

### 4.3 仲裁原语：根据事件选择入口

先使用规则仲裁验证完整链路，再按业务需要接入模型。创建仲裁模板：

<!-- verify: scaffold-arbiter -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

进入“能力与原语 → ＋ 新建原语（向导）”，填写以下字段：

| 字段 | 填写值 |
| --- | --- |
| 原语 ID | `R2R.Acme.RuleArbiter` |
| 作者 author | `acme` |
| 版本 version | `0.1.0` |
| 摘要 | `根据文本事件触发整理任务` |
| 接口模板 | `arbiter` |

在“接口模板”对话框中选择 `arbiter`。按 s 生成，再按 q 返回工程主菜单，按 s 保存并退出。

把 `projects/textlab/primitives/python/R2R_Acme_RuleArbiter__acme.py` 替换为以下实现。它在收到 `dialogue` 的文本事件时，选择任务中名为 `normalize` 的意图入口，并把文本作为请求参数交给服务：

<!-- verify: implement-arbiter -->
```bash
cat > projects/textlab/primitives/python/R2R_Acme_RuleArbiter__acme.py <<'PY'
import r2r


@r2r.primitive(
    name="R2R.Acme.RuleArbiter__acme", version="0.1.0", author="acme",
    spec={
        "summary": "根据文本事件触发整理任务",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        # 声明 v2 仲裁协议，供运行时解析 intent / wait 决定。
        "arbitration_protocol": "r2r.arbitration.v2",
    },
)
class UserPrimitive(r2r.R2RPrimitiveBase):
    def arbitrate(self, event, context):
        # dialogue 对应任务声明的外部输入名，业务文本位于 data.text。
        if event.get("source") == "dialogue":
            text = event.get("data", {}).get("text", "")
            if text.strip():
                # intent 选择入口步骤，slots 按服务请求契约传给该步骤。
                return {"decision": {"kind": "intent", "intent": "normalize",
                                     "slots": {"text": text}}}
        # 生命周期事件与空文本保持等待，供下一次业务输入继续触发。
        return {"decision": {"kind": "wait", "reason": "no_change"}}
PY
```

仲裁器输出决定，调度器依据任务中声明的意图、服务契约与活动状态执行。`intent: normalize` 指向后面创建的任务步骤，`slots.text` 按服务请求契约传给文本整理原语；生命周期事件和空文本采用 `wait` 决定，保持会话等待后续输入。

**可选：接入模型仲裁。** 在原语向导的“接口模板”中选择 `model-arbiter`。该模板继承 `r2r.Arbitrator`，模型连接参数放在任务的 `arbitrators.<名称>.params.model` 中，例如：

```yaml
model:
  endpoint: https://model.example/v1/chat/completions
  model: your-model
  api_key_env: TEXTLAB_MODEL_API_KEY
  stream: true
```

将 `endpoint` 与模型名替换为部署信息，并在 Daemon 启动环境设置 `TEXTLAB_MODEL_API_KEY`。本指南继续使用前面的规则实现，按固定输入验证仲裁、任务和服务之间的数据传递。

### 4.4 在本地验证业务与契约

创建测试脚本，检查普通调用、共享实例的两次请求和非法输入：

<!-- verify: local-tests -->
```bash
mkdir -p projects/textlab/tests
cat > projects/textlab/tests/check_primitives.py <<'PY'
import sys
from pathlib import Path
sys.path.insert(0, str(Path(__file__).resolve().parents[1] / "primitives/python"))
from R2R_Acme_Normalize__acme import UserPrimitive as Normalize
from R2R_Acme_Count__acme import UserPrimitive as Count
from r2r.testing import invoke, PrimitiveTest

# invoke() 在本进程验证实现；真实 Worker 与数据依赖在后续任务运行中验证。
assert invoke(Normalize, {"text": "  hello R2R  "})["data"] == {"text": "hello R2R"}
assert invoke(Count, params={"text": "hello R2R"})["data"] == {"count": 9}
# 在同一个实例上连续发起两次请求，检查共享服务的复用行为。
with PrimitiveTest(Normalize) as service:
    assert service.call({"text": "  one  "})["data"] == {"text": "one"}
    assert service.call({"text": "  two  "})["data"] == {"text": "two"}
    # 非字符串输入应由请求契约拒绝。
    try:
        result = service.call({"text": 42})
    except ValueError:
        pass
    else:
        assert result["success"] is False, result
print("Local checks passed")
PY
./venv/bin/python projects/textlab/tests/check_primitives.py
```

输出 `Local checks passed` 后，再进入真实 Worker 验证。原语作者应保留 `summary/args/inputs/outputs/waits/emits` 六项完整声明；端口列表为空时填写 `[]`，有端口时为每个端口声明类型。名称、作者和版本分别标识能力与发行版本，例如任务可用 `R2R.Acme.Normalize__acme@0.1.0` 选择精确版本，源码模块名仍沿用当前文件名。

## 5. 创建任务与组合服务

从包根目录重新进入工程菜单，选择“任务”，按 Enter 新建任务。每个示例先填写任务 ID、选择任务模式，再配置下文的步骤与契约。步骤编辑和步骤列表分别按 q 返回，任务向导按 s 生成，再从任务子菜单按 q 返回工程主菜单，按 s 保存并退出。五个任务都追加到 `projects/textlab/config/tasks.yaml`。

在“步骤 → ＋ 新增步骤”中先选择原语，再按需填写 `step_id`、参数、调用方式、服务名称及本次请求。参数值直接填写文本，请求和契约字段填写 JSON。选择“调用共享服务”后，原语的参数预填会清空，生成的步骤通过服务名称发起请求。

### 5.1 普通任务：单独执行 Count

<!-- verify: task-execute -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

| 任务字段 | 填写值 |
| --- | --- |
| 任务 ID | `count_once` |
| 任务模式 | 有限 DAG |

| step_id | 选择原语 | 参数 → text |
| --- | --- | --- |
| `count` | `R2R.Acme.Count__acme` | `hello R2R` |

角色 `role` 保留默认的 `node`，生成的 YAML 声明 Humanoid 角色要求，与本工程的形态一致。默认 `node` 角色使运行时的步骤 ID 展开为 `count_node`，查询该步骤可取得 `{"count":9}`。

### 5.2 步骤串联：整理后统计长度

<!-- verify: task-dag -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

任务 ID 填 `normalize_once`，任务模式保持“有限 DAG”，按顺序新增以下步骤，角色均保留 `node`：

| step_id | 选择原语 | 参数 → text |
| --- | --- | --- |
| `clean` | `R2R.Acme.Normalize__acme` | `  hello R2R  ` |
| `count` | `R2R.Acme.Count__acme` | `${steps.clean.result.text}` |

`clean` 的 `text` 属于请求契约，参数列表中需用“＋ 新增参数”添加 `text`，并保留文本两端的空格；`count` 已预填同名参数，直接填入完整的结果引用。普通 `action` 调用请求原语时，框架把 `params` 交给 `serve()`。

![在任务菜单中创建步骤图](assets/quick-reference/cli-task.png)

默认 `node` 角色使运行时的步骤 ID 展开为 `clean_node`、`count_node`，编排时仍用 `${steps.clean.result.text}` 引用填写的步骤 ID，运行时会解析为对应的实例。该引用使统计步骤等待整理步骤，并把整理后的文本传入 `Count.execute()`，最终得到长度 `9`。需要查看全部生成定义时执行：

```bash
cat projects/textlab/config/tasks.yaml
```

### 5.3 共享服务：复用同一拥有者实例

<!-- verify: task-service -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

任务 ID 填 `normalize_shared`，任务模式选“共享请求服务”。在步骤列表中新增三项，原语均选择 `R2R.Acme.Normalize__acme`：

| step_id | 调用方式 | 服务名称 | request |
| --- | --- | --- | --- |
| `normalizer` | 声明共享服务 | `normalizer` | 留空 |
| `first` | 调用共享服务 | `normalizer` | `{"text":"  hello R2R  "}` |
| `second` | 调用共享服务 | `normalizer` | `{"text":"${steps.first.result.text}"}` |

`normalizer` 项生成 `services.normalizer`，`first`、`second` 生成实际调用步骤，两次结果均为 `hello R2R`。服务拥有者属于本次任务会话，各独立会话拥有各自的实例；模型加载或设备打开等初始化可放入拥有者的生命周期。

### 5.4 组合服务：把多个步骤封装为一次调用

<!-- verify: task-composition -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

任务 ID 填 `normalize_flow`，任务模式选“多步骤组合服务”。按下表新增三项，原语均选择 `R2R.Acme.Normalize__acme`：

| step_id | 调用方式 | 服务名称 | request |
| --- | --- | --- | --- |
| `normalizer` | 声明共享服务 | `normalizer` | 留空 |
| `clean` | 调用共享服务 | `normalizer` | `{"text":"${request.text}"}` |
| `finish` | 调用共享服务 | `normalizer` | `{"text":"${steps.clean.result.text}"}` |

返回任务向导，分别填写以下 JSON：

| 字段 | JSON |
| --- | --- |
| 公共请求契约 | `{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}` |
| 公开结果映射 | `{"text":"${steps.finish.result.text}"}` |
| 任务输入 | `{"text":"  hello R2R  "}` |

生成器把两次调用封装到 `services.flow`，并创建外层 `invoke` 步骤。内部 `${request.text}` 读取公共输入，步骤引用传递中间结果，最后由 `result` 映射向调用者返回 `{"text":"hello R2R"}`。完整调用链保存在 `projects/textlab/config/tasks.yaml` 的 `normalize_flow` 定义中。

### 5.5 仲裁任务：接收外部文本再调用服务

<!-- verify: task-arbitration -->
```bash
./bin/r2r_cli --locale zh project edit projects/textlab
```

任务 ID 填 `normalize_interactive`，任务模式选“对话仲裁”。进入“仲裁器”，填写：

```json
{"main":{"primitive":"R2R.Acme.RuleArbiter__acme"}}
```

再进入步骤列表，原语均选择 `R2R.Acme.Normalize__acme`，新增以下两项：

| step_id | 调用方式 | 服务名称 | request |
| --- | --- | --- | --- |
| `normalizer` | 声明共享服务 | `normalizer` | 留空 |
| `normalize` | 调用共享服务 | `normalizer` | `{"from":"context.intent.slots"}` |

`request.from` 将仲裁结果中的 slots 作为本次服务请求，字段在菜单中填写为上表的 JSON。单仲裁器的意图归属自动绑定，生成器补齐具名仲裁器 `main`、服务拥有者 `normalizer`、意图入口 `normalize`，以及 `dialogue` 输入和 `reply` 输出。外部文本进入 `dialogue` 后，仲裁器选择 `normalize` 并给出请求内容。该任务会持续等待事件，第 7 章将触发一次处理并在取得结果后取消会话。

## 6. 执行任务并检查结果

### 启动工程

终端 B 保持在包根目录。**可选：启动前检查配置。** 需要核对路径、端口或环境时执行：

<!-- verify: lint -->
```bash
./bin/r2r_cli doctor --config projects/textlab/config/node.yaml
```

`doctor` 检查路径、端口、环境和管理接入设置。预期管理地址显示为 `127.0.0.1:30928`，`local_auth=true`。

在终端 A 启动工程：

```bash
./run.sh projects/textlab/config/node.yaml
```

### 用 CLI 选择任务并定位会话

在终端 B 切换到工程节点的令牌文件，然后通过 WebSocket 执行：

<!-- verify: cli-status -->
```bash
export R2R_LOCAL_TOKEN_FILE="${XDG_CONFIG_HOME:-$HOME/.config}/r2r/token__tmp_r2r_textlab_sock"
./bin/r2r_cli --url ws://127.0.0.1:30928 status
./bin/r2r_cli --url ws://127.0.0.1:30928 list primitives
./bin/r2r_cli --url ws://127.0.0.1:30928 task list
# 先验证只含 execute() 的任务，再验证两个原语之间的结果传递。
./bin/r2r_cli --url ws://127.0.0.1:30928 run count_once --wait
./bin/r2r_cli --url ws://127.0.0.1:30928 run normalize_once --wait
```

前三条命令分别查询节点、原语和任务，后两条分别执行普通原语任务 `count_once` 和串联任务 `normalize_once`。`count_once` 应显示一个步骤完成，`normalize_once` 应显示两个步骤完成。

`count_once` 的结果为 `count_node.result = {"count":9}`。`normalize_once` 完成后的关键结果为：

```text
summary.status = COMPLETED
clean_node.result = {"text":"hello R2R"}
count_node.result = {"count":9}
```

继续执行共享服务与组合服务，等待任务完成后查询会话列表：

<!-- verify: cli-finite -->
```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 run normalize_shared --wait
./bin/r2r_cli --url ws://127.0.0.1:30928 run normalize_flow --wait
./bin/r2r_cli --url ws://127.0.0.1:30928 list sessions
```

![命令行执行共享服务和组合服务并查询会话状态](assets/quick-reference/cli-run.png)

截图中两次 `run --wait` 均到达 `COMPLETED`，随后 `list sessions` 列出四个已完成会话，其中 `count_once` 对应独立的 `execute()` 调用。命令自动化使用 `--json` 读取结构化响应；业务是否完成则依据会话 `summary.status` 和步骤结果判断。对于仲裁和持续采集任务，启动后应观察就绪状态与事件，再在业务结束时取消相应会话。

### 执行明细与契约校验（可选）

需要排查某次执行时，把启动命令返回的会话 ID 填入 `SESSION_ID`，查询会话、事件和运行结构：

```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID events 0 100
./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID inspect
```

需要在任务提交前做完整离线校验时，从运行中的节点导出契约快照，再执行 `lint`。快照包含原语的请求、结果和服务接口声明；修改原语声明后，重新导出再校验。

<!-- verify: contracts -->
```bash
./venv/bin/python - <<'PY_CONTRACTS'
import json
from pathlib import Path
from r2r import CapabilityClient

# 导出运行时当前加载的契约，供离线 lint 使用。
contracts = CapabilityClient(socket_path="/tmp/r2r_textlab.sock").export()
Path("projects/textlab/contracts.json").write_text(json.dumps(contracts, ensure_ascii=False, indent=2))
PY_CONTRACTS
./bin/r2r_cli lint --config projects/textlab/config/node.yaml --contracts projects/textlab/contracts.json
```

### 修改后重载与重启（按需）

编辑任务 YAML 后，执行 `task reload`，再启动一个新会话验证。原有会话沿用启动时的任务定义：

<!-- verify: reload -->
```bash
./bin/r2r_cli --url ws://127.0.0.1:30928 task reload
```

修改本指南的原语 Python 实现后，在终端 A 停止并重新启动工程，让新 Worker 加载实现。应用使用可配置的托管服务时，也可以通过 `StepClient` 暂存实例配置并执行安全重启。

## 7. 通过外部接口调用

### 7.1 Python SDK：启动、等待与检查结果

创建 `projects/textlab/call_task.py`，通过本机 Python SDK 启动有限任务并检查业务结果：

<!-- verify: sdk-call -->
```bash
cat > projects/textlab/call_task.py <<'PY'
import json
import sys
from r2r import TaskClient, SessionClient, DaemonError

# 参数选择普通任务或串联任务；两个客户端连接同一个本机节点。
task_id = sys.argv[1] if len(sys.argv) > 1 else "normalize_once"
connection = {"socket_path": "/tmp/r2r_textlab.sock"}
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
try:
    # 启动回执给出本次会话 ID，后续等待和结果查询均使用该 ID。
    started = tasks.run(task_id)
    session_id = started["session_id"]
    report = sessions.wait(session_id, timeout=30)
    assert report["summary"]["status"] == "COMPLETED", report
    # 从步骤完成事件读取业务结果；会话完成状态单独从 summary 检查。
    page = sessions.events(session_id, limit=100)
    results = {event["step_id"]: event["result"] for event in page["events"]
               if event.get("status") == "COMPLETED" and event.get("step_id")}
    if task_id == "normalize_once":
        assert results["clean_node"] == {"text": "hello R2R"}, results
    assert results["count_node"] == {"count": 9}, results
    print(json.dumps({"session_id": session_id, "results": results}, ensure_ascii=False))
except DaemonError as error:
    print(error.code, error.details)
    raise
PY
# 读取普通 execute() 原语的结果，再读取串联任务的结果。
./venv/bin/python projects/textlab/call_task.py count_once
./venv/bin/python projects/textlab/call_task.py
```

第一次调用应输出 `results.count_node = {"count":9}`，第二次还包含 `results.clean_node = {"text":"hello R2R"}`。两次都从真实 Worker 的步骤事件读取结果。

Python SDK 的 `TaskClient`、`SessionClient` 使用本机 Unix Socket，CLI 在本文中使用 WebSocket。两者操作同一个节点；SDK 从前面指定的令牌文件读取凭据。独立身份接入时，从部署方的凭据提供器读取令牌，并向连接参数增加 `token`。客户端的连接超时和任务执行状态分别处理：等待超时后保留原 `session_id` 继续查询，设备动作的停止则以控制器确认和会话停止回执为依据。

**可选：启动去重与回执查询。** 需要对同一次启动做持久化查询时，保存业务侧生成的 `run_request_id`，通过 `tasks.run(..., run_request_id=...)` 提交，再用 `tasks.lookup_run(run_request_id)` 查询原回执。传输请求 ID、启动去重 ID 和会话 ID 分别承担相关性、去重和执行定位职责。

### 7.2 外部事件：触发仲裁和共享服务

创建 `projects/textlab/call_interactive.py`。`tasks.run()` 成功返回 `session_id` 后，即可查询会话快照、事件和报告；仲裁会话的事件中包含 `SESSION_STARTED`，表示运行时已接纳本次执行。输入口和服务继续初始化，因此脚本先等待 `dialogue` 输入口就绪，再提交文本，查询到业务活动完成后取消会话：

<!-- verify: sdk-event -->
```bash
cat > projects/textlab/call_interactive.py <<'PY'
import time
from r2r import TaskClient, SessionClient

connection = {"socket_path": "/tmp/r2r_textlab.sock"}
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
session_id = tasks.run("normalize_interactive")["session_id"]
try:
    deadline = time.monotonic() + 30
    # 等待任务声明的输入口就绪后再提交事件。
    while "dialogue" not in sessions.inspect(session_id).get("data_sources", {}):
        if time.monotonic() >= deadline:
            raise TimeoutError("dialogue input is not ready")
        time.sleep(0.1)
    # event_id 标识这次输入，重试同一事件时复用该 ID。
    receipt = sessions.send_event(
        session_id, "dialogue", {"text": "  external request  "},
        event_type="r2r_msgs/msg/Prompt", event_id="textlab-request-1",
    )
    print("input receipt:", receipt)
    # 按游标读取增量事件，定位本次 normalize 活动的业务结果。
    cursor = 0
    while time.monotonic() < deadline:
        page = sessions.events(session_id, after=cursor, limit=100)
        if page["gap"]:
            raise RuntimeError("event history gap; inspect the session before continuing")
        cursor = page["next_cursor"]
        completed = [event for event in page["events"]
                     if event.get("status") == "ACTIVITY_COMPLETED"
                     and event.get("result", {}).get("activity", {}).get("intent") == "normalize"]
        if completed:
            activity = completed[-1]["result"]
            assert activity["results"]["run"]["text"] == "external request", activity
            print("activity:", activity)
            break
        time.sleep(0.1)
    else:
        raise TimeoutError("normalization did not complete")
finally:
    # 活动完成后仲裁任务仍等待新输入，本次练习结束时主动取消会话。
    sessions.cancel(session_id)
    print("session:", sessions.wait(session_id, timeout=30)["summary"]["status"])
PY
./venv/bin/python projects/textlab/call_interactive.py
```

输入回执确认事件已接纳，`ACTIVITY_COMPLETED` 则提供这次业务活动的结果，其中 `results.run.text` 为整理后的 `external request`。活动实例使用运行时生成的 ID，代码通过 `result.activity.intent == "normalize"` 定位业务入口；普通 DAG 的查询 ID 采用第 5.2 节说明的角色展开规则。活动完成后，仲裁会话继续处于运行状态，供下一次事件使用；脚本最后主动取消本次练习会话，预期状态为 `CANCELLED`。

### 7.3 WebSocket：供浏览器与跨主机客户端使用（可选）

浏览器或其他语言的应用需要直接使用管理协议时，可选择 WebSocket 接入。WebSocket 与本机 SDK 使用相同的管理命令信封，每条请求带自己的 `request_id`，令牌放在 `params.__token`。下面用 Python 的 `websockets` 库演示协议；该库安装到客户端环境，Worker 的文本原语仍使用标准 SDK。

```bash
./venv/bin/python -m pip install websockets
```

在工程中创建 `projects/textlab/call_websocket.py`。默认连接本机管理端口，远程部署时通过环境变量提供 URL 与令牌：

<!-- verify: websocket-call -->
```bash
cat > projects/textlab/call_websocket.py <<'PY'
import asyncio
import json
import os
import uuid
import websockets
from pathlib import Path


async def main():
    url = os.environ.get("TEXTLAB_WS_URL", "ws://127.0.0.1:30928")
    token = os.environ.get("TEXTLAB_TOKEN")
    if not token:
        # 本机读取节点令牌；远程接入时通过 TEXTLAB_TOKEN 提供目标凭据。
        config_home = Path(os.environ.get("XDG_CONFIG_HOME", str(Path.home() / ".config")))
        token = (config_home / "r2r/token__tmp_r2r_textlab_sock").read_text().strip()
    async with websockets.connect(url, subprotocols=["r2r-protocol"]) as ws:
        async def call(command, **params):
            # request_id 关联协议请求与响应，__token 携带管理认证凭据。
            request_id = uuid.uuid4().hex
            params["__token"] = token
            await ws.send(json.dumps({"schema_version": "r2r.api.request.v1",
                                      "request_id": request_id,
                                      "command": command, "params": params}))
            while True:
                response = json.loads(await ws.recv())
                if response.get("request_id") != request_id:
                    continue
                if not response["success"]:
                    raise RuntimeError(response.get("error", response))
                data = response["data"]
                # is_final: false 是进度帧，继续等到本条命令的最终响应。
                if isinstance(data, dict) and data.get("is_final") is False:
                    continue
                return data

        started = await call("task_run", task_id="normalize_once", params={})
        print("started:", started)
        # 命令响应给出会话 ID，再查询会话状态直到执行结束。
        session_id = started["session_id"]
        for _ in range(300):
            report = await call("session_report", session_id=session_id)
            if report["summary"]["status"] != "RUNNING":
                print("status:", report["summary"]["status"])
                return
            await asyncio.sleep(0.1)
        raise TimeoutError(session_id)


asyncio.run(main())
PY
./venv/bin/python projects/textlab/call_websocket.py
```

本机示例从当前用户令牌文件读取凭据。面向外部应用时，使用部署方提供的 `TEXTLAB_TOKEN`，并在受控配置中管理它。**可选：远程接入。** 远程节点在 `projects/textlab/config/node.yaml` 的 `network.visualization.host` 中显式填写监听地址，例如 `192.0.2.10`，重启 Daemon 后连接 `ws://192.0.2.10:30928`。跨越不受信任网络时，通过 SSH 隧道、VPN 或提供 TLS 的反向代理承载连接。

浏览器可用原生 `WebSocket` 发送同一 JSON 信封，并按 `request_id` 匹配响应。响应中的业务会话 ID 要保存给后续查询，流式命令的 `is_final: false` 表示中间进度，应继续接收对应的终帧。

## 8. 脚手架参数与生成文件

第 3～5 章通过交互式工程菜单完成创建。**可选：脚本化与自动化创建。** 本章列出独立脚手架命令，供批量生成或持续集成使用。在包根目录通过 `--config projects/textlab/config/node.yaml` 定位工程，新增能力或任务时使用新的 ID；已有 ID 会触发重复检查。主流程完成后可按需查阅。

### 8.1 从能力选择源码模板

| 开发内容 | 脚手架参数 | 需要实现的入口 | 本文示例 |
| --- | --- | --- | --- |
| 有限计算任务 | `new primitive ID --kind execute` | `execute()` | 第 4.1 节的文本长度统计 |
| 单次请求处理 | `new primitive ID --kind handler` | `serve(request, context)` | 第 4.2 节的文本整理 |
| 持续采集与发布 | `new primitive ID --kind stream` | 有界 I/O、协作取消的 `execute()` 循环 | [持续数据原语](primitives/scaffolding.md) |
| 自定义规则仲裁 | `new primitive ID --kind arbiter` | `arbitrate(event, context)` | 第 4.3 节的规则仲裁 |
| 模型仲裁 | `new primitive ID --kind model-arbiter` | 模型配置与适配器 | [仲裁原语脚手架](primitives/scaffolding.md#仲裁原语脚手架) |

`--author` 和 `--version` 保存作者与版本信息，`--summary` 说明能力用途；请求原语再通过 `--request-schema` 与 `--result-channels` 声明每次调用的输入和命名结果。生成后先打开 `projects/textlab/primitives/python/` 中的模块，完成实现并运行本地测试，再把完整能力 ID 用到任务中。需要 C++ 源码时追加 `--lang cpp`，具体构建方式见 [C++ 原语](primitives/cpp-primitives.md)。

只需要原语向导时，可执行 `./bin/r2r_cli --locale zh new primitive --config projects/textlab/config/node.yaml`；需要工程主菜单时，执行 `./bin/r2r_cli --locale zh project edit projects/textlab`。完整选项通过 `./bin/r2r_cli --locale zh new primitive --help` 查看。

### 8.2 从调用方式选择任务模板

| 业务结构 | 脚手架入口 | 生成后重点检查 | 本文位置 |
| --- | --- | --- | --- |
| 普通任务或已有步骤图 | `new task --id ID --from FILE` | `action/params`、结果引用和任务来源登记 | 第 5.1、5.2 节 |
| 同一服务的多次调用 | `new task --id ID --template service` | `services` 中的拥有者、各步骤的 `service/request` | 第 5.3 节 |
| 多个内部步骤封装成服务 | `new task --id ID --template composed-service` | 组合服务定义、内部步骤与输出映射 | 第 5.4 节 |
| 事件驱动的仲裁任务 | `new task --id ID --template arbitration` | 具名仲裁器、意图入口和事件配置 | 第 5.5 节 |

使用独立命令生成任务后，打开 `projects/textlab/config/<任务ID>_tasks.yaml` 核对业务配置，并检查 `projects/textlab/config/node.yaml` 中的 `tasks.config_paths` 是否包含该文件。脚手架完成目录与来源登记后，继续按第 6 章启动节点，通过 `run --wait` 或事件调用验证结果；需要检查部署配置或离线校验时，再执行对应的可选步骤。

### 8.3 按改动位置选择验证操作

修改原语实现时，先运行 `./venv/bin/python projects/textlab/tests/check_primitives.py`，再重启工程 Daemon，使新 Worker 加载代码。修改任务 YAML 时，执行 `task reload`，启动新会话核对步骤与结果。修改节点地址、任务来源或运行环境时，先用 `doctor --config projects/textlab/config/node.yaml` 核对配置，再重启节点。新增原语、共享服务或仲裁声明后，需要离线校验时重新导出契约快照并执行 `lint --contracts projects/textlab/contracts.json`，让离线检查使用当前能力。

原语源码、任务配置和节点配置各自承担实现、编排和部署职责；沿这一顺序修改与验证，便于把运行问题定位到相应文件。具体查询命令集中在第 10 章，交付前的完整验收顺序见下一章。

## 9. 完成开发到重新安装的闭环

本章集中核对“实现原语 → 本地测试 → 编排任务 → SDK 调用 → 打包 → 重新安装”的交付过程。前面各章已完成前四个环节，下面将通过的源码封装成归档，再放进一个新的工程副本执行。

| 环节 | 本工程的文件或命令 | 验收结果 |
| --- | --- | --- |
| 实现原语 | 第 4 章的 `Normalize`、`Count`、`RuleArbiter` | 声明请求、结果和生命周期行为 |
| 本地测试 | `./venv/bin/python projects/textlab/tests/check_primitives.py` | 输出 `Local checks passed` |
| 编排任务 | 第 5 章写入 `config/tasks.yaml` 的五个任务 | 节点能够发现任务，并按声明传递结果 |
| SDK 调用 | `./venv/bin/python projects/textlab/call_task.py`、`./venv/bin/python projects/textlab/call_interactive.py` | 文本、长度和仲裁活动结果符合预期 |
| 打包 | 本章 `pack` 命令 | 三份原语归档生成 |
| 重新安装 | 本章 `install` 命令与新节点验收 | 新目录中的实现与结果保持一致 |

### 9.1 交付前复查（可选）

原语、任务或配置在前面的测试后又有改动时，在包根目录重新执行本地测试与接口调用：

<!-- verify: pre-package -->
```bash
./venv/bin/python projects/textlab/tests/check_primitives.py
./venv/bin/python projects/textlab/call_task.py
```

预期仍为 `Local checks passed`，有限任务结果仍包含 `clean_node.text=hello R2R` 和 `count_node.count=9`。

### 9.2 打包原语

为三个原语生成独立归档：

<!-- verify: package -->
```bash
mkdir -p projects/textlab/dist
./bin/r2r_cli pack projects/textlab/primitives/python/R2R_Acme_Normalize__acme.py --out projects/textlab/dist/normalize.tar.gz
./bin/r2r_cli pack projects/textlab/primitives/python/R2R_Acme_Count__acme.py --out projects/textlab/dist/count.tar.gz
./bin/r2r_cli pack projects/textlab/primitives/python/R2R_Acme_RuleArbiter__acme.py --out projects/textlab/dist/arbiter.tar.gz
```

原语归档携带该能力的实现与声明。应用交付还需要节点配置、Manifest、任务定义、调用脚本，以及模型或设备的依赖说明。接入有额外依赖的实现时，为对应 Python 环境保存可重建的依赖清单，目标机完成依赖准备后再运行验收。

### 9.3 在新目录安装并验证

先在终端 A 按 Ctrl+C 停止工程节点，释放安装副本将使用的 Socket 和端口。然后在终端 B 保留原工程，把配置、测试和 SDK 调用脚本复制到新目录，通过归档安装原语：

<!-- verify: reinstall -->
```bash
mkdir -p projects/textlab-installed/primitives/python projects/textlab-installed/primitives/cpp
cp projects/textlab/project.yaml projects/textlab-installed/
cp -R projects/textlab/config projects/textlab/tests projects/textlab-installed/
cp projects/textlab/call_task.py projects/textlab/call_interactive.py projects/textlab-installed/
./bin/r2r_cli install projects/textlab/dist/normalize.tar.gz --dir projects/textlab-installed/primitives/python
./bin/r2r_cli install projects/textlab/dist/count.tar.gz --dir projects/textlab-installed/primitives/python
./bin/r2r_cli install projects/textlab/dist/arbiter.tar.gz --dir projects/textlab-installed/primitives/python
```

安装器将归档展开为包目录，继续通过原能力 ID 发现实现。新目录的配置使用相对路径，任务仍指向对应的已安装能力。由于本例沿用了 `/tmp/r2r_textlab.sock` 和相同端口，原工程节点应已停止。

在终端 A 启动安装后的副本：

```bash
./run.sh projects/textlab-installed/config/node.yaml
```

终端 B 验证归档内实现、SDK 调用和仲裁输入：

<!-- verify: installed-checks -->
```bash
./venv/bin/python projects/textlab-installed/tests/check_primitives.py
./venv/bin/python projects/textlab-installed/call_task.py count_once
./venv/bin/python projects/textlab-installed/call_task.py
./venv/bin/python projects/textlab-installed/call_interactive.py
```

预期本地测试、长度统计和外部文本处理结果与开发目录一致。验证完成后停止新节点，保留归档和本次验收记录即可交付。包存在相同 ID 的其他版本时，任务可使用 `ID@version` 精确选择；覆盖同版本安装需要显式 `--force`，升级前保存上一份归档与配置。

### 9.4 迁移完整工程（可选）

需要连同配置、原语和命名环境依赖一起迁移时，可以使用工程导出、导入命令：

```bash
./bin/r2r_cli project export projects/textlab -o projects/textlab-project.tar.gz
./bin/r2r_cli project import projects/textlab-project.tar.gz \
  --dir projects/textlab-imported
```

导出前将真实密钥保留在部署凭据系统中，目标节点按对应架构、系统基线和 Python ABI 准备运行时。导入后检查配置、环境和设备映射，再重复本章的任务验收。

## 10. 常用命令与问题定位

以下命令均连接本指南的工程节点。用当前任务返回的会话 ID 替换 `SESSION_ID`。

| 需要确认的内容 | 命令或操作 |
| --- | --- |
| 节点能否连接 | `./bin/r2r_cli --url ws://127.0.0.1:30928 status` |
| 已加载哪些任务 | `./bin/r2r_cli --url ws://127.0.0.1:30928 task list` |
| 是否发现原语 | `./bin/r2r_cli --url ws://127.0.0.1:30928 list primitives` |
| 某次执行的结果 | `./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID` |
| 事件与错误明细 | `./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID events 0 100` |
| 当前结构、服务与输入 | `./bin/r2r_cli --url ws://127.0.0.1:30928 session SESSION_ID inspect` |
| 重载任务定义 | `./bin/r2r_cli --url ws://127.0.0.1:30928 task reload` |
| 取消指定会话 | `./bin/r2r_cli --url ws://127.0.0.1:30928 cancel SESSION_ID` |
| 输出供程序读取 | 在同一命令中增加 `--json` |
| 检查部署配置 | `./bin/r2r_cli doctor --config projects/textlab/config/node.yaml` |
| 离线检查声明与任务（可选） | 先按第 6 章导出 `projects/textlab/contracts.json`，再执行 `./bin/r2r_cli lint --config projects/textlab/config/node.yaml --contracts projects/textlab/contracts.json` |

连接失败时，先核对 WebSocket URL、Daemon 进程和监听端口；返回 `UNAUTHORIZED` 时，核对运行用户、目标节点的令牌文件及显式凭据。任务引用不存在时，核对 Manifest 能力、作者后缀、版本与原语目录；步骤失败时，读取对应事件中的错误码和业务信息。持续任务在业务就绪后保持 `RUNNING`，一次活动结束与整个会话结束分别观察。

本指南的三个原语只处理文本。替换为相机、推理或运动能力后，沿用同一套契约与任务调用方式，并在应用测试中加入初始化失败、断流、并发调用、取消和资源释放检查。设备动作还应验证实际控制器的停止回执，再据此决定后续任务何时进入。

跨节点执行时，可按[集群原语自动分发](system/primitive-distribution.md)配置缺失实现的获取。接收节点保留自己的能力声明和运行环境，首次安装验证后即可执行任务，后续运行复用本地版本。

## 11. 可重入计算与动态副本

需要把图像推理扩展到其他设备时，按照[可重入分割案例](../../r2r/examples/reentrant_segmentation/README.md)先运行 MOCK，再替换模型和视频。案例贯通 menuconfig 生成局部计算阶段、声明资源生命周期、任务启用调度、WebSocket SDK 调用及结果核对，并解释原图保留、掩码回传和有序完成项的关系。
