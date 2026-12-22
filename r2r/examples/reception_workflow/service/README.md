# Daemon 托管的 VLA 策略切换示例

本例通过真实 Daemon 和独立 Python 受管 Worker 执行模拟动作：同一个 VLA 目标先加载开门策略，
再加载咖啡策略，两次调用复用机器人配置。示例不发送物理设备指令。

从 R2R 源码根目录启动：

```bash
build/bin/r2r_daemon config/r2r_config.yaml \
  --workflow-config examples/reception_workflow/service/deployment.json
```

另一个终端执行：

```bash
build/bin/r2r_cli workflow definitions --json
build/bin/r2r_cli workflow run reception \
  --input examples/reception_workflow/service/input.json \
  --request-key reception_001 --wait --json
build/bin/r2r_cli workflow list --json
build/bin/r2r_cli workflow devices --json
```

完整输出包含 `door.policy=press_door` 和 `coffee.policy=make_coffee`。
同一个请求键重复启动会返回原实例。以新的请求键启动新的接待。

`deployment.json` 的默认持久目录为 `/tmp/r2r-reception-070`，首次创建权限为 0700，
正式部署应改为稳定的数据目录。该目录包含运行日志、授权记录和各 Worker 的动作日志。
路径需足够短以满足 Unix socket 限制。同一设备使用同一个协调服务，避免独立目录造成多套授权。

`workflow calls RUN_ID` 查看单次动作，`workflow events RUN_ID` 查看资源固定和状态事件。
`workflow cancel RUN_ID` 定向取消，`workflow reconcile RUN_ID [--cancel]` 查询未决动作并结束原流程。
原语中的查询字典和停止回执仅用于此模拟，实机实现应由设备驱动确认。

标准开发流程、资源加载器注册、关闭和重启行为见 [服务开发手册](../../../workflow/SERVICE.md)。


接收访客离开事件的版本使用 `reception_events`：

```bash
build/bin/r2r_cli workflow run reception_events \
  --input examples/reception_workflow/service/visitor.json \
  --request-key reception_event_001 --json

# 流程执行期间发布事件；同一次模拟需使用新的 event-id。
build/bin/r2r_cli workflow publish visitor_left \
  --correlation visitor_001 --event-id left_001 \
  --payload examples/reception_workflow/service/input.json --json
```

收到事件后确认当前动作停止，再返回 `status=visitor_left`，不继续执行咖啡节点。
如果停止状态未知，则保留设备占用并进入 NEEDS_ATTENTION。
示例动作默认很快，可调大部署中的 `options.delay_s` 观察中断，修改后需正常关闭并重启 Daemon。

分发包中通过 `./run.sh --workflow-config examples/reception_workflow/service/deployment.json` 启动，
CLI 使用 `./r2r workflow ...`。启动脚本会使用包内默认 Python；自定义环境可追加 `--workflow-python PATH`。
