"""Native Topic fast-path parity with the Python reference port codec."""
import math
import os
import unittest
from unittest.mock import patch

try:
    import r2r_worker_zenoh as native
except ImportError:
    native = None


@unittest.skipIf(native is None, 'requires the compiled Worker extension')
class NativeTopicContracts(unittest.TestCase):
    def setUp(self):
        import r2r_worker_stream as stream
        from r2r.msg import port
        self.stream = stream
        self.port = port
        self.original = stream._zenoh
        stream._zenoh = native
        stream._native_topic_codecs.clear()

    def tearDown(self):
        self.stream._zenoh = self.original

    def test_advertise_uses_the_same_publisher_as_the_lazy_send(self):
        with patch.object(native, 'advertise_topic', return_value=True) as declare:
            self.assertTrue(self.stream.advertise('native-test', 'block'))
            declare.assert_called_once_with('__pubsub_pub__:native-test', 'r2r/pubsub/native-test', 'block')
        with patch.object(native, 'advertise_topic') as declare:
            with self.assertRaises(ValueError):
                self.stream.advertise('native-test', 'invalid')
            declare.assert_not_called()

    def roundtrip(self, name, value):
        pt = self.port.PortType(name)
        msg = self.port.message_class(name).from_dict(value)
        reference = self.port.encode_for_port(pt, msg)
        codec, cls = self.stream._native_topic_codec(pt)
        self.assertIsNotNone(codec)
        encoded = self.stream._pubsub_encode(msg, pt)
        self.assertEqual(encoded, reference)
        self.assertEqual(bytes(codec.prepare(value)), reference)
        self.assertEqual(codec.decode(memoryview(encoded)), value)
        decoded, error = self.stream._pubsub_decode_checked(memoryview(encoded), pt)
        self.assertEqual(error, '')
        self.assertIs(type(decoded), cls)
        self.assertEqual(decoded, msg)
        return encoded

    def test_flat_scalar_codecs_use_identical_wire_and_message_types(self):
        for name, value in [('String', '水🙂\x00'+('x'*1048576)), ('Bool', True),
                            ('Int8', -128), ('UInt8', 255), ('Int32', -2**31),
                            ('UInt64', 2**64-1), ('Float64', -0.0)]:
            with self.subTest(name=name):
                encoded = self.roundtrip('std_msgs/msg/'+name, {'data': value})
                if name == 'Float64':
                    got, _ = self.stream._pubsub_decode_checked(encoded, self.port.PortType('std_msgs/msg/Float64'))
                    self.assertEqual(math.copysign(1, got.data), -1)

    def test_native_string_decode_checks_utf8_and_retains_owned_results(self):
        import gc
        pt = self.port.PortType('std_msgs/msg/String')
        codec, _ = self.stream._native_topic_codec(pt)
        for size in (256, 65536, 1048576):
            text = '水🙂\x00' + 'x' * size
            raw = bytearray(self.port.encode_for_port(pt, {'data': text}))
            decoded = codec.decode(memoryview(raw))
            raw[:] = b'\x00' * len(raw)
            del raw
            gc.collect()
            self.assertEqual(decoded, {'data': text})
            for invalid in (b'\x80', b'\xc0\x80', b'\xed\xa0\x80', b'\xf4\x90\x80\x80', b'\xe6\xb0'):
                raw = bytearray(self.port.encode_for_port(pt, {'data': 'x' * size}))
                raw[-len(invalid)-1:-1] = invalid
                with self.subTest(size=size, invalid=invalid), self.assertRaises(UnicodeDecodeError):
                    codec.decode(memoryview(raw))
                # Public fallback reports the same error as the reference decoder.
                with self.assertRaises(UnicodeDecodeError):
                    self.stream._pubsub_decode_checked(raw, pt)
        raw = bytearray(self.port.encode_for_port(pt, {'data': 'valid'}))
        raw[-1] = ord('x')
        with self.assertRaisesRegex(RuntimeError, 'unterminated'):
            codec.decode(memoryview(raw))

    def test_prepared_frame_retains_snapshot_and_exposes_readonly_buffer(self):
        pt = self.port.PortType('std_msgs/msg/String')
        codec, _ = self.stream._native_topic_codec(pt)
        source = {'data': 'x'*1048576}
        frame = codec.prepare(source)
        source['data'] = 'changed'
        view = memoryview(frame)
        self.assertTrue(view.readonly)
        with self.assertRaises(TypeError):
            view[0] = 0
        del frame, source
        expected = self.port.encode_for_port(pt, {'data': 'x'*1048576})
        self.assertEqual(bytes(view), expected)

    def test_publish_owns_frame_and_never_retries_after_send_error(self):
        pt = self.port.PortType('std_msgs/msg/String')
        calls = []
        def sender(sid, topic, frame):
            calls.append((sid, bytes(frame)))
            self.assertEqual(topic, 'r2r/pubsub/native-test')
            raise RuntimeError('uncertain delivery')
        with patch.object(native, 'declare_publisher') as declaration, patch.object(native, 'publish_topic', sender), \
                patch.object(native, 'publish') as fallback:
            with self.assertRaisesRegex(RuntimeError, 'uncertain delivery'):
                self.stream.publish('native-test', {'data': 'payload'}, pt.name)
            fallback.assert_not_called()
            declaration.assert_not_called()
        self.assertEqual(len(calls), 1)
        self.assertEqual(calls[0][1], self.port.encode_for_port(pt, {'data': 'payload'}))

    def test_nonobject_input_is_rejected_before_descriptor_access(self):
        codec, _ = self.stream._native_topic_codec(self.port.PortType('std_msgs/msg/String'))
        for value in ('text', [1, 2], 3, None, True):
            with self.subTest(value=value), self.assertRaises(TypeError):
                codec.encode(value)

    def test_complete_plain_dict_skips_message_construction(self):
        pt = self.port.PortType('std_msgs/msg/String')
        codec, cls = self.stream._native_topic_codec(pt)
        value = {'data': '水\x00🙂'}
        reference = self.port.encode_for_port(pt, value)
        with patch.object(cls, 'from_dict', side_effect=AssertionError('constructed message')), \
                patch.object(native, 'publish_topic', return_value=True) as send:
            self.assertEqual(self.stream._pubsub_encode(value, pt), reference)
            self.assertTrue(self.stream.publish('dict-test', value, pt.name))
            self.assertEqual(bytes(send.call_args.args[2]), reference)
        with patch.object(cls, 'from_dict', wraps=cls.from_dict) as convert:
            self.assertEqual(self.stream._pubsub_encode({}, pt), bytes(codec.prepare({'data': ''})))
            convert.assert_called_once_with({})
        with self.assertRaises(ValueError):
            self.stream._pubsub_encode({'wrong_name': 'text'}, pt)

    def test_dict_defaults_unknown_fields_and_bounds_match_reference(self):
        for name in ('String', 'Int8', 'Bool'):
            pt = self.port.PortType('std_msgs/msg/'+name)
            self.assertEqual(self.stream._pubsub_encode({}, pt), self.port.encode_for_port(pt, {}))
        pt = self.port.PortType('std_msgs/msg/Int8')
        for value in ({'data': 128}, {'data': '1'}, {'extra': 1}):
            with self.subTest(value=value), self.assertRaises(ValueError):
                self.stream._pubsub_encode(value, pt)

    def test_hash_mismatch_and_humble_off_warn_behavior(self):
        pt = self.port.PortType('std_msgs/msg/String')
        raw = bytearray(self.stream._pubsub_encode({'data': 'ok'}, pt))
        raw[8] ^= 1
        for mode in ('strict', 'warn', 'off'):
            with patch.dict(os.environ, R2R_TYPE_CHECK=mode):
                actual = self.stream._pubsub_decode_checked(raw, pt)
                hdr, ok, error = self.port.check_incoming(pt, raw)
                self.assertEqual(actual[1], '' if ok else error)
                if ok:
                    self.assertEqual(actual[0].data, 'ok')
        humble = self.port.PortType('std_msgs/msg/String@humble')
        got, error = self.stream._pubsub_decode_checked(raw, humble)
        self.assertEqual((got.data, error), ('ok', ''))

    def test_unknown_python_only_and_nested_types_use_reference(self):
        reg = self.port.default_registry()
        reg.add_text('native_topic_test', 'Custom', 'string data\n')
        for name, value in [('native_topic_test/msg/Custom', {'data': 'custom'}),
                            ('geometry_msgs/msg/Twist', {'linear': {'x': 1.0}})]:
            pt = self.port.PortType(name)
            self.assertIsNone(self.stream._native_topic_codec(pt)[0])
            encoded = self.stream._pubsub_encode(value, pt)
            self.assertEqual(encoded, self.port.encode_for_port(pt, value))
            got, error = self.stream._pubsub_decode_checked(encoded, pt)
            self.assertEqual(error, '')
            self.assertEqual(got, self.port.message_class(name).from_dict(value))

    def test_raw_json_stamped_frames_and_wrong_types_keep_reference_behavior(self):
        pt = self.port.PortType('std_msgs/msg/String')
        for raw in (b'raw', b'{"data": "text"}', b'R2RM', b'R2RM\x01'):
            got = self.stream._pubsub_decode_checked(raw, pt)
            with patch.object(native, '_TopicCodec', None):
                reference = self.stream._pubsub_decode_checked(raw, pt)
            self.assertEqual(got, reference)
        # JSON encoding and stamped CDR still decode through the same public API.
        for encoding in ('json', 'cdr'):
            raw = self.port.encode_for_port(self.port.PortType(pt.name, encoding),
                    self.port.message_class(pt.name)(data='stamped'), seq=42)
            got, error = self.stream._pubsub_decode_checked(raw, pt)
            self.assertEqual((got.data, error), ('stamped', ''))
        wrong = self.port.encode_for_port(self.port.PortType('std_msgs/msg/Bool'), {'data': True})
        self.assertIsNone(self.stream._pubsub_decode_checked(wrong, pt)[0])
        self.assertTrue(self.stream._pubsub_decode_checked(wrong, pt)[1])

    def test_legacy_extension_still_declares_and_sends_once(self):
        with patch.object(native, 'publish_topic', None), \
                patch.object(native, 'declare_publisher') as declaration, \
                patch.object(native, 'publish_topic_frame', return_value=True) as sender:
            self.assertTrue(self.stream.publish('legacy-test', {'data': 'ok'}, 'std_msgs/msg/String'))
            declaration.assert_called_once_with('__pubsub_pub__:legacy-test', 'r2r/pubsub/legacy-test')
            sender.assert_called_once()

    def test_lazy_untyped_publish_retains_bytes_and_does_not_redeclare(self):
        with patch.object(native, 'declare_publisher') as declaration, \
                patch.object(native, 'publish_topic', return_value=True) as sender:
            self.assertTrue(self.stream.publish('raw-test', b'a\x00b'))
            declaration.assert_not_called()
            sender.assert_called_once_with('__pubsub_pub__:raw-test', 'r2r/pubsub/raw-test', b'a\x00b')

    def test_large_frame_reuse_preserves_live_views_and_concurrent_snapshots(self):
        import concurrent.futures
        import gc
        pt = self.port.PortType('std_msgs/msg/String')
        codec, _ = self.stream._native_topic_codec(pt)
        original = {'data': 'kept🙂' + 'x'*262144}
        frame = codec.prepare(original)
        view = memoryview(frame)
        expected = self.port.encode_for_port(pt, original)
        del frame
        gc.collect()
        def prepare(index):
            value = {'data': str(index) + '水'*131072}
            frame = codec.prepare(value)
            self.assertEqual(bytes(frame), self.port.encode_for_port(pt, value))
            return memoryview(frame)
        with concurrent.futures.ThreadPoolExecutor(max_workers=4) as pool:
            snapshots = list(pool.map(prepare, range(12)))
        self.assertEqual(bytes(view), expected)
        for index, snapshot in enumerate(snapshots):
            value, error = self.stream._pubsub_decode_checked(snapshot, pt)
            self.assertEqual(error, '')
            self.assertEqual(value.data, str(index) + '水'*131072)
        for _ in range(8):
            transient = codec.prepare({'data': 'y'*1048576})
            del transient
        self.assertEqual(bytes(view), expected)


if __name__ == '__main__':
    unittest.main()
