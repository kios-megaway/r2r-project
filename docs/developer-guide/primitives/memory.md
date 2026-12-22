# LLM 会话 Memory

Daemon 维护 Memory，使 Python 和 C++ 原语、外部 SDK 与 CLI 可以通过同一套版本化 API 读写标准消息。原语按业务选择私有历史或共享会话，再把取出的历史交给模型客户端。

## 原语接入

Python 请求原语在 `serve()` 中调用：

```python
def serve(self, request, context):
    history = self.memory()
    reply = history.run(
        request['text'],
        self.complete,
        request_id=context.invocation_id,
        cancelled=context.cancelled,
    )
    return {'text': reply['content']}
```

`run()` 读取已有历史并拼接本轮输入，再调用原语提供的 `self.complete(messages)`。适配函数接收消息数组并返回文本或完整的 `assistant` 消息。模型客户端与连接池可在 `setup()` 创建，并在 `teardown()` 关闭。调用成功后，`run()` 原子提交完整的用户消息与回复。模型异常或调用取消时，已保存的历史保持原样。

可直接运行的模拟原语和两轮任务位于[共享会话示例](../../../r2r/examples/shared_llm_memory/README.md)。示例中的回调不访问网络，替换 `complete()` 即可接入实际模型。普通原语、共享服务和自定义仲裁原语均可使用基类的 `memory()`。

## 会话范围

| Python 入口 | 实际 namespace | 用途 |
| --- | --- | --- |
| `self.memory()` | `session/<session_id>/step/<step_id>` | 当前原语实例所属步骤的私有历史 |
| `self.memory('planning')` | 同上，key 为 `planning` | 同一步骤的独立对话 |
| `self.memory(shared='dialogue')` | `session/<session_id>/shared/dialogue` | 同一任务会话中多个步骤或服务协作 |
| `MemoryClient().conversation('app/reception/user/42', 'dialogue')` | 调用者明确指定 | 跨任务运行的业务会话 |

`shared` 是非空、无 `/` 的名称片段。namespace 和 key 均为 1 至 256 个 UTF-8 字节。它们用于逻辑寻址，存储路径与访问权限由 Daemon 部署管理。应用应从可信的业务身份构造用户命名空间，为不同用户和机器人明确划分共享范围。

默认私有范围不会自动跨两次任务运行继承。服务重启后，在同一 namespace/key 和有效期内可恢复原历史；任务结束不立即删除历史，写入 TTL 或显式删除决定保留时间。新的业务会话可以改用新 key。`open()` 在会话已存在时保留其历史、容量设置和到期时间。

## 快照与提交

`run()` 适合普通聊天，工具调用、多阶段推理或自定义摘要可使用底层 API：

```python
from r2r import MemoryClient

history = MemoryClient().conversation('app/reception/user/42', 'dialogue')
before = history.snapshot()
messages = history.messages(before, system='You are a reception assistant.')
messages.append({'role': 'user', 'content': 'Where is the meeting room?'})
assistant = complete(messages)
history.append(
    [messages[-1], {'role': 'assistant', 'content': assistant}],
    expected=before,
    request_id='request-001',
)
```

快照包含 `schema_version: r2r.memory.v1`、`namespace`、`key`、`memory_id`、`revision`、`turns`、容量及更新时间、到期时间。每个 turn 包含 `messages`、`request_id`、`metadata` 和 `created_at_ms`。消息支持 `system/developer/user/assistant/tool` 角色、文本或多模态 content 数组，以及 assistant `tool_calls` 和 tool `tool_call_id`。

一次 `append()` 保存一个完整 turn，可包含一次工具交互的多条消息。`memory_id` 标识本次会话世代，`revision` 标识历史版本。修改操作同时校验两者，旧快照写入同名重建会话时会返回冲突。模型推理期间不持有数据库锁。

同一 `request_id`、相同参数的 `append/replace/clear` 重试返回原收据，`duplicate=true`。相同 ID 携带不同内容会返回 `MEMORY_IDENTITY_CONFLICT`。并发写入导致版本变化时，底层 API 返回 `MEMORY_CONFLICT`，`run()` 将其转换为 `MemoryConflict`。调用者应重新读取并作业务决策，SDK 不自动重做模型请求或设备动作。

写入响应丢失时，Python 会抛出带原始提交内容的 `MemoryCommitUnknown`：

```python
from r2r import MemoryCommitUnknown

try:
    reply = history.run(text, complete, request_id=request_id)
except MemoryCommitUnknown as error:
    receipt = error.retry()
    # Recover the final assistant message from error.pending['messages'].
```

`retry()` 仅重新提交同一份历史修改，不调用模型。调用者可保留异常中的 `pending` 请求，在连接恢复后重试。`run()` 对仍保留在历史中的重复请求直接返回已有回复；被显式压缩或清除的 turn 不再提供这种回放。持久化提交收据仍会阻止相同 ID 被改写，Memory 的去重针对历史提交，模型调用的幂等与重试需由应用在模型适配层实现。

## 上下文与容量

`messages()` 默认投影最近的完整 turn，上限为 128 KiB UTF-8 JSON。`run(max_context_bytes=...)` 将本轮输入计入该预算。投影只减少本次传给模型的历史，存储中的原记录保持不变。如果最新 turn 本身超出预算，接口报错，由原语显式摘要或调大预算，保持工具调用链完整。

该预算按序列化字节计量。模型分词、上下文窗口、输出 token 限制和计费由模型适配层管理。多模态消息宜保存受控的图片或媒体引用，大幅图像、音视频和权重继续使用数据通道或资源存储。

| 限制 | 默认值 | 可设置范围 |
| --- | --- | --- |
| `ttl_seconds` | 86400 秒 | 1 至 31536000 秒 |
| `max_turns` | 128 | 1 至 1024 |
| `max_bytes` | 1 MiB | 1 KiB 至 2 MiB |
| 节点会话总数 | 1024 | 内核固定上限 |
| 节点历史总量 | 256 MiB | 内核固定上限 |
| 单会话修改收据 | 4096 | 内核固定上限 |

TTL 从创建或成功的新历史修改开始计时，读取、重复提交及重新打开现有会话不延长 TTL。到期后读取返回 `MEMORY_EXPIRED`；显式 `open()` 可建立新世代。`gc()` 和打开会话时清理到期记录，无后台扫描线程。

容量耗尽返回 `MEMORY_LIMIT`，历史保持原样。原语可用 `replace(summary_messages, expected=..., request_id=...)` 原子压缩，用 `clear()` 清除内容，或切换新会话。压缩和清除保留修改收据；达到收据上限时需要建立新的会话。`delete(expected=...)` 删除会话及其收据，调用者应查询结果处理响应丢失，删除结果通过当前会话状态确认。

## C++ 接入

```cpp
auto history = ctx.memory("default", "dialogue");
auto before = history.snapshot();
auto messages = r2r::Memory::messages(before);
messages.push_back({{"role", "user"}, {"content", "Hello"}});
auto answer = complete(messages);
history.append(
    r2r::Json::array({messages.back(), {{"role", "assistant"}, {"content", answer}}}),
    before, ctx.invocation_id);
```

`Context::memory()` 与 Python 使用相同默认范围和存储协议，`open/snapshot/append/replace/clear/erase` 分别对应创建或打开、读取、追加、替换、清空和删除。`ctx.memory_request()` 可调用 list、stats、gc 或显式 namespace API。`Memory` 句柄的有效期与所属 Worker 的 host 一致。Python 的 `run()` 是便捷封装，C++ 模型适配层直接组织读取、推理和提交。

C++ 可捕获 `r2r::MemoryError` 并检查 `error.code`，例如 `MEMORY_CONFLICT` 或 `MEMORY_UNAVAILABLE`。通信失败后，调用者保留原快照和消息，以同一 request_id 重提已有推理结果对应的历史修改。

C++ 仲裁原语可实现带运行上下文的重载，在回调中访问相同的 Memory API：

```cpp
r2r::Json arbitrate(const r2r::Json& event, const r2r::Json& state,
                    r2r::InvocationContext& context) override {
    auto history = context.memory("default", "dialogue");
    return decide(event, state, history);
}
```

`decide()` 是开发者自己的仲裁实现。原有双参数 `arbitrate(event, state)` 继续有效；需要 Memory、端口读写或取消检查时，使用带 `InvocationContext` 的重载。

## 部署与管理

Memory 数据库首次使用时创建在 `<R2R_STATE_FILE>.memory.sqlite3`，使用 SQLite WAL 和 FULL 同步提交，文件权限为 `0600`。备份应使用 SQLite 一致性备份，或停止 Daemon 后连同仍存在的 `-wal/-shm` 文件一起备份，完整保存已提交历史。运行数据不随原语包、任务文件或源码分发。

默认由本机 Daemon 保存。多节点协作可在各 Daemon 启动环境中统一设置 `R2R_MEMORY_NODE=<完整节点 UUID>`，或由外部客户端通过 `MemoryClient(node=...)` 指定权威节点。节点 UUID 从 `status.node_id` 或节点列表读取，包含机器后缀时应完整保留。Python 与 Native Worker 均经本机 Daemon 转发，不直接打开远端数据库。

跨节点访问要求通信双方启用集群 RPC 鉴权 `security.require_auth`，并使用现有集群凭据。传输保密按部署启用 `security.encrypt`。当前采用单一权威存储，所有写入发往权威节点；权威节点失联时返回失败，由部署侧恢复该节点后继续访问。

本机访问复用 Daemon 的 `local_auth` 和 token。托管 Worker 自动获得本机连接信息；外部客户端可以显式传入 `socket_path/token`。同一可信 Daemon 的使用者共享该节点的 Memory 访问权限，namespace 用于业务数据分组。数据库按本机文件权限保护，内容以明文保存。API 密钥等凭据应交由专用密钥管理机制保管。

```bash
r2r_cli memory stats --json
r2r_cli memory list '{"namespace":"app/reception/user/42"}' --json
r2r_cli memory read '{"namespace":"app/reception/user/42","key":"dialogue"}' --json
r2r_cli memory gc --json
```

CLI 支持 `open/read/append/replace/clear/delete/list/stats/gc`，参数可使用 JSON 或 `@file.json`。WebSocket 也可发送 `command: memory`，`params.action` 选择操作，并携带相同的参数和访问令牌。接口字段及错误码见 [SDK API](../../../r2r/docs/developer/api.md#memory-会话历史)。

## 执行边界

Memory 保存模型上下文，不控制模型 API 的连接复用、服务端 prompt cache 或 KV cache。原语可在同一客户端上复用不同会话，也可用相同历史切换模型，具体兼容性由模型适配层处理。

仲裁器的 `conversation_*` 接口保存调度状态、澄清和交互回执，Memory 保存通用消息，两者分别管理。仲裁使用当前任务契约、状态和证据进行设备授权与事实判断，旧消息、模型摘要和工具文本用于提供历史上下文。

未调用 Memory 的原语不创建数据库、Memory 连接、轮询或历史维护。调用者承担按需读取及持久化成本；模型推理在原语内部执行，不占用 Memory 事务锁。流式输出由模型适配函数继续向外发送，完成后再一次性提交历史。如果流式输出已经对外发送，后续取消或提交冲突不会撤回已发送文本，接入方应以明确的完成或失败状态收尾。
