"""Application loaders own backend-specific construction and disposal."""
import json
import uuid
from r2r.resources import ResourceConfigError, ResourceLoader


class MockPolicyLoader(ResourceLoader):
    version = "1"

    def __init__(self):
        self.loads = 0
        self.unloads = 0

    def load(self, resource, context):
        context.check_cancelled()
        if resource.path is None or not resource.path.is_dir():
            raise ResourceConfigError("mock policy requires a bundle directory")
        weights = json.loads((resource.path / "weights.json").read_text())
        config = json.loads((resource.path / "config.json").read_text())
        gain = weights.get("gain")
        limit = config.get("limit")
        if (type(gain) not in (int, float) or type(limit) not in (int, float)
                or not 0 < gain <= 10 or not 0 < limit <= 1):
            raise ResourceConfigError("invalid mock gain or action limit")
        # Real backends allocate model/processor/device handles here and perform
        # warmup before returning. Clean any partial allocation if that fails.
        value = {"load_id": uuid.uuid4().hex, "gain": gain, "limit": limit, "closed": False}
        self.loads += 1
        return value

    def unload(self, value):
        value["closed"] = True
        self.unloads += 1
