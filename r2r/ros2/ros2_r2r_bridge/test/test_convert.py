"""convert.py Single measure: Without rclpy / Zenoh, regular python3 can run

    PYTHONPATH=r2r_core/python_runtime:ros2/ros2_r2r_bridge python3 -m pytest ros2/ros2_r2r_bridge/test
"""
import json
import os
import sys

import pytest

HERE = os.path.dirname(os.path.abspath(__file__))
R2R = os.path.abspath(os.path.join(HERE, "..", "..", ".."))
sys.path.insert(0, os.path.join(R2R, "r2r_core", "python_runtime"))
sys.path.insert(0, os.path.join(HERE, ".."))

from r2r.msg import default_registry, encode_cdr, frame, port  # noqa: E402
from r2r.msg import geometry_msgs, r2r_msgs  # noqa: E402
from ros2_r2r_bridge.convert import BridgeDrop, Converter, EchoGuard  # noqa: E402

REG = default_registry()


@pytest.fixture(autouse=True)
def _env():
    os.environ["R2R_TYPE_CHECK"] = "strict"
    os.environ["R2R_BLOB_THRESHOLD_KB"] = "1"
    store = {}

    def serve(d):
        k = "r2r/wblob/t/1/%d" % (len(store) + 1)
        store[k] = bytes(d)
        return k
    port.set_blob_backend(serve, lambda k, t: store[k])
    yield store
    port.set_blob_backend(None, None)
    os.environ.pop("R2R_BLOB_THRESHOLD_KB", None)


def twist(x):
    return geometry_msgs.Twist(linear=geometry_msgs.Vector3(x=x))


def test_r2r_to_ros_passthrough_is_byte_identical():
    c = Converter("geometry_msgs/msg/Twist", REG)
    wire = port.encode_for_port(c.pt, twist(1.5), "t", seq=3)
    out = c.r2r_to_ros(wire)
    assert out == encode_cdr("geometry_msgs/msg/Twist", twist(1.5))
    assert c.stats["passthrough"] == 1


def test_r2r_to_ros_checks_and_parses_header_once(monkeypatch):
    c = Converter("geometry_msgs/msg/Twist", REG)
    wire = port.encode_for_port(c.pt, twist(1.5), "t")
    calls = []
    parse = frame.parse
    def counted(raw):
        calls.append(raw)
        return parse(raw)
    monkeypatch.setattr(frame, 'parse', counted)
    c.r2r_to_ros(wire)
    assert len(calls) == 1


def test_warn_mode_still_drops_malformed_header():
    c = Converter("geometry_msgs/msg/Twist", REG, check_mode="warn")
    with pytest.raises(BridgeDrop):
        c.r2r_to_ros(b"R2RM\x01")


def test_ros_to_r2r_frames_with_hash_and_seq():
    c = Converter("geometry_msgs/msg/Twist", REG)
    cdr = encode_cdr("geometry_msgs/msg/Twist", twist(2.0))
    out = c.ros_to_r2r(cdr)
    h = frame.parse(out)
    assert h.type_name == "geometry_msgs/msg/Twist" and h.type_hash == c.type_hash and h.seq == 0
    assert bytes(frame.payload(out, h)) == cdr
    assert c.r2r_to_ros(out) == cdr


def test_json_frame_and_legacy_are_reencoded():
    c = Converter("geometry_msgs/msg/Twist", REG)
    j = port.encode_for_port(port.PortType("geometry_msgs/msg/Twist", "json"), twist(3.0), "t")
    legacy = json.dumps({"linear": {"x": 4.0}}).encode()
    assert c.r2r_to_ros(j) == encode_cdr("geometry_msgs/msg/Twist", twist(3.0))
    assert c.r2r_to_ros(legacy) == encode_cdr("geometry_msgs/msg/Twist", twist(4.0))
    assert c.stats["reencoded"] == 1 and c.stats["legacy"] == 1


def test_wrong_type_and_garbage_dropped():
    c = Converter("geometry_msgs/msg/Twist", REG)
    pose = port.encode_for_port(port.PortType("geometry_msgs/msg/Pose"), geometry_msgs.Pose(), "t")
    with pytest.raises(BridgeDrop):
        c.r2r_to_ros(pose)
    with pytest.raises(BridgeDrop):
        c.r2r_to_ros(b"R2RM\x01")
    with pytest.raises(BridgeDrop):
        c.r2r_to_ros(b"not json")


def test_warn_mode_delivers_mismatch_as_declared_type_fails_softly():
    c = Converter("geometry_msgs/msg/Twist", REG, check_mode="warn")
    pose = port.encode_for_port(port.PortType("geometry_msgs/msg/Pose"), geometry_msgs.Pose(), "t")
    # warn allows only type checks; frame is still Pose and cannot be Twist coded when deciphered by Pose
    with pytest.raises(BridgeDrop):
        c.r2r_to_ros(pose)
    assert c.stats["type_warn"] == 1


def test_blob_r2r_to_ros_fetches_and_inlines(_env):
    c = Converter("r2r_msgs/msg/Tensor", REG)
    data = bytes(range(256)) * 64
    t = r2r_msgs.Tensor(dtype="uint8", shape=[len(data)], strides=[1], data=data)
    wire = port.encode_for_port(c.pt, t, "t")
    assert frame.parse(wire).blobrefs
    assert c.r2r_to_ros(wire) == encode_cdr("r2r_msgs/msg/Tensor", t)


def test_blob_ros_to_r2r_goes_out_of_band(_env):
    c = Converter("r2r_msgs/msg/Tensor", REG)
    data = b"\x07" * 50000
    cdr = encode_cdr("r2r_msgs/msg/Tensor", r2r_msgs.Tensor(dtype="uint8", shape=[50000], strides=[1], data=data))
    out = c.ros_to_r2r(cdr)
    h = frame.parse(out)
    assert [r.path for r in h.blobrefs] == ["data"] and len(out) < 1024
    assert bytes(port.decode_frame(h, out).data) == data
    small = encode_cdr("r2r_msgs/msg/Tensor", r2r_msgs.Tensor(dtype="uint8", data=b"x"))
    assert frame.parse(c.ros_to_r2r(small)).blobrefs == ()


def test_echo_guard_one_shot():
    g = EchoGuard()
    g.mark(b"abc")
    assert g.is_echo(b"abc")
    assert not g.is_echo(b"abc")  # Only one offset: the other one should not be swallowed.
    assert not g.is_echo(b"xyz")


def test_echo_guard_counts_identical_messages_and_rolls_back_failed_sends():
    guard = EchoGuard(max_entries=3)
    first = guard.mark(b"same")
    second = guard.mark(b"same")
    assert guard.is_echo(b"same")
    guard.discard(second)
    assert not guard.is_echo(b"same")
    guard.discard(first)
    for _ in range(10):
        guard.mark(b"same")
    assert sum(guard.is_echo(b"same") for _ in range(10)) == 3


def test_echo_guard_concurrent_marks_and_expiration():
    from concurrent.futures import ThreadPoolExecutor
    guard = EchoGuard()
    with ThreadPoolExecutor(max_workers=8) as pool:
        list(pool.map(lambda _: guard.mark(b"identical"), range(1000)))
    with ThreadPoolExecutor(max_workers=8) as pool:
        assert all(pool.map(lambda _: guard.is_echo(b"identical"), range(1000)))
    assert not guard.is_echo(b"identical")
    expired = EchoGuard(ttl_s=-1)
    expired.mark(b"old")
    assert not expired.is_echo(b"old")
