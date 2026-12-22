"""r2r.msg module testing: .msg decomposition, RIHS01, CDR/JSON, R2RM frame, port decoding

Run: PYTHONPATH=r2r_core/python_runtime python3 -m the best testes/test_msg_types.py
Python 3.8 (Worker interpreter) is to be compatible.
"""

import json
import os
import sys
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.abspath(os.path.join(HERE, ".."))
sys.path.insert(0, os.path.join(ROOT, "r2r_core", "python_runtime"))
os.environ.setdefault("R2R_MSGS_DIR", os.path.join(ROOT, "msgs"))

from r2r.msg import (MsgParseError, MsgValueError, TypeRegistry, decode_cdr, decode_json,  # noqa: E402
                     default_registry, encode_cdr, encode_json, message_class, sensor_msgs,
                     geometry_msgs, r2r_msgs, std_msgs, validate)
from r2r.msg import frame, port  # noqa: E402

REF = os.path.join(ROOT, "r2r_core", "tests", "data", "rihs01_reference.json")


class TestHash(unittest.TestCase):
    def test_reference_hashes(self):
        with open(REF) as fh:
            ref = json.load(fh)["hashes"]
        reg = default_registry()
        bad = [k for k, v in ref.items() if reg.type_hash(k) != v]
        self.assertEqual(bad, [])
        self.assertGreaterEqual(len(ref), 131)

    def test_all_resolved(self):
        self.assertEqual(default_registry().check_resolved(), [])

    def test_conflict_rejected(self):
        reg = TypeRegistry()
        reg.add_text("my_pkg", "Foo", "float64 x\n")
        reg.add_text("my_pkg", "Foo", "float64 x  # 注释不同\n")
        with self.assertRaises(MsgParseError):
            reg.add_text("my_pkg", "Foo", "float32 x\n")


class TestCodec(unittest.TestCase):
    def test_known_bytes_std_string(self):
        # ROS2 Line bytes: Encapsulated Head + u32 Length ( with \0) + "hi\0"
        b = encode_cdr("std_msgs/msg/String", {"data": "hi"})
        self.assertEqual(b, b"\x00\x01\x00\x00\x03\x00\x00\x00hi\x00")

    def test_image_roundtrip(self):
        img = sensor_msgs.Image(height=2, width=3, encoding="rgb8", step=9, data=bytes(range(18)))
        img.header.frame_id = "cam"
        b = encode_cdr("sensor_msgs/msg/Image", img)
        self.assertEqual(decode_cdr("sensor_msgs/msg/Image", b), img)
        self.assertEqual(decode_json("sensor_msgs/msg/Image", encode_json("sensor_msgs/msg/Image", img)), img)

    def test_zero_copy(self):
        img = sensor_msgs.Image(data=b"x" * 100)
        out = decode_cdr("sensor_msgs/msg/Image", encode_cdr("sensor_msgs/msg/Image", img), copy=False)
        self.assertIsInstance(out.data, memoryview)

    def test_errors(self):
        with self.assertRaises(MsgValueError):
            encode_cdr("geometry_msgs/msg/Twist", {"linear": {"x": "fast"}})
        with self.assertRaises(MsgValueError):
            encode_cdr("std_msgs/msg/UInt8", {"data": 300})
        with self.assertRaises(MsgValueError):
            encode_cdr("geometry_msgs/msg/Twist", {"nope": 1})
        with self.assertRaises(MsgValueError):  # Set long array length
            encode_cdr("geometry_msgs/msg/PoseWithCovariance", {"covariance": [0.0] * 35})
        with self.assertRaises(MsgValueError):  # Cut
            decode_cdr("sensor_msgs/msg/Image", encode_cdr("sensor_msgs/msg/Image", {})[:10])

    def test_defaults_and_constants(self):
        self.assertEqual(geometry_msgs.Quaternion().w, 1.0)
        self.assertEqual(r2r_msgs.Detection2D().track_id, -1)
        self.assertEqual(r2r_msgs.TaskStatus.FAILED, 3)

    def test_annotations(self):
        ok, err = validate("r2r_msgs/msg/Detection2D", {"confidence": 1.5})
        self.assertFalse(ok)
        self.assertIn("range", err)
        ok, _ = validate("r2r_msgs/msg/Tensor", {"dtype": "float99"})
        self.assertFalse(ok)
        self.assertTrue(validate("r2r_msgs/msg/Tensor", {"dtype": "float32"})[0])

    def test_custom_type(self):
        reg = TypeRegistry()
        reg.add_root(os.environ["R2R_MSGS_DIR"])
        reg.add_text("my_pkg", "Foo", "std_msgs/Header header\nfloat64[<=3] v\n")
        cls = message_class("my_pkg/msg/Foo", reg)
        m = cls(v=[1.0, 2.0])
        self.assertEqual(decode_cdr("my_pkg/msg/Foo", encode_cdr("my_pkg/msg/Foo", m, reg), reg), m)
        with self.assertRaises(MsgValueError):
            encode_cdr("my_pkg/msg/Foo", cls(v=[1.0] * 4), reg)


class TestFrame(unittest.TestCase):
    def test_roundtrip(self):
        h = default_registry().type_hash_bytes("std_msgs/msg/String")
        b = frame.build("std_msgs/msg/String", b"payload", frame.ENC_CDR, h, seq=7)
        hdr = frame.parse(b)
        self.assertEqual(hdr.type_name, "std_msgs/msg/String")
        self.assertEqual(hdr.seq, 7)
        self.assertEqual(hdr.type_hash, h)
        self.assertEqual(bytes(frame.payload(b, hdr)), b"payload")
        self.assertEqual(hdr.payload_offset % 8, 0)

    def test_legacy_and_corrupt(self):
        self.assertIsNone(frame.parse(b'{"a":1}'))
        with self.assertRaises(frame.FrameError):
            frame.parse(b"R2RM\x01")


class TestPort(unittest.TestCase):
    def setUp(self):
        os.environ["R2R_TYPE_CHECK"] = "strict"

    def test_message_write_read(self):
        pt = port.PortType("sensor_msgs/Image")
        img = sensor_msgs.Image(width=1, height=1, encoding="mono8", step=1, data=b"\x05")
        raw = port.encode_for_port(pt, img, "rgb", seq=0)
        hdr, ok, _ = port.check_incoming(pt, raw)
        self.assertTrue(ok)
        self.assertEqual(port.decode_frame(hdr, raw), img)

    def test_dict_write_json_encoding(self):
        pt = port.PortType("geometry_msgs/msg/Twist", "json")
        raw = port.encode_for_port(pt, {"linear": {"x": 0.5}})
        hdr = frame.parse(raw)
        self.assertEqual(hdr.encoding, frame.ENC_JSON)
        self.assertEqual(port.decode_frame(hdr, raw).linear.x, 0.5)

    def test_wrong_message_type_rejected(self):
        pt = port.PortType("sensor_msgs/msg/Image")
        with self.assertRaises(port.PortTypeError):
            port.encode_for_port(pt, geometry_msgs.Twist())
        with self.assertRaises(port.PortTypeError):
            port.encode_for_port(pt, {"garbage": 1})
        with self.assertRaises(port.PortTypeError):
            port.encode_for_port(pt, b"\x00\x01 random")

    def test_legacy_raw_paths(self):
        self.assertEqual(port.encode_for_port(port.PortType("r2r_msgs/msg/Bytes"), b"\xff\x00"), b"\xff\x00")
        jp = port.PortType("JSON")
        self.assertEqual(port.encode_for_port(jp, b'{"a":1}'), b'{"a":1}')
        self.assertEqual(port.encode_for_port(jp, {"a": 1}), b'{"a": 1}')
        with self.assertRaises(port.PortTypeError):
            port.encode_for_port(jp, b"not json")
        sp = port.PortType("std_msgs/msg/String")
        self.assertEqual(port.encode_for_port(sp, "文本"), "文本".encode("utf-8"))
        with self.assertRaises(port.PortTypeError):
            port.encode_for_port(sp, b"\xff\xfe")
        # Old: Structured port JSON text, release by type resolution
        tp = port.PortType("geometry_msgs/msg/Twist")
        self.assertEqual(port.encode_for_port(tp, b'{"linear":{"x":1.0}}'), b'{"linear":{"x":1.0}}')
        self.assertEqual(port.to_message(tp, b'{"linear":{"x":1.0}}').linear.x, 1.0)

    def test_incoming_mismatch(self):
        raw = port.encode_for_port(port.PortType("geometry_msgs/msg/Twist"), geometry_msgs.Twist())
        _, ok, err = port.check_incoming(port.PortType("sensor_msgs/msg/Image"), raw)
        self.assertFalse(ok)
        self.assertIn("Twist", err)
        # Old format raw bytes: release, delivery as it is
        hdr, ok, _ = port.check_incoming(port.PortType("sensor_msgs/msg/Image"), b"legacy")
        self.assertTrue(ok)
        self.assertIsNone(hdr)

    def test_humble_no_hash(self):
        pt = port.PortType("std_msgs/msg/String")
        raw = frame.build("std_msgs/msg/String", encode_cdr("std_msgs/msg/String", {}), frame.ENC_CDR)
        self.assertTrue(port.check_incoming(pt, raw)[1])  # There's nothing but a name.
        bad = frame.build("std_msgs/msg/String", b"", frame.ENC_CDR, b"\x01" * 32)
        self.assertFalse(port.check_incoming(pt, bad)[1])  # Hash is different. It's not compatible.

    def test_warn_and_off(self):
        pt = port.PortType("sensor_msgs/msg/Image")
        os.environ["R2R_TYPE_CHECK"] = "warn"
        self.assertEqual(port.encode_for_port(pt, b"junk"), b"junk")
        os.environ["R2R_TYPE_CHECK"] = "off"
        self.assertEqual(port.encode_for_port(pt, b"junk"), b"junk")


class TestPubSubCodec(unittest.TestCase):
    """Decoding of free pub/sub (no requirement for Zenoh to directly measure pure functions in r2r_worker_stream)"""

    @classmethod
    def setUpClass(cls):
        import r2r_worker_stream as ws
        cls.ws = ws

    def setUp(self):
        os.environ["R2R_TYPE_CHECK"] = "strict"

    def test_message_roundtrip(self):
        raw = self.ws._pubsub_encode(geometry_msgs.Twist())
        self.assertIsNotNone(frame.parse(raw))
        self.assertEqual(self.ws._pubsub_decode(raw), geometry_msgs.Twist())

    def test_typed_dict(self):
        pt = port.PortType("geometry_msgs/msg/Twist")
        raw = self.ws._pubsub_encode({"angular": {"z": 0.3}}, pt)
        self.assertEqual(self.ws._pubsub_decode(raw).angular.z, 0.3)
        with self.assertRaises(port.PortTypeError):
            self.ws._pubsub_encode({"nope": 1}, pt)

    def test_legacy_unchanged(self):
        self.assertEqual(self.ws._pubsub_encode({"a": 1}), b'{"a": 1}')
        self.assertEqual(self.ws._pubsub_decode(b'{"a": 1}'), {"a": 1})
        self.assertEqual(self.ws._pubsub_decode(b"\xff"), b"\xff")

    def test_subscriber_type_check(self):
        raw = self.ws._pubsub_encode(geometry_msgs.Twist())
        data, err = self.ws._pubsub_decode_checked(raw, port.PortType("sensor_msgs/msg/Image"))
        self.assertIsNone(data)
        self.assertIn("Twist", err)


class TestShapeAnnotation(unittest.TestCase):
    """@r2r.shape robot.joints: Verify by manifest robot.joints"""

    def tearDown(self):
        os.environ.pop("R2R_ROBOT_JOINTS", None)

    def test_no_joints_declared_skips(self):
        os.environ.pop("R2R_ROBOT_JOINTS", None)
        self.assertTrue(validate("r2r_msgs/msg/ActionChunk", {"joint_names": ["a", "b", "c"]})[0])

    def test_joint_names_must_match(self):
        os.environ["R2R_ROBOT_JOINTS"] = json.dumps(["j1", "j2"])
        self.assertTrue(validate("r2r_msgs/msg/ActionChunk", {"joint_names": ["j1", "j2"]})[0])
        ok, err = validate("r2r_msgs/msg/ActionChunk", {"joint_names": ["j1", "jX"]})
        self.assertFalse(ok)
        self.assertIn("robot.joints", err)
        self.assertTrue(validate("r2r_msgs/msg/ActionChunk", {"joint_names": []})[0])

    def test_numeric_length(self):
        reg = TypeRegistry()
        reg.add_root(os.environ["R2R_MSGS_DIR"])
        reg.add_text("my_pkg", "Cmd", "float64[] position  # @r2r.shape robot.joints\n")
        os.environ["R2R_ROBOT_JOINTS"] = json.dumps(["j1", "j2", "j3"])
        self.assertTrue(validate("my_pkg/msg/Cmd", {"position": [0.0, 1.0, 2.0]}, reg)[0])
        self.assertFalse(validate("my_pkg/msg/Cmd", {"position": [0.0, 1.0]}, reg)[0])


if __name__ == "__main__":
    unittest.main()


class TestBlobAnnotation(unittest.TestCase):
    """@r2r.blob: supra-threshold uint8[] field by side, frame only with reference (v2 frame) read end pull back"""

    def setUp(self):
        os.environ["R2R_TYPE_CHECK"] = "strict"
        os.environ["R2R_BLOB_THRESHOLD_KB"] = "1"
        self.store = {}

        def serve(data):
            k = "r2r/wblob/test/1/%d" % (len(self.store) + 1)
            self.store[k] = bytes(data)
            return k

        def fetch(key, timeout_ms):
            if key not in self.store:
                raise RuntimeError("blob 不存在")
            return self.store[key]
        port.set_blob_backend(serve, fetch)
        self.pt = port.PortType("r2r_msgs/msg/Tensor")

    def tearDown(self):
        port.set_blob_backend(None, None)
        os.environ.pop("R2R_BLOB_THRESHOLD_KB", None)

    def _tensor(self, n):
        from r2r.msg import r2r_msgs
        return r2r_msgs.Tensor(dtype="uint8", shape=[n], strides=[1], data=bytes(range(256)) * (n // 256))

    def test_large_field_goes_out_of_band(self):
        t = self._tensor(8192)
        raw = port.encode_for_port(self.pt, t, "0")
        self.assertLess(len(raw), 1024)                  # The frame does not contain data.
        self.assertEqual(len(t.data), 8192)              # User object is returned
        hdr = frame.parse(raw)
        self.assertEqual([r.path for r in hdr.blobrefs], ["data"])
        self.assertEqual(raw[4], frame.VERSION_BLOBREF)
        m = port.decode_frame(hdr, raw)
        self.assertEqual(bytes(m.data), bytes(t.data))
        empty = port.decode_frame(hdr, raw, fetch_blobs=False)
        self.assertEqual(len(empty.data), 0)

    def test_small_field_inline_v1(self):
        raw = port.encode_for_port(self.pt, self._tensor(512), "0")
        hdr = frame.parse(raw)
        self.assertEqual(hdr.blobrefs, ())
        self.assertEqual(raw[4], frame.VERSION)
        self.assertEqual(self.store, {})

    def test_dict_and_json_encoding(self):
        pt = port.PortType("r2r_msgs/msg/Tensor", "json")
        raw = port.encode_for_port(pt, self._tensor(4096).to_dict(), "0")
        hdr = frame.parse(raw)
        self.assertEqual(hdr.encoding, frame.ENC_JSON)
        self.assertEqual(len(hdr.blobrefs), 1)
        self.assertEqual(len(port.decode_frame(hdr, raw).data), 4096)

    def test_tamper_and_missing(self):
        raw = port.encode_for_port(self.pt, self._tensor(4096), "0")
        hdr = frame.parse(raw)
        k = hdr.blobrefs[0].key
        self.store[k] = self.store[k][:-1] + b"\x00"
        with self.assertRaises(port.BlobFetchError):
            port.decode_frame(hdr, raw)
        del self.store[k]
        with self.assertRaises(port.BlobFetchError):
            port.decode_frame(hdr, raw)

    def test_no_backend_inline_and_rpc_blob_inline(self):
        port.set_blob_backend(None, None)
        raw = port.encode_for_port(self.pt, self._tensor(4096), "0")
        self.assertEqual(frame.parse(raw).blobrefs, ())
        self.assertGreater(len(raw), 4096)
        port.set_blob_backend(lambda d: "k", lambda k, t: b"")
        raw = port.encode_for_port(self.pt, self._tensor(4096), "0", allow_blobref=False)
        self.assertEqual(frame.parse(raw).blobrefs, ())

    def test_validation_still_applies(self):
        with self.assertRaises(port.PortTypeError):
            port.encode_for_port(self.pt, {"dtype": "nope", "data": b"x" * 4096}, "0")
        self.assertEqual(self.store, {})

    def test_nested_paths(self):
        reg = default_registry()
        if "blobtest/msg/Pack" not in reg:
            reg.add_text("blobtest", "Item", "string name\nuint8[] data  # @r2r.blob\n")
            reg.add_text("blobtest", "Pack", "blobtest/Item one\nblobtest/Item[] many\n")
        from r2r.msg.codec import message_class
        Item, Pack = message_class("blobtest/msg/Item"), message_class("blobtest/msg/Pack")
        p = Pack(one=Item(name="a", data=b"1" * 2048), many=[Item(name="b", data=b"2" * 10), Item(name="c", data=b"3" * 3000)])
        raw = port.encode_for_port(port.PortType("blobtest/msg/Pack"), p, "0")
        hdr = frame.parse(raw)
        self.assertEqual([r.path for r in hdr.blobrefs], ["one.data", "many[1].data"])
        self.assertEqual(port.decode_frame(hdr, raw), p)

    def test_frame_v2_corrupt(self):
        raw = port.encode_for_port(self.pt, self._tensor(4096), "0")
        hdr = frame.parse(raw)
        with self.assertRaises(frame.FrameError):
            frame.parse(raw[:hdr.payload_offset - 20])
