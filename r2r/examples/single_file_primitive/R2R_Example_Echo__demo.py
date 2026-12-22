"""Stateless function primitive with the full declaration contract."""
import r2r


@r2r.primitive(
    name="R2R.Example.Echo__demo", version="1.0.0", author="demo",
    request_handler=True,
    spec={
        "summary": "Echo one text request",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "request_schema": {
            "type": "object", "additionalProperties": False,
            "required": ["text"], "properties": {"text": {"type": "string"}},
        },
        "result_channels": [{"name": "text", "type": "string"}],
    },
)
def echo(text: str, *, context=None):
    if context.cancelled():
        return r2r.Result.failure("Cancelled")
    return {"text": text}
