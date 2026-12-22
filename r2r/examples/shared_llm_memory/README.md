# 共享 LLM 会话

本示例使用确定性的模型回调，展示 Daemon 管理的会话历史，不需要模型密钥或网络。`tasks.yaml` 连续调用同一个服务两次，第二次回调得到此前用户消息和回复，输出从 `turn=1` 变为 `turn=2`。实际模型接入只需替换原语的 `complete(messages)`，并按模型客户端要求实现生命周期和超时。

在开发工程中将 `primitives/` 加入 Python 原语发现目录，将 `R2R.Example.MemoryChat` 加入 Manifest，加载 `tasks.yaml` 后执行：

```bash
r2r_cli run shared_llm_memory --wait
```

原语使用 `self.memory(shared='dialogue')`，因此同一任务运行中其他原语也可以读取该历史。默认 `self.memory()` 则保持步骤私有。任务结束后，历史继续按 TTL 保留，可查询：

```bash
r2r_cli memory read '{"namespace":"session/<session_id>/shared/dialogue","key":"default"}' --json
```

任务 YAML 没有额外的 Memory 配置。会话范围、冲突处理、容量与 C++ 接入见 [LLM 会话 Memory](../../../docs/developer-guide/primitives/memory.md)。
