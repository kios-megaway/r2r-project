# 可配置的音频采集服务 Mock

这个示例展示单个常驻拥有者持续采集，外部 API 修改麦克风配置，然后在安全点重新初始化资源。模拟线程每 100 ms 生成一段音频元数据，发布到配置指定的任务数据源；它不访问 USB 麦克风，也不依赖音频驱动。

原语代码位于 [R2R_Example_ConfigurableAudio.py](primitives/R2R_Example_ConfigurableAudio.py)。将该文件安装到项目的 Python 原语目录，并在 manifest 中声明 `R2R.Example.ConfigurableAudio` 能力后，即可在现有接待任务中增加以下服务：

```yaml
services:
  microphone:
    name: USB 麦克风
    primitive: R2R.Example.ConfigurableAudio
    params:
      config:
        device_name: usb:mock-microphone-001
        sample_rate: 16000
        source: audio_segments
        transcript: 我想喝一杯咖啡
```

`audio_segments` 使用接待任务已经声明的数据源，后续 ASR 的 `on_event` 继续订阅它。服务的有限调用 `request: {}` 返回设备名、采样率和本轮采集段数。测试也支持 `request: {delay_ms: 500}`，用来观察重启等待当前调用完成的情况。单独运行时任务仍需业务步骤维持会话，有限步骤结束后服务会关闭。

```python
from r2r import StepClient

client = StepClient("实际 session_id", "microphone")
state = client.get()
staged = client.configure(dict(state["config"], sample_rate=48000), expected=state)
accepted = client.restart(expected=staged["state"])
ready = client.wait(accepted["operation"]["request_id"])
print(ready["generation"], ready["applied_config"], ready["health"])
```

将 `device_name` 设置为 `unavailable:任意名称` 可以模拟打开失败。服务会保持可查询的 FAILED 状态；重新设置正常名称并请求重启后可恢复。设备锁在初始化前申请，旧采集线程退出后由框架释放。同一系统用户下，使用相同稳定设备 ID 的另一 R2R 采集实例无法同时打开它。

开发者替换为真实音频驱动时，在 `setup()` 中打开设备，在 `teardown()` 中等待线程退出并关闭设备；真实音频通过 Stream / Blob 传输，事件仅携带引用和采样元数据。采集批次 ID 在每次初始化后更换。

完整接口、WebSocket 请求和状态字段见工作区开发手册 `docs/developer-guide/system/step-lifecycle.md`。自动化测试 `r2r_core/tests/test_step_management_e2e.py` 启动真实 Daemon 和 Worker，验证后台采集、配置版本、幂等重启、初始化失败后的修复和终止后查询。
