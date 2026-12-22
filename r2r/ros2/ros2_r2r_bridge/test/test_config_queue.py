import threading

import pytest
import yaml

from ros2_r2r_bridge.config import load_config
from ros2_r2r_bridge.queues import ForwardQueue


def test_queue_limits_bytes_messages_and_oversized_packets():
    queue = ForwardQueue(max_messages=2, max_bytes=5)
    queue.put(b"aa")
    queue.put(b"bb")
    queue.put(b"ccc")
    assert queue.snapshot() == dict(queued_messages=2, queued_bytes=5, queue_dropped=1)
    assert queue.get() == b"bb"
    assert not queue.put(b"oversized")
    assert queue.get() == b"ccc"
    queue.close()
    assert queue.get() is None
    assert not queue.put(b"x")


def test_queue_latest_drop_newest_and_shutdown_wakes_reader():
    latest = ForwardQueue(policy="latest")
    latest.put(b"first")
    latest.put(b"last")
    assert latest.get() == b"last"
    assert latest.dropped == 1
    newest = ForwardQueue(max_messages=1, policy="drop_newest")
    newest.put(b"first")
    assert not newest.put(b"last")
    assert newest.get() == b"first"
    result = []
    thread = threading.Thread(target=lambda: result.append(newest.get()))
    thread.start()
    newest.close()
    thread.join(timeout=1)
    assert not thread.is_alive() and result == [None]


def config(tmp_path, value):
    path = tmp_path / "bridge.yaml"
    path.write_text(yaml.safe_dump(value))
    return load_config(path)


def test_config_rejects_ambiguous_mappings_and_invalid_limits(tmp_path):
    entry = dict(ros="/a", r2r="a", type="std_msgs/msg/String", direction="both")
    _, entries = config(tmp_path, dict(mappings=[entry]))
    assert entries[0]["queue"]["max_bytes"] == 67108864
    for bad in [dict(queue=dict(max_messages=0)), dict(queue=dict(max_bytes=True)),
                dict(queue=dict(overflow_policy="block")), dict(direction="other"),
                dict(qos=dict(reliability="other")), dict(qos=dict(depth=-1)),
                dict(r2r="a/**"), dict(r2r="a b"), dict(type="")]:
        with pytest.raises(ValueError):
            config(tmp_path, dict(mappings=[dict(entry, **bad)]))
    with pytest.raises(ValueError):
        config(tmp_path, dict(mappings=[entry, dict(entry, r2r="b")]))
    with pytest.raises(ValueError):
        config(tmp_path, dict(r2r=dict(connect="tcp/localhost:7447"), mappings=[entry]))


def test_bridge_connects_as_client_without_peer_mesh_discovery():
    from ros2_r2r_bridge.config import zenoh_config
    cfg = zenoh_config(dict(connect=["tcp/127.0.0.1:19001"]))
    assert cfg["mode"] == "client"
    assert cfg["connect"]["endpoints"] == ["tcp/127.0.0.1:19001"]
    assert not cfg["scouting"]["multicast"]["enabled"]
    assert not cfg["scouting"]["gossip"]["enabled"]
