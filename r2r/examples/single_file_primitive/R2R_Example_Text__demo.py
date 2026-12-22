"""One implementation used by ordinary steps and resident service calls."""
import r2r


@r2r.primitive(
    name="R2R.Example.Text__demo", version="1.0.0", author="demo",
    spec={
        "summary": "Format text using configurable prefix and letter case",
        "args": [], "inputs": [], "outputs": [], "waits": [], "emits": [],
        "config_schema": {
            "type": "object", "additionalProperties": False,
            "properties": {
                "prefix": {"type": "string", "default": ""},
                "case": {"type": "string", "enum": ["keep", "upper", "lower"], "default": "keep"},
            },
        },
        "request_schema": {
            "type": "object", "additionalProperties": False,
            "required": ["text"], "properties": {"text": {"type": "string"}},
        },
        "result_channels": [{"name": "text", "type": "string"},
                            {"name": "call_index", "type": "integer"}],
    },
)
class Text(r2r.R2RPrimitiveBase):
    def setup(self):
        self.calls = 0

    def serve(self, request, context):
        text = request["text"]
        if self.config["case"] == "upper":
            text = text.upper()
        elif self.config["case"] == "lower":
            text = text.lower()
        self.calls += 1
        return {"text": self.config["prefix"] + text, "call_index": self.calls}
