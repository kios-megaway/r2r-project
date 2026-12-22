# 单文件原语

`R2R_Example_Text__demo.py` 声明完整接口，通过同一个 `serve()` 实现普通步骤和常驻服务调用。示例只依赖 R2R Python SDK，可用于从单文件开发开始验证配置、请求输入和命名结果。

## 本地验证与函数式原语

安装 SDK 后，可在本目录执行以下代码，无需启动 Daemon：

```python
from r2r.testing import invoke, PrimitiveTest
from R2R_Example_Text__demo import Text
from R2R_Example_Echo__demo import echo

assert invoke(Text, {"text": "world"}, config={"prefix": "Hello ", "case": "upper"})["data"]["text"] == "Hello WORLD"
with PrimitiveTest(Text) as service:
    assert service.call({"text": "one"})["data"]["call_index"] == 1
    assert service.call({"text": "two"})["data"]["call_index"] == 2
assert invoke(echo, {"text": "hello"})["data"] == {"text": "hello"}
```

`R2R_Example_Echo__demo.py` 展示无状态函数写法，完整六字段声明仍为必填。函数通过 `request_handler=True` 选择请求处理模式，显式 `request_schema` 负责类型、默认值和必填检查，函数参数与其属性一一对应，可选 `context` 接收调用上下文。函数也支持普通步骤和共享服务，并沿用相同的 `pack/install` 命令。类型标注不代替接口声明。

测试夹具验证 SDK 契约和 `setup/teardown`，设备与传输依赖需替换；Worker 路由和调度仍通过集成测试验证。

## 创建与安装

以下命令从应用工程根目录执行，`r2r` 表示当前环境中的 CLI。

```bash
# 新原语默认生成一个 .py；--service 生成共用生命周期与请求处理模板。
r2r new primitive R2R.Example.Text --author demo --service --dir primitives/python

# 开发完成后，按文件路径或完整原语 ID 打包。
r2r pack primitives/python/R2R_Example_Text__demo.py --out text.tar.gz
r2r pack R2R.Example.Text__demo --dir primitives/python --out text.tar.gz

# 目标工程使用相同安装入口。也可以直接安装本机 .py。
r2r install text.tar.gz --dir primitives/python
r2r install /path/to/R2R_Example_Text__demo.py --dir primitives/python
```

要运行本目录提供的实现，可将其复制到工程的原语目录，或直接将最后一条命令的源路径指向本文件。脚手架生成的是待填写的模板，不包含本示例的文本格式化业务。

打包时会在临时目录中将源文件封装为标准目录包，自动生成 `r2r_package.yaml`，原 `.py` 保持不变。安装后使用目录形态，原语 ID 和任务引用保持一致。若同 ID 已有文件或目录，默认拒绝覆盖；`--force` 在新内容通过校验后替换旧形态，避免两份定义同时存在。

在节点 manifest 的 `capabilities` 中声明 `id: R2R.Example.Text__demo`，再执行 `project reload` 重新发现原语。第三方库由目标 Python 环境提供，安装原语时不会自动安装依赖。

## 同一原语的两种调用

```yaml
tasks:
- id: text_example
  graph_version: 2
  services:
    formatter:
      primitive: R2R.Example.Text__demo
      params:
        config: {prefix: 'Hello ', case: upper}
  steps:
  - step_id: ordinary
    action: R2R.Example.Text__demo
    params:
      config: {prefix: 'Hello ', case: upper}
      text: world
  - step_id: first
    service: formatter
    request: {text: world}
  - step_id: second
    service: formatter
    depends_on: [first]
    request: {text: visitor}
```

`ordinary` 和 `first` 均返回 `{text: 'Hello WORLD', call_index: 1}`，`second` 返回 `{text: 'Hello VISITOR', call_index: 2}`。后两次调用复用同一个常驻实例，普通步骤按有限调用生命周期执行。下游统一通过 `steps.<步骤ID>.result.text` 读取结果。

## 扩展为目录包

单文件同样可以使用 `config_schema`、资源引用、信号和可选仲裁接口。模型权重等共享资源通过标准资源层加载，第三方库由 Python 环境管理。当实现需要相对导入内部模块或携带随包资源时，将代码移入同名目录的 `primitive.py`，在 `__init__.py` 中导出 `UserPrimitive`，并保持装饰器 ID 与接口不变。源码目录中每个 ID 只保留一种形态。

打包采用离线语法与声明校验，不导入业务模块或加载模型。可分发声明应使用字面量或模块常量；运行时的模型、设备初始化仍需在目标环境测试。普通调用、服务调用和仲裁能力均由同一套运行时接口确定。
