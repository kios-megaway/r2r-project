"""Resource lifecycle example; deterministic mock, with no robot or GPU access."""
import math
import r2r
from r2r import R2RPrimitiveBase
from r2r.resources import ResourceConfigError
from .loaders import MockPolicyLoader


def descriptor(model):
    return {"schema_version": "r2r.resource.v1", "id": "mock-grasp-" + model,
            "kind": "policy", "version": "1", "uri": "package://assets/" + model,
            "loader": "mock-policy", "options": {"device": "cpu"}, "cost": 2}


@r2r.primitive(
    name="R2R.Example.ResourceInference__demo", version="0.1.0", author="demo", cost=0.1,
    spec={"summary": "通用资源层示例：模型切换、独立标定配置与实例复用（模拟）",
          "args": [{"name": "model", "type": "string", "required": True},
                   {"name": "episode_id", "type": "string", "required": True},
                   {"name": "feature", "type": "float", "default": 0.25}],
          "inputs": [], "outputs": [], "waits": [], "emits": []},
)
class ResourceInference(R2RPrimitiveBase):
    def init(self, config):
        # One manager per primitive instance. Different Workers own independent
        # caches. Every execution selects its model explicitly.
        self.resources = self.create_resource_manager(
            max_entries=config.get("max_entries", 3), budget=config.get("budget", 5))
        self.policy_loader = MockPolicyLoader()
        self.resources.register_loader("mock-policy", self.policy_loader)
        self.catalog = {name: descriptor(name) for name in ("general", "precision")}
        self.calibration = {
            "schema_version": "r2r.resource.v1", "id": "mock-calibration", "kind": "calibration",
            "version": "1", "uri": "package://assets/calibration.json", "loader": "json", "cost": 1}
        # Deployment may supply independently installed local/remote descriptors.
        # Resolver/loader registrations still belong to application code.
        if "catalog" in config:
            if not isinstance(config["catalog"], dict) or not config["catalog"]:
                raise ResourceConfigError("catalog must be a non-empty descriptor map")
            self.catalog = config["catalog"]

    def execute(self):
        model = self.params.get("model")
        episode = self.params.get("episode_id")
        feature = self.params.get("feature", 0.25)
        if not isinstance(model, str) or model not in self.catalog:
            raise ResourceConfigError("model must select an entry in the resource catalog")
        if not isinstance(episode, str) or not episode.strip():
            raise ResourceConfigError("episode_id must be a non-empty string")
        if type(feature) not in (int, float) or not math.isfinite(feature):
            raise ResourceConfigError("feature must be finite")
        with self.resources.acquire(self.catalog[model]) as policy, \
                self.resources.acquire(self.calibration) as calibration:
            value = policy.value
            action = feature * value["gain"] + calibration.value["offset"]
            action = min(value["limit"], max(-value["limit"], action))
            data = {"simulated": True, "episode_id": episode, "model": model,
                    "resource_key": policy.key, "fingerprint": policy.fingerprint,
                    "load_id": value["load_id"], "action": action}
        data["loads"] = self.policy_loader.loads
        data["unloads"] = self.policy_loader.unloads
        return self.create_result(True, "mock inference completed").add_data("inference", data)

    # Worker closes managers after cleanup(), including on init/cleanup failure.
    # A standalone application must call close_resources() in its own finally.


UserPrimitive = ResourceInference
