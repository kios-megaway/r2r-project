"""Compile real plugins and exercise the scheduled C ABI/Python boundary."""
import gc
import json
import weakref
import subprocess
from pathlib import Path
import sys
import tempfile
import threading
from types import SimpleNamespace
import unittest
from unittest.mock import patch

from test_native_replica_e2e import compile_package, ROOT
from test_step_management_e2e import BUILD
sys.path.insert(0, str(BUILD / "bridge"))
from r2r.native import load_native_module
from r2r.invocation import InvocationContext
from r2r.stream_processing import StreamStopped
from r2r.replica_state import StateContext

SOURCE = r'''
#include <r2r/primitive.hpp>
class Handler final : public r2r::Primitive {
    int count=0;
public:
    void setup() override { count=0; }
    r2r::Json execute(r2r::Context& ctx) override {
        const auto mode=ctx.param<std::string>("mode", "echo");
        if(mode=="cancelled")return {{"cancelled",ctx.cancelled()}};
        if(mode=="skip")ctx.skip("filtered");
        else if(mode=="complete")ctx.complete();
        else if(mode=="read")return ctx.read("frames").value_or(r2r::Json());
        else if(mode=="roundtrip") {
            auto value=ctx.read("frames");
            if(value)ctx.write("actions",*value);
            return value.value_or(r2r::Json());
        }
        else if(mode=="packed_roundtrip") {
            auto value=ctx.read_packed("frames");
            if(value)ctx.write("actions",*value);
            return {{"ok",value.has_value()},
                {"binary",value && value->is_object() && value->contains("data") && value->at("data").is_binary()}};
        }
        else if(mode=="raw")return {{"size",ctx.read_raw("frames")->size()}};
        else if(mode=="write")ctx.write("actions",{{"json","payload"}});
        return {{"mode",mode}};
    }
    r2r::Result serve(const r2r::Json& request,r2r::InvocationContext& ctx) override {
        if(request.value("fail",false))throw std::runtime_error("native failure");
        if(request.value("background",false)) {
            bool cancelled=false;
            std::thread child([&]{cancelled=ctx.cancelled();});
            child.join();
            return ctx.result({{"cancelled",cancelled}});
        }
        if(request.value("hold",false))ctx.read("frames");
        ++count;
        return ctx.result({{"count",count},{"affinity",ctx.affinity_key},
            {"cancelled",ctx.cancelled()},{"request_id",ctx.request_id}},
            request.value("success",true),"native",{{"count",count}});
    }
    r2r::Json export_state(const r2r::StateContext&) override {return {{"count",count}};}
    void import_state(const r2r::Json& state,const r2r::StateContext&) override {count=state.at("count");}
    r2r::Json export_delta(const r2r::StateContext&) override {return {{"count",count}};}
    void merge_state(const r2r::Json& state,const r2r::StateContext&) override {count=std::max(count,state.at("count").get<int>());}
};
R2R_EXPORT_PRIMITIVE(Handler)
'''


class NativeAdapter(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix='r2r-native-adapter-')
        cls.root = Path(cls.directory.name)
        cls.spec = dict(summary='native adapter contract', args=[], inputs=[], outputs=[], waits=[], emits=[],
                        execution=dict(side_effects=[]), scheduling=dict(replica_safe=True, ram_mb=1,
                            stateful_handoff=True, state_format='count.v1', state_model='mergeable'))
        cls.package = compile_package(cls.root, 'R2R.Test.NativeAdapter', cls.spec, SOURCE)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def setUp(self):
        self.module = load_native_module('R2R.Test.NativeAdapter@1.0.0', self.package)
        self.instance = self.module.UserPrimitive()
        self.instance.params = {}
        self.instance.init({})
        self.instance.configure({})
        self.instance.setup()
        self.worker = SimpleNamespace(is_cancelled=lambda: False, _replica_processing=None)
        self.mock_worker = patch.dict(sys.modules, r2r_worker_stream=self.worker)
        self.mock_worker.start()

    def tearDown(self):
        self.instance.teardown()
        self.instance.cleanup()
        self.instance.cleanup()  # Idempotent release must never destroy twice.
        self.mock_worker.stop()

    def context(self, **fields):
        context = InvocationContext(session_id='session',request_id='request', **fields)
        context.replica_context = dict(affinity_key='camera',version=0,epoch=1,state_format='count.v1')
        return context

    def test_result_identity_checkpoint_and_explicit_failure(self):
        result = self.instance.serve(dict(success=False), self.context()).to_dict()
        self.assertFalse(result['success'])
        self.assertEqual(result['message'], 'native')
        self.assertEqual(result['data']['affinity'], 'camera')
        self.assertEqual(result['checkpoint'], dict(count=1))

    def test_request_cancellation(self):
        result = self.instance.serve({}, self.context(cancelled=lambda: True)).to_dict()
        self.assertTrue(result['data']['cancelled'])

    def test_request_cancellation_is_available_on_cpp_child_threads(self):
        result = self.instance.serve(dict(background=True), self.context(cancelled=lambda: True)).to_dict()
        self.assertTrue(result['data']['cancelled'])

    def test_request_cancellation_does_not_stop_parallel_execute_loop(self):
        entered, release = threading.Event(), threading.Event()
        replies, failures = [], []
        def read(timeout):
            entered.set()
            if not release.wait(5):
                raise RuntimeError('test read was not released')
            return None
        self.instance.get_input_stream = lambda name: SimpleNamespace(read=read)
        def serve():
            try:
                replies.append(self.instance.serve(dict(hold=True), self.context(cancelled=lambda: True)).to_dict())
            except BaseException as error:
                failures.append(error)
        thread = threading.Thread(target=serve)
        thread.start()
        try:
            self.assertTrue(entered.wait(5))
            self.instance.params = dict(mode='cancelled')
            self.assertEqual(self.instance.execute(), dict(cancelled=False))
        finally:
            release.set()
            thread.join(5)
        self.assertFalse(thread.is_alive())
        self.assertFalse(failures)
        self.assertTrue(replies[0]['data']['cancelled'])
        self.assertFalse(self.instance._buffers)

    def test_native_exception_becomes_runtime_exception(self):
        with self.assertRaisesRegex(RuntimeError, 'native failure'):
            self.instance.serve(dict(fail=True), self.context())
        self.assertEqual(self.instance.serve({}, self.context()).to_dict()['data']['count'],1)

    def test_snapshot_import_and_merge_hooks(self):
        context = StateContext(affinity_key='camera', state_format='count.v1', version=1, epoch=1,
                               request_id='request', replica_id='replica', update_id='update')
        self.instance.import_state(dict(count=8), context)
        self.assertEqual(self.instance.export_state(context), dict(count=8))
        self.instance.merge_state(dict(count=9), context)
        self.assertEqual(self.instance.export_delta(context), dict(count=9))

    def test_stream_stop_crosses_the_c_abi_without_losing_type(self):
        stopped = StreamStopped()
        def read(timeout):
            raise stopped
        self.instance.params = dict(mode='read')
        self.instance.get_input_stream = lambda name: SimpleNamespace(read=read)
        with self.assertRaises(StreamStopped) as caught:
            self.instance.execute()
        self.assertIs(caught.exception, stopped)

    def test_skip_and_batch_complete_use_shared_frame_accounting(self):
        seen = []
        self.worker._replica_processing = SimpleNamespace(skip=lambda why: seen.append(why) or True,
                                                         complete=lambda: seen.append('complete') or True)
        for mode in ('skip','complete'):
            self.instance.params = dict(mode=mode)
            self.instance.execute()
        self.assertEqual(seen, ['filtered','complete'])
        self.worker._replica_processing = None
        with self.assertRaisesRegex(ValueError, 'scheduled Stream'):
            self.instance.execute()

    def test_typed_and_legacy_json_reads(self):
        from r2r.msg import message_class
        for value in (message_class('r2r_msgs/msg/Json')(json='hello'), b'{"json":"hello"}'):
            self.instance.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: value)
            self.instance.params = dict(mode='read')
            self.assertEqual(self.instance.execute(), dict(json='hello'))

    def test_byte_array_fields_use_native_json_arrays(self):
        from r2r.msg import message_class
        value = message_class('r2r_msgs/msg/Bytes')(data=b'\x00\xff')
        self.instance.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: value)
        self.instance.params = dict(mode='read')
        self.assertEqual(self.instance.execute(), dict(data=[0,255]))

    def test_raw_read_keeps_wire_bytes(self):
        self.instance.params = dict(mode='raw')
        self.instance.get_input_stream = lambda name: SimpleNamespace(read_raw=lambda timeout: b'\x00\xffR2RM')
        self.assertEqual(self.instance.execute(), dict(size=6))

    def test_typed_output_uses_a_message_not_legacy_json_bytes(self):
        written = []
        self.instance.params = dict(mode='write')
        self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='r2r_msgs/msg/Json',
            write=lambda value: written.append(value) or True)
        self.instance.execute()
        self.assertEqual(written[0].json, 'payload')
        self.assertFalse(self.instance._buffers)

    def test_stream_value_path_bypasses_legacy_json_callbacks(self):
        self.assertTrue(self.instance._host.capabilities & 16)
        self.instance.params = dict(mode='roundtrip')
        payload = dict(text='图像\x00mask', nested=[None, True, False, -2**63, 2**64-1, 0.25, [], {}])
        written = []
        self.instance.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: payload)
        self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='',
            write=lambda value: written.append(value) or True)
        original = self.instance._operation
        def reject_legacy(operation, *args):
            self.assertNotIn(operation, ('read_json', 'write_json', 'cancelled'))
            return original(operation, *args)
        with patch.object(self.instance, '_operation', side_effect=reject_legacy):
            self.assertEqual(self.instance.execute(), payload)
            self.instance.params = dict(mode='cancelled')
            self.assertEqual(self.instance.execute(), dict(cancelled=False))
        self.assertEqual(written, [payload])
        self.assertFalse(self.instance._buffers)

    def test_legacy_and_value_stream_paths_preserve_values_and_timeouts(self):
        current = self.instance._host
        try:
            for host in (current, current._legacy_host):
                self.instance._host = host
                for payload in ({}, [], '', 0, False, dict(text='相机\x00', values=[-2**63, 2**64-1]), None):
                    with self.subTest(capabilities=host.capabilities, payload=payload):
                        written = []
                        self.instance.params = dict(mode='roundtrip')
                        self.instance.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: payload)
                        self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='',
                            write=lambda value: written.append(value) or True)
                        self.assertEqual(self.instance.execute(), payload)
                        self.assertEqual(written, [] if payload is None else [payload])
                        self.assertFalse(self.instance._buffers)
        finally:
            self.instance._host = current

    def test_packed_bytes_roundtrip_and_legacy_fallback(self):
        from r2r.msg import message_class
        payload = bytes((index * 17) % 256 for index in range(256 * 1024))
        message = message_class('r2r_msgs/msg/Bytes')(data=payload)
        from r2r.native import Host
        current = self.instance._host
        arrays = Host.from_buffer_copy(current)
        arrays.capabilities &= ~32
        try:
            for host in (current, arrays, current._legacy_host):
                with self.subTest(capabilities=host.capabilities):
                    written = []
                    self.instance._host = host
                    self.instance.params = dict(mode='packed_roundtrip')
                    self.instance.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: message)
                    self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='r2r_msgs/msg/Bytes',
                        write=lambda value: written.append(value) or True)
                    self.assertEqual(self.instance.execute(), dict(ok=True, binary=bool(host.capabilities & 32)))
                    self.assertEqual(len(written), 1)
                    self.assertEqual(bytes(written[0].data), payload)
                    self.assertFalse(self.instance._buffers)
        finally:
            self.instance._host = current

    def test_packed_read_handles_unframed_bytes_ports(self):
        payload = b'\x00\xffnot-json'
        self.instance.params = dict(mode='packed_roundtrip')
        written = []
        self.instance.get_input_stream = lambda name: SimpleNamespace(
            type_name='r2r_msgs/msg/Bytes', read=lambda timeout: payload)
        self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='r2r_msgs/msg/Bytes',
            write=lambda value: written.append(value) or True)
        self.assertEqual(self.instance.execute(), dict(ok=True, binary=True))
        self.assertEqual(written[0].data, payload)

    def test_packed_read_preserves_nested_messages_and_numeric_arrays(self):
        from r2r.msg import message_class
        from r2r.msg.registry import default_registry
        registry = default_registry()
        registry.add_text('r2r_test', 'PackedChild', 'uint8[] data\nfloat64[2] range\n')
        registry.add_text('r2r_test', 'PackedParent',
                          'r2r_test/PackedChild child\nr2r_test/PackedChild[] children\nint16[3] numbers\n')
        child = message_class('r2r_test/msg/PackedChild')(data=b'\x00\xff', range=[-1.5, 256.5])
        payload = message_class('r2r_test/msg/PackedParent')(child=child, children=[child], numbers=[-2, 0, 1024])
        self.instance.params = dict(mode='packed_roundtrip')
        written = []
        self.instance.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: payload)
        self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='r2r_test/msg/PackedParent',
            write=lambda value: written.append(value) or True)
        self.instance.execute()
        self.assertEqual(written, [payload])
        self.assertIsInstance(written[0].child.data, bytes)
        self.assertEqual(written[0].numbers, [-2, 0, 1024])
        self.assertEqual(written[0].children[0].range, [-1.5, 256.5])

    def test_value_write_failure_preserves_exception_and_releases_buffers(self):
        failure = ValueError('typed output rejected')
        def write(value):
            raise failure
        self.instance.params = dict(mode='write')
        self.instance.get_output_stream = lambda name: SimpleNamespace(type_name='', write=write)
        with self.assertRaises(ValueError) as caught:
            self.instance.execute()
        self.assertIs(caught.exception, failure)
        self.assertFalse(self.instance._buffers)

    def test_host_without_bridge_helper_uses_legacy_stream(self):
        with patch.dict(sys.modules, r2r_worker_zenoh=SimpleNamespace()):
            primitive = self.module.UserPrimitive()
        self.assertEqual(primitive._host.capabilities, 0)
        primitive.params = dict(mode='read')
        primitive.init({})
        primitive.get_input_stream = lambda name: SimpleNamespace(read=lambda timeout: dict(json='legacy'))
        try:
            self.assertEqual(primitive.execute(), dict(json='legacy'))
        finally:
            primitive.cleanup()

    def test_value_input_rejects_oversized_container_before_allocating(self):
        import ctypes as C
        from r2r.native import Buffer
        class Value(C.Structure):
            _fields_ = [('kind', C.c_uint32), ('name', C.c_void_p), ('name_size', C.c_size_t),
                        ('data', C.c_void_p), ('size', C.c_size_t), ('scalar', C.c_uint64)]
        callback = C.CFUNCTYPE(C.c_int, C.c_void_p, C.c_char_p, C.c_char_p,
            C.POINTER(Value), C.c_void_p, C.c_void_p, C.POINTER(Buffer))(self.instance._host.call_value)
        # A non-null sentinel is sufficient: the limit must be checked before traversal.
        value = Value(7, None, 0, 1, 64*1024*1024, 0)
        error = Buffer()
        try:
            status = callback(self.instance._host.context, b'write_json', b'{}', C.byref(value),
                              None, None, C.byref(error))
            self.assertEqual(status, -1)
            self.assertIsInstance(self.instance._local.error, RuntimeError)
            self.assertIn('invalid Stream container', str(self.instance._local.error))
        finally:
            self.instance._host.release(error)
            self.instance._local.error = None
        self.assertFalse(self.instance._buffers)

    def test_native_stream_host_does_not_retain_cleaned_primitive(self):
        primitive = self.module.UserPrimitive()
        primitive.init({})
        primitive.cleanup()
        reference = weakref.ref(primitive)
        del primitive
        gc.collect()
        self.assertIsNone(reference())

    def test_original_abi_without_handler_tail_still_executes(self):
        source = (ROOT/'tests/native_handlers_e2e/legacy.cpp').read_text().replace(
            'R2R.Test.Handler', 'R2R.Test.LegacyAdapter').replace(
            'extern "C" const r2r_plugin_v1*',
            'extern "C" __attribute__((visibility("default"))) const r2r_plugin_v1*')
        package = compile_package(self.root, 'R2R.Test.LegacyAdapter', dict(
            summary='old ABI', args=[], inputs=[], outputs=[], waits=[], emits=[]), source)
        module = load_native_module('R2R.Test.LegacyAdapter', package)
        primitive = module.UserPrimitive()
        primitive.params = {}
        primitive.init({})
        try:
            primitive.configure({})
            primitive.setup()
            self.assertEqual(primitive.execute(), dict(legacy=True))
            primitive.teardown()
        finally:
            primitive.cleanup()

    def test_missing_state_hooks_are_rejected_by_adapter_and_package_probe(self):
        source = r'''#include <r2r/primitive.hpp>
class Handler final : public r2r::Primitive {
public: r2r::Result serve(const r2r::Json&,r2r::InvocationContext&) override {return {};}
};
R2R_EXPORT_PRIMITIVE(Handler)
'''
        package = compile_package(self.root, 'R2R.Test.NoStateAdapter', self.spec, source)
        with self.assertRaisesRegex(ValueError, 'export_state'):
            load_native_module('R2R.Test.NoStateAdapter', package)
        result = subprocess.run([str(BUILD/'bin/r2r_cli'),'pack',str(package),
            '--out',str(self.root/'invalid.tar.gz')], capture_output=True, text=True, timeout=20)
        self.assertNotEqual(result.returncode, 0)
        self.assertIn('export_state', result.stdout+result.stderr)
        self.assertFalse((self.root/'invalid.tar.gz').exists())

    def test_state_tail_without_new_stream_tail_remains_compatible(self):
        source = SOURCE.replace('R2R_EXPORT_PRIMITIVE(Handler)', r'''extern "C" __attribute__((visibility("default")))
const r2r_plugin_v1* r2r_get_plugin_v1() {
    static auto api=*r2r::detail::Export<Handler>::descriptor(R2R_PRIMITIVE_ID);
    api.struct_size=R2R_PLUGIN_V1_STATE_SIZE;
    return &api;
}''')
        package = compile_package(self.root, 'R2R.Test.StateTailAdapter', self.spec, source)
        primitive = load_native_module('R2R.Test.StateTailAdapter', package).UserPrimitive()
        primitive.params = {}
        primitive.init({})
        try:
            context = StateContext(affinity_key='camera', state_format='count.v1', version=1, epoch=1,
                request_id='request', replica_id='replica', update_id='update')
            primitive.import_state(dict(count=7), context)
            self.assertEqual(primitive.export_state(context), dict(count=7))
        finally:
            primitive.cleanup()

    def test_invalid_stream_contracts_fail_in_adapter_and_package_probe(self):
        import copy
        source = r'''#include <r2r/primitive.hpp>
class Handler final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json&,r2r::InvocationContext&) override {return {};}
    LEGACY_HOOK
};
R2R_EXPORT_PRIMITIVE(Handler)
'''
        for case in ('legacy', 'broadcast', 'multiple_ports'):
            with self.subTest(case=case):
                spec = copy.deepcopy(self.spec)
                spec['scheduling'] = dict(replica_safe=True, ram_mb=1, stream=dict(
                    input_mode='partitioned', output_mode='ordered', partition_key='json.id'))
                spec['inputs'] = [dict(name='frames', method='stream', type='r2r_msgs/msg/Json')]
                spec['outputs'] = [dict(name='actions', method='stream', type='r2r_msgs/msg/Json')]
                hook = ''
                adapter_error, probe_error = 'synchronous handler', 'process_stream'
                if case == 'broadcast':
                    spec['scheduling']['stream']['input_mode'] = 'broadcast'
                    hook = 'r2r::Json process_stream(const std::string&,const r2r::Json&,r2r::StreamContext&) override {return r2r::Json::object();}'
                    adapter_error = probe_error = 'aggregate_stream_results'
                if case == 'multiple_ports':
                    spec['scheduling']['stream']['processing'] = 'one_to_one'
                    spec['inputs'].append(dict(name='extra', method='stream', type='r2r_msgs/msg/Json'))
                    adapter_error = probe_error = 'one input and one output'
                name = 'R2R.Test.InvalidStream' + case.replace('_', '').title()
                package = compile_package(self.root, name, spec, source.replace('LEGACY_HOOK', hook))
                with self.assertRaisesRegex(ValueError, adapter_error):
                    load_native_module(name, package)
                archive = self.root / (case + '.tar.gz')
                result = subprocess.run([str(BUILD/'bin/r2r_cli'), 'pack', str(package),
                    '--out', str(archive)], capture_output=True, text=True, timeout=20)
                self.assertNotEqual(result.returncode, 0)
                self.assertIn(probe_error, result.stdout + result.stderr)
                self.assertFalse(archive.exists())

    def test_service_and_arbitration_share_native_identity_and_cancellation(self):
        from r2r.invocation import _handle
        source = r'''#include <r2r/primitive.hpp>
class Handler final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json&,r2r::InvocationContext& ctx) override {return ctx.result();}
    r2r::Json arbitrate(const r2r::Json&,const r2r::Json& frozen,r2r::InvocationContext& ctx) override {
        auto reason=ctx.request_id+(ctx.cancelled()?"-cancelled":"");
        if(frozen.value("schema_version",std::string())=="r2r.arbitration.context.v2") {
            auto value=r2r::arbitration::wait();
            value["interaction"]={{"kind","answer"},{"text",reason},{"evidence_ids",r2r::Json::array()}};
            return value;
        }
        return {{"kind","unhandled"},{"reason",reason}};
    }
};
R2R_EXPORT_PRIMITIVE(Handler)
'''
        for protocol in ('v1', 'v2'):
            with self.subTest(protocol=protocol):
                name = 'R2R.Test.NativeArbitration' + protocol.upper()
                spec = dict(summary='native arbitration', args=[], inputs=[], outputs=[], waits=[], emits=[],
                    arbitration_protocol='r2r.arbitration.' + protocol)
                primitive = load_native_module(name, compile_package(self.root, name, spec, source)).UserPrimitive()
                primitive.params = {}
                primitive.init({})
                try:
                    context = InvocationContext(session_id='session', request_id='decision', cancelled=lambda: True)
                    context.interface = 'arbitrate'
                    frozen = dict(schema_version='r2r.arbitration.context.v2', base=dict(session_id='session')) if protocol == 'v2' else {}
                    result = _handle(primitive, dict(event={}, context=frozen), context).to_dict()['data']
                    if protocol == 'v1':
                        self.assertEqual(result, dict(kind='unhandled', reason='decision-cancelled'))
                    else:
                        self.assertEqual(result['interaction']['text'], 'decision-cancelled')
                        self.assertEqual(result['base'], frozen['base'])
                        self.assertEqual(result['schema_version'], 'r2r.arbitration.response.v2')
                finally:
                    primitive.cleanup()

    def test_rpc_bridge_preserves_bytes_and_request_identity(self):
        from unittest.mock import Mock
        self.worker._zenoh = Mock()
        self.worker._zenoh.query_rpc.return_value = b'{"ok":true}'
        self.worker._zenoh.receive_rpc.return_value = (7, b'{"operation":"query"}')
        self.worker._zenoh.reply_rpc.return_value = True
        call = self.instance._operation
        self.assertEqual(call('ros_rpc_query',dict(key='rpc'),b'{}'), b'{"ok":true}')
        self.worker._zenoh.query_rpc.assert_called_once_with('rpc',b'{}',3000,'')
        self.assertEqual(json.loads(call('ros_rpc_receive',dict(key='rpc'),b'')),dict(id=7,request=dict(operation='query')))
        call('ros_rpc_reply',dict(key='rpc',id=7),b'{}')
        self.worker._zenoh.reply_rpc.assert_called_once_with('rpc',7,b'{}')


class NativeStreamAdapter(unittest.TestCase):
    @classmethod
    def setUpClass(cls):
        cls.directory = tempfile.TemporaryDirectory(prefix='r2r-native-stream-')
        cls.root = Path(cls.directory.name)
        cls.spec = dict(summary='native Stream parity', args=[], waits=[], emits=[],
            inputs=[dict(name='frames',method='stream',type='r2r_msgs/msg/Json')],
            outputs=[dict(name='actions',method='stream',type='r2r_msgs/msg/Json')],
            execution=dict(side_effects=[]), scheduling=dict(replica_safe=True,ram_mb=1,
                stream=dict(input_mode='broadcast',output_mode='ordered',partition_key='json.id')))
        cls.source = r'''#include <r2r/primitive.hpp>
class Handler final : public r2r::Primitive {
public:
    r2r::Result serve(const r2r::Json&,r2r::InvocationContext& ctx) override {
        auto value=ctx.read("frames",1000);
        if(!value)throw std::runtime_error("missing frame");
        ctx.write("actions",*value);
        return ctx.result({{"request_id",ctx.request_id}});
    }
    r2r::Json process_stream(const std::string& port,const r2r::Json& value,r2r::StreamContext& ctx) override {
        return {{"actions",{{"json",r2r::Json{{"value",value.at("json")},{"port",port},
            {"input_id",ctx.input_id},{"partition_key",ctx.partition_key},{"affinity",ctx.affinity_key},
            {"sequence",ctx.sequence},{"generation",ctx.generation},{"cancelled",ctx.cancelled()}}.dump()}}}};
    }
    r2r::Json aggregate_stream_results(const r2r::Json& results,r2r::StreamContext& ctx) override {
        return {{"actions",{{"json",r2r::Json{{"members",results.size()},
            {"first",results.at(0).at("outputs").at("actions").at("json")},{"input_id",ctx.input_id}}.dump()}}}};
    }
};
R2R_EXPORT_PRIMITIVE(Handler)
'''
        cls.package = compile_package(cls.root,'R2R.Test.NativeStreamAdapter',cls.spec,cls.source)

    @classmethod
    def tearDownClass(cls):
        cls.directory.cleanup()

    def setUp(self):
        self.module=load_native_module('R2R.Test.NativeStreamAdapter',self.package)
        self.instance=self.module.UserPrimitive()
        self.instance.params={}
        self.instance.init({})
        self.instance.setup()
        self.worker=SimpleNamespace(is_cancelled=lambda:False)
        self.mock_worker=patch.dict(sys.modules,r2r_worker_stream=self.worker)
        self.mock_worker.start()

    def tearDown(self):
        self.instance.teardown()
        self.instance.cleanup()
        self.mock_worker.stop()

    def context(self):
        from r2r.replica_stream import StreamContext
        return StreamContext('source:1','camera',1,3,'replica',lambda:False,'session','instance')

    def test_legacy_stream_handler_preserves_message_and_identity(self):
        from r2r.msg import message_class
        output=self.instance.process_stream('frames',message_class('r2r_msgs/msg/Json')(json='pixels'),self.context())
        result=json.loads(output['actions'].json)
        self.assertEqual(result,dict(value='pixels',port='frames',input_id='source:1',
            partition_key='camera',affinity='camera',sequence=1,generation=3,cancelled=False))

    def test_broadcast_aggregation_preserves_named_outputs(self):
        from r2r.msg import message_class
        outputs=self.instance.aggregate_stream_results([
            dict(member='a',outputs=dict(actions=message_class('r2r_msgs/msg/Json')(json='mask-a'))),
            dict(member='b',outputs=dict(actions=message_class('r2r_msgs/msg/Json')(json='mask-b')))],self.context())
        self.assertEqual(json.loads(outputs['actions'].json),dict(members=2,first='mask-a',input_id='source:1'))

    def test_compiled_broadcast_hooks_complete_shared_replica_stream(self):
        from r2r.native import _plain
        from r2r.msg import message_class
        from r2r.replica_stream import ReplicaStream, unpack
        from test_replica_stream import FakeEndpoint, FakeTransport
        class TypedTransport(FakeTransport):
            def decode(self, port, raw, **kwargs):
                return message_class('r2r_msgs/msg/Json').from_dict(json.loads(raw))
            def encode(self, port, value, sequence, **kwargs):
                return json.dumps(_plain(value)).encode()
        other = self.module.UserPrimitive()
        other.params = {}
        other.init({})
        other.setup()
        streams = []
        try:
            for member, primitive in (('a', self.instance), ('b', other)):
                endpoint = FakeEndpoint(member, 'inc-' + member)
                primitive.params = endpoint.primitive.params
                endpoint.primitive = primitive
                endpoint._state_policy['scheduling']['stream'].update(
                    input_mode='broadcast', output_mode='ordered', partition_key='json.id')
                stream = ReplicaStream(endpoint, TypedTransport(), lambda: 1.0)
                streams.append(stream)
                stream.topology(dict(token='token', instance_id='inc-' + member, generation=1,
                    aggregator='a', members=dict(a='inc-a', b='inc-b'), committed=True))
            owner = streams[0]
            owner._accept('frames', json.dumps(dict(json=json.dumps(dict(id=7)))).encode())
            owner._dispatch()
            self.assertEqual(len(owner.inflight), 1)
            original_id = next(iter(owner.inflight))
            jobs = list(owner.transport.sent)
            owner.transport.sent.clear()
            for stream in reversed(streams):
                topic = owner.work_topic(stream.member, stream.incarnation)
                work = [raw for sent_topic, raw, _ in jobs if sent_topic == topic]
                self.assertEqual(len(work), 1)
                stream._work(*unpack(work[0]))
                replies = [raw for sent_topic, raw, _ in stream.transport.sent
                    if sent_topic == stream.result_topic(stream.member, stream.incarnation)]
                self.assertEqual(len(replies), 1)
                owner._result(*unpack(replies[0]))
            owner.poll()
            outputs = [json.loads(raw) for topic, raw, _ in owner.transport.sent if topic == 'action_bus']
            self.assertEqual(len(outputs), 1)
            aggregate = json.loads(outputs[0]['json'])
            self.assertEqual(aggregate['members'], 2)
            self.assertEqual(aggregate['input_id'], original_id)
            self.assertEqual(json.loads(aggregate['first'])['input_id'], original_id)
            self.assertEqual(owner.stats['completed'], 1)
            self.assertFalse(owner.inflight)
        finally:
            for stream in streams:
                stream.close()
            other.teardown()
            other.cleanup()

    def test_serve_only_uses_shared_processing_and_keeps_request_identity_separate(self):
        from r2r.stream_processing import StreamProcessing, InputPort, OutputPort
        from r2r.msg import message_class
        processing=StreamProcessing('frames','actions')
        reader=InputPort(processing,'frames','r2r_msgs/msg/Json')
        writer=OutputPort(processing,'actions','r2r_msgs/msg/Json')
        self.instance.get_input_stream=lambda name:reader
        self.instance.get_output_stream=lambda name:writer
        message=message_class('r2r_msgs/msg/Json')(json='pixels')
        self.assertTrue(processing.submit('frame-id',message))
        response=self.instance.serve({},InvocationContext(session_id='session',request_id='request-id')).to_dict()
        self.assertEqual(response['data'],dict(request_id='request-id'))
        record=processing.take_result()
        self.assertEqual(record['input_id'], 'frame-id')
        self.assertEqual(record['port'], 'actions')
        self.assertEqual(record['value'].json, 'pixels')
        self.assertIsNone(processing.active)
        self.assertFalse(self.instance._buffers)
        processing.close()


if __name__ == '__main__':
    unittest.main()
