# 多任务注册、选择与热重载

Daemon 根据节点配置的 `tasks.config_path` 加载一个任务文件，或加载指定目录中的全部任务定义。注册完成后，应用可用同一个 SDK 客户端按任务 ID 启动不同任务，期间保持 Daemon 和 Worker 池运行。配置调用前，还需在节点的 `manifest.yaml` 中声明任务所需的原语能力和硬件信息。

## 任务文件的组织

已有工程可以继续在同一个 `tasks.yaml` 中编写多个任务：

```yaml
# config/node.yaml
node:
  manifest_path: manifest.yaml
tasks:
  config_path: tasks.yaml
```

```yaml
# config/tasks.yaml
tasks:
  - id: reception
    name: 迎宾接待
    steps:
      - step_id: start
        action: R2R.Example.ConfigurableModel
        params: {value: 3}
  - id: patrol
    name: 展厅巡检
    steps:
      - step_id: start
        action: R2R.Example.ConfigurableModel
        params: {value: 5}
```

`reception` 和 `patrol` 在同一文件中注册，并共用一个 Mock 原语。换成实际迎宾和巡检流程后，应在 `manifest.capabilities` 中声明两个任务所需的全部原语能力。普通步骤、服务调用和意图仲裁任务均按任务 ID 注册。

新工程推荐使用专用任务目录：

```yaml
# config/node.yaml
tasks:
  config_path: ../tasks
```

```text
project/
├── config/
│   ├── node.yaml
│   └── manifest.yaml
└── tasks/
    ├── reception.yaml
    └── patrol.yaml
```

目录会递归加载 `.yaml`、`.yml`、`.json` 文件，按稳定顺序处理。每个文件可以使用 `tasks:` 列表，也可以直接写一个带 `id` 的任务对象。目录应专门存放待加载的任务文件；节点配置、manifest、示例变体和备份 JSON 分别存放在其他目录。目录中的符号链接会被拒绝。

也可以显式配置多个文件或目录：

```yaml
tasks:
  config_paths:
    - ../tasks/reception.yaml
    - ../tasks/patrol.yaml
    - ../shared_tasks
```

`config_path` 与 `config_paths` 互斥，路径均相对节点配置文件目录解析。同一批任务来源中，任务 `id` 必须唯一；不同文件重复定义同一个 ID 会报错。不同任务内部可以使用相同 `step_id`，运行时通过会话隔离。

## CLI 选择任务

Daemon 启动一次后执行：

```bash
r2r_cli task list
r2r_cli task get reception
r2r_cli task run reception
r2r_cli task run patrol
```

`task list` 提供任务 ID、显示名称、来源路径及注册表修订号。`task run` 返回本次 `session_id`，可继续执行：

```bash
r2r_cli session <session_id>
r2r_cli cancel <session_id>
```

旧的 `list tasks`、`run <任务ID> [--wait]` 和 `execute_task <任务ID>` 保持兼容。`task run` 为已注册的普通任务、service 任务和仲裁任务提供统一启动入口。Tab 补全支持任务 ID 和 `task load` 的文件路径。

运行一个新任务不会自动取消其他会话。对于需要独占同一 USB 设备或机械臂的两个任务，先取消旧会话，确认其设备拥有者完成清理，再启动新任务。会话取消确认与设备释放是两个时刻，设备状态查询继续使用已有 `step_get` 或设备管理接口。物理设备清理失败应按设备生命周期规则处理。

## 任务热重载

修改、增加或删除已配置任务目录中的文件后执行：

```bash
r2r_cli task reload
```

本操作重新读取任务来源并原子替换注册表，具有以下行为：

- 已运行会话继续使用启动时捕获的任务定义，新定义只影响下一次启动。
- 已从任务来源删除的任务从列表移除。手工列出的文件缺失则重载失败；目录内删除某个任务文件属于正常更新。
- 任一文件损坏、任务 ID 冲突或事务期间发生并发修改时，本次重载失败，保留原注册表。
- 热重载只更新任务定义，不会调用整个工程重载、重建能力目录或重启 Worker。

临时增加其他任务文件或目录可以使用：

```bash
r2r_cli task load /opt/robot/tasks/drinks.yaml
r2r_cli task load /opt/robot/shared_tasks
```

`task load` 合并加载来源中的任务，并记住该来源。后续 `task reload` 重新读取配置和运行中加载过的所有来源。单个文件的更新可以重复加载同一路径；若要同步删除任务，使用完整 `task reload`。同一个 ID 属于另一文件时拒绝覆盖。

`task remove <ID>` 只从当前注册表删除定义，不会取消已有会话，也不会删除磁盘文件。后续重载会恢复仍在来源文件中的定义。

## Python SDK

```python
from r2r import TaskClient, DaemonClient

connection = dict(socket_path='/tmp/r2r_daemon.sock')
# local_auth 开启时添加 token='本地令牌'
tasks = TaskClient(**connection)

for item in tasks.list()['tasks']:
    print(item['name'], item['id'], item['source'])

first = tasks.run('reception')
print(first['session_id'])

# 读取已保存的新任务，复用现有 SDK 客户端。
tasks.load('/opt/robot/tasks/drinks.yaml')
tasks.reload()
```

已有动态编辑器也可以直接提交任务 JSON：

```python
created = tasks.register({
    'name': '临时模型测试',
    'steps': [{
        'step_id': 'predict',
        'action': 'R2R.Example.ConfigurableModel',
        'params': {'value': 7}
    }]
})
task_id = created['task']['id']  # 未传 id 时 SDK 自动生成 UUID
run = tasks.run(task_id)
```

带同一个 `plan.id` 再次注册会更新该定义，保持 ID 稳定。`TaskClient` 自动读取修订号进行并发保护，也可通过 `expected=tasks.list()` 显式使用已读取的版本；修改冲突返回 `REVISION_CONFLICT`，SDK 不会自动重试或重复启动任务。`TaskClient` 默认调用超时为 60 秒，可按任务编译和竞价耗时调整。

旧的进程内 `r2r_py.Node` 也支持 `list_tasks()`、`load_tasks(path)` 和 `reload_tasks()`，原有 `inject_task_json()` 可注册多个任务。新应用优先使用 Daemon 外部 SDK。

## 外部 API

接口遵循统一的 [外部 API 格式](../api/resources.md)，可通过 Unix Socket 或 WebSocket 调用。任务定义 ID 字段统一使用 `task_id`；旧命令中的 `task_name` 保持兼容，它实际同样查找注册 ID。

| 命令 | `params` | 返回 `data` |
|---|---|---|
| `task_list` | 无 | `revision`、`tasks: [{id,name,source}]`、`sources` |
| `task_get` | `task_id` | `revision`、`task: {id,name,source,plan}` |
| `task_load` | `source`、`expected_revision` | 更新后的注册表摘要 |
| `task_reload` | `expected_revision` | 更新后的注册表摘要 |
| `task_register` | `plan`、`expected_revision` | `revision`、已登记任务；省略 ID 时自动生成 |
| `task_remove` | `task_id`、`expected_revision` | `revision`、已删除的 `task_id` |
| `task_run` | `task_id`、可选 `params`、可选 `expected_revision` | `session_id`、`task_id`、使用的注册表 `revision` |

修改定义的 API 要求提供 `expected_revision`，CLI 与 SDK 会自动填写。任务启动与注册表修改分别使用执行接口和管理接口，启动时的修订号检查保证运行的是提交者所见的定义。启动后即使定义被修改或删除，本次会话仍使用已捕获的副本。

`task_run` 的 `params` 沿用运行时参数合并规则，任务级 `input` 与步骤参数按各自的合并规则处理。

`task_load` 和 `task_reload` 先校验任务文件结构、ID 和一致性，`task_register` 和 `task_run` 还会调用现有计划校验器检查原语及连线。这些校验针对定义与连线，设备和模型能否打开则在实例初始化时确定，可通过 `session_report` 和 `step_get` 查询结果。

`task_run` 在任务编译及派发后返回会话标识；启动失败时，`error.code` 为 `TASK_START_FAILED`，若已生成会话，还会通过 `data.session_id` 提供对账入口。网络超时后，应先查询已生成的会话，确认实际执行情况，再决定后续操作。取消、重试和切换任务均由调用方显式发起。

所有新增 `task_*` 接口在 `local_auth` 开启时要求有效 `params.__token`。常见错误包括 `TASK_NOT_FOUND`、`TASK_SOURCE_NOT_FOUND`、`DUPLICATE_TASK_ID`、`INVALID_PLAN` 和 `REVISION_CONFLICT`。

## 保存与恢复

任务文件是持久化来源，`task_load` 记住的额外路径、`task_register` 的内联定义和 `task_remove` 的结果只保存在当前 Daemon 注册表中，不会自动回写节点配置或任务文件。因此，完整 `task reload` 会以记住的文件来源重新构建注册表，移除仅存在于注册表中的内联任务，并覆盖文件任务的临时修改。节点重启或整个工程重载后，则从节点配置指定的来源重新加载。

推荐预先配置一个 `tasks/` 目录。编辑器将任务保存到该目录后，调用 `task_reload` 即可使用新增任务，下一次启动也能从同一目录恢复；后续新增任务可继续复用该目录配置。任务热重载更新任务定义；新增原语能力与 Python 环境按工程加载及环境部署流程处理。

当前每个文件最大 4 MiB，注册表最多 1024 个任务、128 个文件/目录来源、32 MiB 规范化任务内容，单个扫描目录最多 1024 个任务文件。完整示例位于 `r2r/examples/multi_task_runtime/`，真实 Daemon/Worker 测试覆盖多任务选择、热重载、配置损坏回退、并发修改、运行中删除定义和 CLI 调用。
