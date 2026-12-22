"""Task-owned reception arbitration using the SDK model adapter."""
import r2r


@r2r.primitive(
    name="R2R.Acme.ReceptionArbiter", version="0.1.0", author="Acme",
    spec={
        "summary": "根据任务能力和对话上下文选择接待业务步骤",
        "args": [{"name": "model", "type": "object", "required": True,
                  "summary": "模型连接、预算和流式输出配置"}],
        "inputs": [], "outputs": [], "waits": [], "emits": [],
    },
)
class UserPrimitive(r2r.Arbitrator):
    def arbitrate(self, event, context):
        # The SDK reads self.params["model"] and handles protocol and streaming.
        return super().arbitrate(event, context)
