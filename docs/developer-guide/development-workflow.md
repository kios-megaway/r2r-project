# 应用开发实践

在快速上手验证 Mock 任务之后，本章沿同一条运行链路开发一个文本整理原语。先定义请求与结果契约并在本地测试，再把原语编入任务交给真实 Worker 执行，确认结果后打包。以后接入模型或设备也可沿用这个过程。

开始前，请确认能够启动 Daemon、使用 CLI 并在虚拟环境中导入公共 Python SDK。环境和运行步骤见[安装与升级](system/installation.md)和[快速上手](getting-started.md)，原语、任务与会话的关系见[核心概念](concepts.md)。

## 工程目录

从源码构建时，在完整工作区的 `r2r/` 目录沿用安装阶段的 Python 虚拟环境，并设置运行时根目录和二进制路径。

```bash
export R2R_RUNTIME_ROOT="$PWD"
export R2R_CLI="$R2R_RUNTIME_ROOT/build-e2e/bin/r2r_cli"
export R2R_DAEMON="$R2R_RUNTIME_ROOT/build-e2e/bin/r2r_daemon"
```

使用 Runtime ZIP 时，在已执行 `setup.sh` 的包根目录改用下列设置。Daemon 自动识别安装目录及包内 Python：

```bash
. venv/bin/activate
export R2R_RUNTIME_ROOT="$PWD"
export R2R_CLI="$R2R_RUNTIME_ROOT/bin/r2r_cli"
export R2R_DAEMON="$R2R_RUNTIME_ROOT/bin/r2r_daemon"
```

为本次练习创建独立目录，之后各节都在该目录执行：

```bash
mkdir -p .local/normalize-app/{primitives,tasks,config,dist}
cd .local/normalize-app
```

最终目录中，`primitives/` 保存实现，`tasks/` 保存业务图，`config/` 保存节点配置和能力清单，`dist/` 保存原语归档。应用文件与运行时源码分开，便于后续复制到目标节点。

## 原语接口与实现

文本整理原语从请求契约接收一个字符串 `text`，再把整理后的字符串写入同名结果通道，供下游引用。下列脚手架命令同时生成这两项声明。

```bash
"$R2R_CLI" new primitive R2R.Acme.Normalize   --author acme --version 0.1.0 --kind handler --dir primitives   --summary '整理文本并返回标准结果'   --request-schema '{"type":"object","required":["text"],"additionalProperties":false,"properties":{"text":{"type":"string"}}}'   --result-channels '[{"name":"text","type":"string"}]'
```

脚手架会把声明写入 `primitives/R2R_Acme_Normalize__acme.py`，因此实现业务时可沿用生成的装饰器和完整 spec，只替换类中的 `serve()` 方法。

```python
def serve(self, request, context):
    if context.cancelled():
        return context.result({}, success=False, message="Cancelled")
    return {"text": request["text"].strip()}
```

脚手架将作者 `acme` 拼成后缀 `__acme`，生成声明版本为 `0.1.0` 的原语。本例从源码发现原语，后面的 Manifest 和任务都使用完整能力 ID `R2R.Acme.Normalize__acme`。

本例的文本处理只需实现 `serve()`。接入依赖模型或设备的实现时，则在 `setup()` 中初始化资源，由 `serve()` 处理每次请求，再通过 `teardown()` 清理。声明契约时，分别描述初始化选项、运行配置和业务请求。具体接口与字段见[原语类型与脚手架](primitives/scaffolding.md)和 [spec 契约](primitives/primitive-spec.md)。

## 本地测试

将工程内的 `primitives/` 加入导入路径后，可以用 SDK 夹具直接检查业务实现和契约，再把通过本地测试的原语交给 Worker。下列脚本在当前工程目录运行。

```bash
python - <<'PYTEST'
import sys
sys.path.insert(0, "primitives")
from R2R_Acme_Normalize__acme import UserPrimitive
from r2r.testing import invoke, PrimitiveTest

assert invoke(UserPrimitive, {"text": "  hello  "})["data"] == {"text": "hello"}
with PrimitiveTest(UserPrimitive) as service:
    assert service.call({"text": "  one  "})["data"] == {"text": "one"}
    assert service.call({"text": "  two  "})["data"] == {"text": "two"}
print("Local checks passed")
PYTEST
```

独立调用与同一实例的连续调用都通过后，即可继续编排任务，让真实 Worker 验证原语发现、调度、依赖与实例管理。如果接入设备或模型，还应补充非法输入、超时和取消测试。见[原语测试与调试](primitives/testing-and-debugging.md)。

## 任务编排

先生成一个普通调用任务，观察 `action + params` 如何调用这个原语：

```bash
"$R2R_CLI" new task --id normalize_once --out-dir tasks   --step clean:R2R.Acme.Normalize__acme   --param 'clean:text=  hello  '
```

再生成共享服务任务，用同一个实例处理两次请求：

```bash
"$R2R_CLI" new task --id normalize_shared --out-dir tasks --template service   --service normalizer:R2R.Acme.Normalize__acme   --call first:normalizer --request 'first:text=  hello  '   --call second:normalizer --request 'second:text=${steps.first.result.text}'
```

对照生成的两个文件，`tasks/normalize_once_tasks.yaml` 用 `action` 直接调用原语，`tasks/normalize_shared_tasks.yaml` 则先在 `services` 定义实例，再用 `service` 发起两次请求。第二次请求通过 `${steps.first.result.text}` 等待并读取第一次调用的结果。在 `graph_version: 2` 中，这个依赖来自结果引用，步骤数组的顺序仅用于排列配置。

为了在运行时核对两个任务是否都返回 `text: hello`，需要把节点能力、原语实现目录和任务目录连到同一个节点配置。基础调用通过后，再按[任务编排](tasks/README.md)扩展更复杂的图。

## 节点配置与能力声明

先在 `config/manifest.yaml` 登记两个任务所引用的能力，让节点能够匹配这个原语。

```yaml
uuid: normalize_tutorial
morphology:
  type: Humanoid
capabilities:
  - id: R2R.Acme.Normalize__acme
    implementations:
      - name: python
        driver: python
        profiles:
          - name: default
            quality: 1.0
            costs: {latency: 0.01, energy: 0.0, compute: 0.0}
```

创建 `config/node.yaml`，指定能力清单、任务目录和原语目录：

```yaml
node:
  manifest_path: manifest.yaml
  log_level: info
network:
  interface_ip: 127.0.0.1
  zenoh:
    mode: peer
    connect: []
    listen_port: 7792
  visualization:
    port: 30982
tasks:
  config_path: ../tasks
extensions:
  python_primitive_dir: ../primitives
  worker_pool_size: 3
  worker_pool_min: 3
  worker_pool_max: 3
collaboration:
  bidding_window_ms: 50
  silent_threshold: 0
  safety:
    min_battery_soc: 0
time_sync:
  enabled: false
daemon:
  socket_path: /tmp/r2r_normalize_tutorial.sock
```

普通任务脚手架默认生成 `Humanoid` 角色要求，本例 Manifest 使用相同类型。用于其他形态时，同时调整任务角色与节点声明。

文件路径按 `node.yaml` 所在目录解析，因此 `../primitives` 指向本工程的实现目录。端口与 Socket 是本教程的独立示例值；同机运行多份练习时为每份配置不同值。生产节点的安全、身份和容量配置见[部署与运行](system/README.md)。

先做离线检查，再启动本次节点：

```bash
"$R2R_CLI" lint --config config/node.yaml
"$R2R_DAEMON" config/node.yaml
```

## 运行与结果核对

另开终端，启用同一 Python 虚拟环境，并从运行时根目录进入 `.local/normalize-app`。这一终端使用以下 SDK 脚本连接节点：

```bash
python - <<'PYRUN'
from r2r import TaskClient, SessionClient

connection = {"socket_path": "/tmp/r2r_normalize_tutorial.sock"}
tasks = TaskClient(**connection)
sessions = SessionClient(**connection)
for task_id in ("normalize_once", "normalize_shared"):
    started = tasks.run(task_id)
    report = sessions.wait(started["session_id"], timeout=30)
    assert report["summary"]["status"] == "COMPLETED", report
    events = sessions.get(started["session_id"], include_events=True)["events"]
    results = [event["result"] for event in events
               if event.get("status") == "COMPLETED" and "result" in event]
    assert {"text": "hello"} in results, report
    print(task_id, started["session_id"], results)
PYRUN
```

启动响应表示请求已受理。脚本用返回的 `session_id` 等待对应会话进入 `COMPLETED`，再读取步骤事件并检查 `text: hello`。应用后续查询状态、读取事件或取消运行时，也使用同一个会话 ID。

任务 YAML 修改后，可以执行 `"$R2R_CLI" --socket /tmp/r2r_normalize_tutorial.sock task reload`，再启动新会话验证。修改原语实现后，本教程在第一个终端用 Ctrl+C 停止节点并重新启动，确保新实现被加载。任务重载与原语发现的具体范围见[任务注册与热重载](tasks/registry.md)。

## 打包与后续开发

完成验证后，在第一个终端用 Ctrl+C 停止节点，再从工程目录打包：

```bash
"$R2R_CLI" pack primitives/R2R_Acme_Normalize__acme.py --out dist/normalize.tar.gz
```

先在目标工程执行 `r2r install normalize.tar.gz --dir primitives`，把原语实现安装到发现目录。由于归档只分发原语能力，部署任务时还需准备相应的 Manifest、任务文件、节点配置和 Python 依赖，再按[应用测试与交付](deployment.md)完成验收。

继续开发时，先从[任务编排](tasks/README.md)了解服务与子流程，再按实际输入选择[数据通信](data-communication/README.md)。需要界面或上层业务控制时进入[应用接口](api/README.md)，需要可视化编辑时进入 [Studio](studio/README.md)。模型、设备和动态交互的完整实现按[示例导航](examples.md)选择。
