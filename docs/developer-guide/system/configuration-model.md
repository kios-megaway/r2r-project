# 配置模型与能力绑定

原语契约声明可调用能力，Manifest 声明节点具备的能力，Task 再用完整能力 ID 绑定实际调用。节点配置将三者加载到同一运行时，因此应先核对能力 ID，再配置执行环境、节点约束和数据连线。概念与字段分别见[核心概念](../concepts.md)、[任务编排](../tasks/step-graphs.md)和[多任务管理](../tasks/registry.md)。

## 1. 三样东西，各管一段

| 文件 | 是什么 | 回答的问题 | 谁写 |
|------|--------|-----------|------|
| **原语**（`.py`，`@r2r.primitive`） | 一个可执行能力的**实现 + 接口声明（spec）** | 「这段代码做什么、要什么参数、收发哪些信号/数据」 | 原语开发者 |
| **Manifest**（YAML） | 本节点**声明自己拥有哪些能力**及成本/质量 | 「这台机器能干哪些活、干得多好多贵」 | 部署者 / 节点属主 |
| **任务**（`tasks.yaml`） | 把若干原语**编排成 DAG**，连上依赖与数据通道 | 「按什么顺序、用哪些原语、数据怎么流」 | 任务编排者 |

一句话概括三者关系：

```
原语声明能力（我会做 X）
   │  名字对应
Manifest 声明拥有（这台机器有 X 能力，成本 c、质量 q）
   │  名字对应
任务引用能力（第 step_a 步用 X，参数 p，输出接到通道 y）
```

**三处名字必须一致**，这是把它们焊在一起的关键（见 §2）。

---

## 2. 能力标识的一致性

同一个能力标识（如 `R2R.Test.SignalProducer`）在三处出现，**必须逐字相同**：

**① 原语装饰器 `name`** —— daemon 扫描 `python_primitive_dir` 时按它注册：

```python
@r2r.primitive(
    name="R2R.Test.SignalProducer", version="0.1.0", author="R2R",   # ← 注册名
    cost=0.1,
    spec={ ... }
)
class R2R_Test_SignalProducer(R2RPrimitiveBase):
    ...
UserPrimitive = R2R_Test_SignalProducer   # Worker 兼容别名，必写
```

**② Manifest capability `id`** —— 节点声明「我有这个能力」及打分用的成本/质量：

```yaml
capabilities:
  - id: "R2R.Test.SignalProducer"        # ← 必须等于原语 name
    description: "Signal producer for testing"
    implementations:
      - name: "python"
        profiles:
          - name: "default"
            quality: 0.95
            costs: { latency: 0.1, energy: 0.1 }
```

**③ 任务中的能力绑定**。普通步骤的 `action` 或单原语服务定义的 `primitive` 引用完整能力 ID；服务调用步骤的 `service` 引用本任务的服务 ID。普通调用示例：

```yaml
steps:
  - step_id: "step_a"
    action: "R2R.Test.SignalProducer"    # ← 必须等于原语 name / manifest id
    params: { signal_name: "a_complete", message: "Step A done" }
```

### 标识不一致的运行表现

| 缺哪处对齐 | 后果 | 现象 |
|-----------|------|------|
| `action` 在 **manifest 中缺少对应 capability** | STSA 竞价直接拒标，该节点不参与该步骤分配 | 日志 `[STSA-Bid] REJECT: Capability '<id>' not found in manifest`（`stsa_bidder.cpp`）。单节点集群会无人中标 |
| `action` 对应的**原语没被发现**（文件不在 `python_primitive_dir`、没 `UserPrimitive` 别名、装饰器 name 写错） | 拿不到 spec，计划校验/执行失败 | `list_primitives` 里看不到它；执行期报找不到原语 |
| **manifest 已声明、原语实现缺失**（声明了能力但没实现） | 中标后执行阶段找不到实现而失败 | 竞价能过，`UNIT` 阶段失败 |

Manifest 声明节点可提供的能力及调度属性，原语提供实际实现与接口契约。两者通过完整能力 ID 关联，发布和安装时应同步核对能力声明、实现文件与接口契约。

---

## 3. 端口：原语 spec 与任务配置的对应

名字对齐只解决「用哪个原语」。**数据和信号怎么连**，靠原语 spec 里声明的
**端口（port）** 和任务配置里的**映射**配合。

原语 spec 有六个必填字段，其中四个是端口声明：

| spec 字段 | 含义 | 任务配置里对应的映射键 |
|-----------|------|----------------------|
| `args` | 运行参数 | `params:` |
| `inputs` | 输入数据端口（流/blob 入口） | `inputs:` （端口 → 通道名） |
| `outputs` | 输出数据端口 | `outputs:` （端口 → 通道名） |
| `emits` | 会发出的信号端口 | `emits:` （端口 → 信号名） |
| `waits` | 会等待的信号端口 | `waits:` （端口 → 信号名） |

> `summary` 是第六个必填字段，用一句话描述原语用途。

### 为什么要「端口 → 名字」这层映射

原语只认**端口名**（自己 spec 里声明的、稳定的局部名），**不认**运行时的
具体信号/通道名。任务配置负责把端口名映射到本次编排里真实的名字。这样**同一个
原语可通过任务配置接入不同的上下游**，复用同一实现。

```
原语内部： self.emit_signal("done", data)        # 只认端口名 "done"
                    │  任务配置查映射 emits.done
任务配置： emits: { done: "a_complete" }          # done → 本次任务的信号名
                    │
运行时：   实际发出信号 "a_complete"
```

`wait_signal` / `inputs` / `outputs` 同理：原语用端口名读写，任务配置把端口名接到
具体信号名或数据通道名上。详见
[信号与同步](../primitives/signals-and-sync.md)、[数据通信](../data-communication/README.md)。

### 直接模式（向后兼容，不推荐）

如果 `emit_signal(x)` 的 `x` **不在** spec 声明的端口里，框架进入「直接模式」：
把 `x` 当**真实信号名**直接发，但会校验 `x` 是否在 `spec.emits` 里声明过 ——
没声明就抛 `RuntimeError: Signal '<x>' not declared in spec.emits`。系统信号
（`__start__`/`__success__`/`__failure__`/`__progress__`）走特例、总是允许。

这条正是下面这个真实缺陷的成因。

---

## 4. 一个完整例子（`dag_test`）

用仓库里真实的 `config/test_dag_tasks.yaml` 的 `dag_test` 任务走一遍。它的 DAG：

```
        step_a (SignalProducer)
        │ 发出 a_complete
   ┌────┴────┐
 step_b     step_c   (都 wait a_complete)
   │           │  各发 b_complete / c_complete
   └────┬──────┘
     step_d (Marker)   wait AND[b_complete, c_complete]
```

任务配置（节选，对照 §3 的映射键）：

```yaml
tasks:
  - id: "dag_test"
    type: "graph"
    steps:
      - step_id: "step_a"
        action: "R2R.Test.SignalProducer"     # ② 名字对齐
        params: { signal_name: "a_complete" } # args 映射
        emits:  { done: "a_complete" }         # emits 端口 done → 信号 a_complete

      - step_id: "step_b"
        action: "R2R.Test.SignalConsumer"
        waits: { start: "a_complete" }       # waits 端口 start → 等信号 a_complete
        emits:   { done: "b_complete" }

      - step_id: "step_d"
        action: "R2R.Test.Marker"
        waits:
          start: { and: ["b_complete", "c_complete"] }   # AND 依赖
```

对应的 manifest（`config/test_dag_manifest.yaml`）必须声明用到的每个 capability
（`R2R.Test.SignalProducer` / `SignalConsumer` / `Marker`），否则对应步骤无人中标。

### 一个常见陷阱：原语直接发信号名，绕过端口映射

上面 `step_a` 的配置侧是对的：`emits: { done: "a_complete" }` 把端口 `done` 映射到
信号 `a_complete`。原语代码未配合端口机制时，运行期会抛出异常：

```
RuntimeError: Signal 'a_complete' not declared in spec.emits.
  Declared emits: ['done', 'task_ready', '__success__', ...]
```

根因是 §3 讲的端口机制：

- 原语代码若写 `self.emit_signal(self.params["signal_name"])`，发出的是**参数值**
  `"a_complete"`；它表示映射后的信号标识。
- `"a_complete"` 不属于该原语声明的端口（它声明的是 `done` / `task_ready`），于是进入
  **直接模式** → 校验 `spec.emits` → 缺少 `a_complete` → 抛异常。

**正确写法**：原语发**端口名**，由任务配置做映射：

```python
# 错：直接发经过映射后的信号名，绕过了端口机制
self.emit_signal(self.params["signal_name"])     # "a_complete"

# 对：发端口名，框架按任务配置 emits.done 映射成 a_complete
self.emit_signal("done", data)
```

原则：**原语代码里只出现端口名，真实信号/通道名只出现在任务配置里**。把二者混在一起
（让原语从参数拿信号名再直接发），就绕开了端口映射，既失去可复用性，又会撞上 spec
校验。修法：让原语改发 `done`，或在 `spec.emits` 里补声明 `a_complete`。

---

## 5. daemon 配置如何把三者装到一起

一个 daemon 配置（YAML）用三个字段分别指向三样东西：

```yaml
node:
  manifest_path: "unitree_g1.yaml"          # → Manifest（本节点能力）
tasks:
  config_path: "tasks.yaml"                 # → 任务 DAG 定义
extensions:
  python_primitive_dir: "../primitives/python"   # → 扫描此目录发现原语
```

启动时 daemon：**扫 `python_primitive_dir` 注册原语 → 读 `manifest_path` 建立能力
目录 → 读 `config_path` 载入任务**。三者的名字对齐关系（§2）就在这一刻生效。

**所有相对路径均相对配置文件所在目录解析**。路径规则、字段全集、
多进程环境变量见 [interfaces.md](interfaces.md#4-配置文件)。

### 工程：把这一整套收进一个目录

上面这套（config + manifest + tasks + 原语 + 命名环境）散落各处、靠相对路径隐式串
起来。`r2r_cli project` 把它们正式化成一个**自包含工程目录** + `project.yaml` 总入口：

```
<proj>/project.yaml            # 总入口：名字/网络/环境清单/各部分路径
       config/{node,manifest,tasks}.yaml
       primitives/python/      # 原语平铺于此
       venvs/<env>/            # 命名环境
```

正因为相对路径相对 config 目录解析，工程内 `config/node.yaml` 里
`manifest_path: manifest.yaml`、`tasks.config_path: tasks.yaml`、
`python_primitive_dir: ../primitives/python` 天然全落在工程内。`project create` 走
向导生成整套（能力从原语自动登记进 manifest，省去手写），`project export/import`
连同命名环境依赖整体迁移。命令详见 [CLI §2.8](cli.md)。

### 排查名字不对齐

最省事的做法是起 daemon **之前**先离线 lint —— 秒级、不连 daemon，直接把三处名字
不对齐、manifest capability 误用 `name:`、原语未平铺等静态错报出来：

```bash
./build/bin/r2r_cli lint --config daemon_config.yaml
# 也可不用 config、直接指定三者：
#   r2r_cli lint --tasks tasks.yaml --manifest node.yaml --primitives-dir primitives/python
```

启动 Daemon 后，可通过以下一次性命令检查运行状态：

```bash
./build/bin/r2r_cli list primitives   # 原语发现成功了吗？
./build/bin/r2r_cli list tasks         # 任务载入了吗？
./build/bin/r2r_cli status             # 节点/能力状态
# 竞价拒标看 daemon.log： [STSA-Bid] REJECT: Capability '...' not found in manifest
```

---

## 6. 配置检查清单

1. **原语**：`@r2r.primitive(name="X", version="0.1.0", author="R2R", spec={六字段})`，文件平铺在
   `python_primitive_dir`，结尾 `UserPrimitive = 类名`。
2. **Manifest**：`capabilities` 里加 `id: "X"` + `implementations/profiles`。
3. **任务**：step 的 `action: "X"`；用 `params/inputs/outputs/emits/waits`
   把端口接到具体参数/通道/信号名。
4. **名字三处一致**（原语 name = manifest id = 任务 action）。
5. **原语代码里只用端口名**收发信号/数据，真实名字留在任务配置里。
6. 提交前 `r2r_cli lint --config daemon_config.yaml` 静态自查；起 daemon 后再用
   `r2r_cli list primitives` / `list tasks` / `status` 对照运行期状态。

---

**下一步**：[写原语](../primitives/README.md) · [信号与同步](../primitives/signals-and-sync.md)
· [数据通信](../data-communication/README.md) · [执行流程](execution-flow.md)

## 服务、任务与实例配置

`services` 位于 Task 定义，声明可复用的服务；普通步骤调用 `action`，服务步骤用 `service` 引用定义。节点配置的 `tasks` 来源可注册多个任务，Manifest 集中描述节点能力。服务调用、内部组合和公开通道见[服务定义](../tasks/services.md)。

任务文件可通过 `task reload` 更新，已运行会话保留原定义。原语配置由 `config_schema` 声明，修改后按实例能力显式重启；资源安装独立于模型加载。相关流程见[任务管理](../tasks/registry.md)和[实例管理](../api/instances.md)。
