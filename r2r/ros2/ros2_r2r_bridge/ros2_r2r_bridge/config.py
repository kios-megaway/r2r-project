"""Validate bridge configuration before creating ROS resources."""
from .qos import validate_qos
import yaml


def integer(value, name, low, high):
    if type(value) is not int or not low <= value <= high:
        raise ValueError("%s must be an integer in %d..%d" % (name, low, high))
    return value


def load_config(path):
    with open(path, "r", encoding="utf-8") as file:
        cfg = yaml.safe_load(file)
    if not isinstance(cfg, dict) or not isinstance(cfg.get("r2r", {}), dict):
        raise ValueError("bridge configuration and r2r must be mappings")
    r2r, mappings = cfg.get("r2r", {}), cfg.get("mappings")
    if mappings is None:
        mappings = []
    if not isinstance(mappings, list):
        raise ValueError("mappings must be a list")
    validate_extensions(cfg)
    if not mappings and not any(cfg.get(k) for k in ("services", "actions", "time", "tf")):
        raise ValueError("bridge configuration requires mappings or RPC capabilities")
    if r2r.get("type_check", "strict") not in ("strict", "warn", "off"):
        raise ValueError("invalid type_check")
    connect = r2r.get("connect", ["tcp/127.0.0.1:7447"])
    if not isinstance(connect, list) or not connect or any(not isinstance(ep, str) or not ep for ep in connect):
        raise ValueError("connect requires a nonempty endpoint list")
    if "scouting_multicast" in r2r and type(r2r["scouting_multicast"]) is not bool:
        raise ValueError("scouting_multicast must be boolean")
    if "blob_threshold_kb" in r2r:
        integer(r2r["blob_threshold_kb"], "blob_threshold_kb", 0, 1048576)
    if "blob_fetch_timeout_ms" in r2r:
        integer(r2r["blob_fetch_timeout_ms"], "blob_fetch_timeout_ms", 1, 60000)
    out, ros_seen, r2r_seen = [], set(), set()
    for index, entry in enumerate(mappings):
        if not isinstance(entry, dict):
            raise ValueError("mapping %d must be an object" % index)
        for key in ("ros", "r2r", "type"):
            if not isinstance(entry.get(key), str) or not entry[key].strip():
                raise ValueError("mapping %d requires %s" % (index, key))
        direction = entry.get("direction", "both")
        if direction not in ("ros_to_r2r", "r2r_to_ros", "both"):
            raise ValueError("invalid direction")
        topic = entry["r2r"].strip("/")
        if not topic or "//" in topic or any(c in topic for c in "*$?#") or any(c.isspace() for c in topic):
            raise ValueError("invalid r2r topic")
        if entry["ros"] in ros_seen or topic in r2r_seen:
            raise ValueError("duplicate ROS or R2R mapping endpoint; use direction: both")
        ros_seen.add(entry["ros"])
        r2r_seen.add(topic)
        qos = entry.get("qos", "default")
        validate_qos(qos)
        queue = entry.get("queue", {})
        if not isinstance(queue, dict) or set(queue) - {"max_messages", "max_bytes", "overflow_policy"}:
            raise ValueError("invalid queue configuration")
        queue = dict(max_messages=integer(queue.get("max_messages", 256), "queue.max_messages", 1, 65536),
                     max_bytes=integer(queue.get("max_bytes", 67108864), "queue.max_bytes", 1, 1073741824),
                     overflow_policy=queue.get("overflow_policy", "drop_oldest"))
        if queue["overflow_policy"] not in ("drop_oldest", "drop_newest", "latest"):
            raise ValueError("invalid queue overflow_policy")
        mode = entry.get("transport", "topic")
        if mode not in ("topic", "managed"):
            raise ValueError("transport must be topic or managed")
        if mode == "managed" and direction == "both":
            raise ValueError("managed mappings require an explicit direction")
        temporal = entry.get("temporal")
        if temporal is not None:
            if mode != "managed" or not isinstance(temporal,dict) or set(temporal)-{"clock_id","frame_id","max_age_ns","future_tolerance_ns"}:
                raise ValueError("temporal validation requires a managed mapping")
            for key in ("max_age_ns","future_tolerance_ns"):
                if key in temporal:
                    integer(temporal[key],"temporal."+key,0,2**63-1)
            for key in ("clock_id","frame_id"):
                if key in temporal and (not isinstance(temporal[key],str) or not temporal[key] or len(temporal[key])>256):
                    raise ValueError("invalid temporal."+key)
        out.append(dict(entry, direction=direction, r2r=topic, queue=queue, transport=mode))
    r2r = dict(r2r, bridge_options={k: cfg.get(k) for k in ("rpc", "services", "actions", "time", "tf")})
    return r2r, out


def zenoh_config(r2r):
    return {"mode": "client", "connect": {"endpoints": r2r.get("connect", ["tcp/127.0.0.1:7447"])},
            "scouting": {"multicast": {"enabled": r2r.get("scouting_multicast", False)},
                         "gossip": {"enabled": False}, "delay": 0}}


def validate_extensions(cfg):
    import re
    rpc = cfg.get("rpc") or {}
    if not isinstance(rpc, dict) or set(rpc) - {"endpoint", "secret_file", "ledger", "max_records", "retention_s", "max_bytes"}:
        raise ValueError("invalid rpc configuration")
    if not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", rpc.get("endpoint", "default")):
        raise ValueError("invalid RPC endpoint")
    for key, low, high, default in [("max_records", 1, 65536, 4096), ("retention_s", 1, 604800, 3600),
                                     ("max_bytes", 65536, 1073741824, 67108864)]:
        integer(rpc.get(key, default), "rpc." + key, low, high)
    for kind in ("services", "actions"):
        entries = cfg.get(kind) or []
        if not isinstance(entries, list):
            raise ValueError(kind + " must be a list")
        names, ros_names = set(), set()
        for entry in entries:
            if not isinstance(entry, dict):
                raise ValueError("invalid " + kind + " mapping")
            for key in ("ros", "r2r", "type"):
                if not isinstance(entry.get(key), str) or not entry[key].strip():
                    raise ValueError(kind + " mapping requires " + key)
            if entry["r2r"] in names or entry["ros"] in ros_names:
                raise ValueError("duplicate " + kind + " mapping")
            names.add(entry["r2r"]); ros_names.add(entry["ros"])
            part = "srv" if kind == "services" else "action"
            if not re.fullmatch(r"[A-Za-z][A-Za-z0-9_]*/" + part + r"/[A-Za-z][A-Za-z0-9_]*", entry["type"]):
                raise ValueError("invalid interface type")
            if entry.get("direction", "r2r_to_ros") not in ("r2r_to_ros", "ros_to_r2r"):
                raise ValueError("request mappings require an explicit direction")
            if entry.get("direction") == "ros_to_r2r" and not re.fullmatch(r"[A-Za-z0-9_-]{1,128}", entry.get("provider", "")):
                raise ValueError("ros_to_r2r requires a provider endpoint")
            if "qos" in entry:
                if kind == "services":
                    validate_qos(entry["qos"])
                else:
                    profiles = entry["qos"]
                    if not isinstance(profiles, dict) or set(profiles)-{"goal", "result", "cancel", "feedback", "status"}:
                        raise ValueError("invalid Action QoS endpoint")
                    for profile in profiles.values():
                        validate_qos(profile)
            integer(entry.get("max_pending", 16), "max_pending", 1, 1024)
            integer(entry.get("timeout_ms", 30000), "timeout_ms", 1, 3600000)
    for key in ("time", "tf"):
        if key in cfg and not isinstance(cfg[key], (bool, dict)):
            raise ValueError(key + " must be boolean or mapping")

    time = cfg.get("time") or {}
    if isinstance(time, dict):
        if set(time) - {"clock_id", "use_sim_time", "uncertainty_ns", "epoch"}:
            raise ValueError("unknown time configuration")
        if "clock_id" in time and (not isinstance(time["clock_id"], str) or not time["clock_id"] or len(time["clock_id"])>256):
            raise ValueError("invalid clock_id")
        if "use_sim_time" in time and type(time["use_sim_time"]) is not bool:
            raise ValueError("use_sim_time must be boolean")
        for key in ("uncertainty_ns", "epoch"):
            if key in time:
                integer(time[key], "time."+key, 0, 2**53-1)
    tf = cfg.get("tf") or {}
    if isinstance(tf, dict):
        value = tf.get("cache_s", 10)
        if set(tf)-{"cache_s"} or type(value) not in (int, float) or not 0.001<=value<=3600:
            raise ValueError("invalid TF cache duration")
