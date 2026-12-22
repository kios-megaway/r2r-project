# 一个运行时中的多个任务

本例在一个 Daemon 和 Worker 池中注册两个任务，分别演示普通调用和 service 调用。两者复用 `configurable_resource_service` 中的 JSON mock 模型原语，无需模型框架。

从仓库根目录启动一次：

```bash
build-e2e/bin/r2r_daemon examples/multi_task_runtime/config/node.yaml
```

另开终端选择要执行的任务：

```bash
build-e2e/bin/r2r_cli --socket /tmp/r2r_multitask.sock task list
build-e2e/bin/r2r_cli --socket /tmp/r2r_multitask.sock task run policy_once
build-e2e/bin/r2r_cli --socket /tmp/r2r_multitask.sock task run policy_service
```

`task run` 返回 `session_id`，使用 `session <session_id>` 查看结果。默认 mock 权重 `scale=1, bias=0`，两个任务分别输出 3 和 5。选择任务无需修改 manifest，也无需重启 Daemon。

修改任务文件或在 `tasks/` 中增加任务文件后执行：

```bash
build-e2e/bin/r2r_cli --socket /tmp/r2r_multitask.sock task reload
```

加载其他目录可用 `task load /absolute/path/to/tasks`。后续 `task reload` 同时读取原配置和本次加载的来源。重载原子更新任务定义；任一文件损坏或同 ID 定义冲突会保留旧注册表。已运行会话继续使用原定义。

Python 外部 SDK：

```python
from r2r import TaskClient

client = TaskClient(socket_path='/tmp/r2r_multitask.sock')
print(client.list())
run = client.run('policy_service')
print(run['session_id'])
client.reload()
```

当前热加载来源和 API 内联定义属于当前 Daemon 的任务注册表。节点重启时仍从 `node.yaml` 配置的任务文件或目录恢复，因此长期使用的任务应保存在 `tasks/` 下。这里采用目录配置，新增文件后只需热重载。
