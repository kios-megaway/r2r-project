# 通过外部 API 切换资源的原语

本例使用同一个 Python 原语在普通调用和常驻 service 中推理，资源是 JSON mock 权重。它展示资源导入、绑定、重启加载和状态查询，不需要 GPU 或真实模型。

包结构为 `policy/resource.json` 和 `policy/files/weights.json`。描述内容：

```json
{"schema_version":"r2r.resource.v1","id":"mock-policy","kind":"weights","version":"1","uri":"bundle://files/weights.json","loader":"json"}
```

权重内容为 `{"scale":2,"bias":1}`，输出满足 `prediction = value * scale + bias`。

将 `primitives/R2R_Example_ConfigurableModel.py` 放入工程 Python 原语目录，并在 manifest 声明 `R2R.Example.ConfigurableModel` 能力。常驻服务任务可以写为：

```yaml
services:
  inference:
    primitive: R2R.Example.ConfigurableModel
    params:
      config:
        device: cpu
        weights: ""  # 空引用使用默认 mock 权重，可启动后通过 API 绑定
steps:
  - step_id: predict
    service: inference
    request:
      value: 3
```

实际管理时应在仍运行的会话中操作，例如把此服务加入迎宾任务。一次推理后立即结束的任务不保留在线管理入口。

```python
from r2r import ResourceClient, StepClient

connection = dict(socket_path='/tmp/r2r_daemon.sock')  # 开启 local_auth 时增加 token
packages = ResourceClient(**connection)
package = packages.import_package('/opt/uploads/policy')
service = StepClient('正在运行的会话ID', 'inference', **connection)
config = service.bind_resource('weights', package['package_id'], expected=service.get())
operation = service.restart(expected=config['state'])
ready = service.wait(operation['operation']['operation_id'])
print(ready['applied_resource_bindings'])
```

修改权重后用新的操作 ID 再次导入，得到新的包标识。重新绑定、重启即可更换。`bind_resource` 只修改 `weights` 字段，保留 `device`。有业务加载要求的资源使用自定义 `ResourceLoader`；API 与该流程相同。

真实 Daemon/Worker 验收：

```bash
ctest --test-dir build-e2e --output-on-failure -R '^(resource_store|step_management_e2e)$'
```

集成测试还覆盖无法加载的权重、失败后恢复、内容被篡改、重复请求、鉴权，以及 WebSocket 与 Unix Socket 的响应格式。WebSocket 验收使用标准库实现协议握手，无需额外客户端库。
