"""Public authoring API contracts exercised against both SDK distributions."""
import os
from pathlib import Path
import sys
import unittest
from unittest.mock import patch

ROOT = Path(__file__).resolve().parents[2]
sys.path.insert(0, os.environ.get('R2R_TEST_PYTHON_PACKAGE', str(ROOT / 'r2r_core/python_runtime')))
import r2r
from r2r.core import _current_context
from r2r.invocation import InvocationContext, _handle
from r2r.testing import PrimitiveTest, invoke

SPEC = dict(summary='authoring test', args=[], inputs=[], outputs=[], waits=[], emits=[],
            config_schema=dict(type='object', additionalProperties=False,
                               properties=dict(prefix=dict(type='string', default=''))),
            request_schema=dict(type='object', additionalProperties=False, required=['text'],
                                properties=dict(text=dict(type='string'))),
            result_channels=[dict(name='text', type='string')])


@r2r.primitive(name='R2R.Test.Authoring', version='1.0.0', author='R2R', spec=SPEC)
class Echo(r2r.R2RPrimitiveBase):
    def __init__(self):
        super().__init__()
        self.calls = []
        self.failure = ''

    def configure(self, config):
        self.calls.append('configure')

    def setup(self):
        self.calls.append('setup')
        self.index = 0
        if self.failure == 'setup':
            raise RuntimeError('partial setup')

    def serve(self, request, context):
        self.calls.append('serve')
        self.index += 1
        self.last_context = context
        if self.failure == 'serve':
            raise RuntimeError('handler failed')
        if self.failure == 'result':
            return r2r.Result.failure('expected failure')
        if self.failure == 'channel':
            return dict(wrong=True)
        return r2r.Result.success(data=dict(text=self.config['prefix'] + request['text']))

    def teardown(self):
        self.calls.append('teardown')


class AuthoringTests(unittest.TestCase):
    def test_every_result_import_is_one_type_with_compatible_builders(self):
        from r2r.base import PrimitiveResult as BaseResult
        from r2r.primitive_result import PrimitiveResult as ModuleResult
        self.assertIs(r2r.Result, r2r.PrimitiveResult)
        self.assertIs(BaseResult, ModuleResult)
        value = r2r.Result.success('done', dict(text='hi'))
        self.assertTrue(value.success)
        self.assertEqual(value.message, 'done')
        self.assertEqual(value.data, dict(text='hi'))
        value.set_status(False).set_message('failed').add_data('number', 2)
        self.assertFalse(value.to_dict()['success'])
        value.success = True
        value.data = dict(text='new')
        value.message = 'updated'
        self.assertEqual(value.to_dict(), dict(success=True, message='updated', data=dict(text='new')))
        self.assertFalse(r2r.Result.from_exception(ValueError('bad'), 'input').success)
        self.assertEqual(invoke(Echo, dict(text='hi'))['data'], dict(text='hi'))
        instance = Echo(); instance.failure = 'result'
        self.assertFalse(invoke(instance, dict(text='hi'))['success'])
        instance = Echo(); instance.failure = 'result'; instance.setup()
        self.assertFalse(_handle(instance, {'text':'hi'}, InvocationContext()).to_dict()['success'])

    def test_finite_hooks_defaults_and_result_contract(self):
        instance = Echo()
        result = invoke(instance, dict(text='world'), config=dict(prefix='Hello '))
        self.assertEqual(result['data'], dict(text='Hello world'))
        self.assertEqual(instance.calls, ['configure', 'setup', 'serve', 'teardown'])
        instance.failure = 'channel'
        with self.assertRaisesRegex(ValueError, 'channel mismatch'):
            invoke(instance, dict(text='hi'))
        self.assertEqual(instance.calls[-1], 'teardown')

    def test_invalid_request_precedes_setup_and_cleanup_handles_failures(self):
        instance = Echo()
        with self.assertRaisesRegex(ValueError, 'request'):
            invoke(instance, dict(text=1))
        self.assertEqual(instance.calls, [])
        for failure, message in [('setup','partial setup'), ('serve','handler failed')]:
            instance = Echo(); instance.failure = failure
            with self.assertRaisesRegex(RuntimeError, message):
                invoke(instance, dict(text='hi'))
            self.assertEqual(instance.calls[-1], 'teardown')

    def test_shared_calls_use_one_setup_and_close_owned_resources(self):
        instance = Echo()
        with PrimitiveTest(instance, config=dict(prefix='shared ')) as service:
            with self.assertRaises(ValueError):
                service.call(dict(text=1))
            self.assertEqual(instance.calls, [])
            self.assertEqual(service.call(dict(text='one'))['data']['text'], 'shared one')
            self.assertEqual(service.call(dict(text='two'))['data']['text'], 'shared two')
            manager = instance.create_resource_manager()
            self.assertIsNotNone(manager)
            self.assertEqual(instance.index, 2)
        self.assertEqual(instance.calls, ['configure','setup','serve','serve','teardown'])
        self.assertEqual(instance._resource_managers, [])
        with self.assertRaisesRegex(RuntimeError, 'with block'):
            service.call(dict(text='late'))

    def test_shared_failures_and_thread_context_restoration(self):
        sentinel = object(); previous = getattr(_current_context, 'ctx', None)
        _current_context.ctx = sentinel
        try:
            for failure in ('setup', 'serve'):
                instance = Echo(); instance.failure = failure
                with self.assertRaises(RuntimeError):
                    with PrimitiveTest(instance) as service:
                        service.call(dict(text='hi'))
                self.assertEqual(instance.calls.count('teardown'), 1)
                self.assertIs(_current_context.ctx, sentinel)
        finally:
            if previous is None:
                del _current_context.ctx
            else:
                _current_context.ctx = previous

    def test_cancellation_and_explicit_context(self):
        cancelled = [False]
        with PrimitiveTest(Echo, cancelled=lambda: cancelled[0]) as service:
            service.call(dict(text='one'))
            cancelled[0] = True
            self.assertTrue(r2r.is_cancelled())
            self.assertFalse(service.call(dict(text='two'))['success'])
            custom = InvocationContext(request_id='custom')
            self.assertTrue(service.call(dict(text='three'), context=custom)['success'])
            self.assertIs(service.primitive.last_context, custom)

    def function(self, *, legacy=False):
        namespace = {}
        declaration = "{'summary':'function','args':[],'inputs':[],'outputs':[],'waits':[],'emits':[]"
        if not legacy:
            declaration += ", 'request_schema':{'type':'object','additionalProperties':False,'properties':{'value':{'type':'integer','default':7}}}, 'result_channels':[{'name':'value','type':'integer'}]"
        declaration += '}'
        exec("import r2r\n@r2r.primitive(name='R2R.Test.Function',version='1.0.0',author='R2R',spec=" + declaration + ('' if legacy else ',request_handler=True') + ")\ndef compute(value: int = 1" + ('' if legacy else ', *, context=None') + "):\n    return {'value':value}\n", namespace)
        return namespace['compute'], namespace['UserPrimitive']

    def test_function_contracts_finite_shared_and_no_per_call_reflection(self):
        function, cls = self.function()
        self.assertTrue(function.__r2r_spec__['supports_service'])
        with patch('inspect.signature', side_effect=AssertionError('per-call reflection')):
            self.assertEqual(invoke(function)['data'], {'value':7})
            self.assertEqual(cls().execute('{}')['data'], {'value':7})
            with self.assertRaisesRegex(ValueError, 'request.value'):
                invoke(function, dict(value='2'))
            with PrimitiveTest(function) as service:
                self.assertEqual(service.call(dict(value=9))['data'], {'value':9})
        instance = cls()
        self.assertEqual(_handle(instance, {'value':3}, InvocationContext()).to_dict()['data'], {'value':3})

    def test_legacy_function_coercion_and_cached_signature(self):
        _, cls = self.function(legacy=True)
        with patch('inspect.signature', side_effect=AssertionError('per-call reflection')):
            self.assertEqual(cls().execute('{"value":"2"}')['data'], {'value':2})

    def test_existing_request_function_keeps_finite_protocol_semantics(self):
        namespace = {}
        exec("""import r2r
@r2r.primitive(name='R2R.Test.ExistingFunction', version='1', author='R2R', spec={
    'summary':'existing', 'args':[], 'inputs':[], 'outputs':[], 'waits':[], 'emits':[],
    'request_schema':{'type':'object','properties':{'value':{'type':'integer','default':7}}}})
def existing(value: int):
    return {'success':False,'message':'expected','data':{'value':value}}
""", namespace)
        cls = namespace['UserPrimitive']
        self.assertFalse(hasattr(cls, 'execute_wrapper'))
        self.assertNotIn('supports_service', cls.__r2r_spec__)
        with patch('inspect.signature', side_effect=AssertionError('per-call reflection')):
            result = cls().execute('{}')
        self.assertFalse(result['success'])
        self.assertEqual(result['data'], {'value':7})

    def test_function_business_success_is_not_protocol_status(self):
        spec = dict(SPEC, result_channels=[dict(name='success',type='bool')])
        @r2r.primitive(name='R2R.Test.Boolean',version='1.0.0',author='R2R',spec=spec, request_handler=True)
        def boolean(text, context):
            return {'success': False}
        result = invoke(boolean, dict(text='hi'))
        self.assertTrue(result['success'])
        self.assertEqual(result['data'], {'success':False})

    def test_function_positional_keyword_defaults_and_injected_context(self):
        spec = dict(SPEC, request_schema=dict(type='object', additionalProperties=False,
            properties=dict(text=dict(type='string', default='hi'), count=dict(type='integer'))))
        @r2r.primitive(name='R2R.Test.Parameters', version='1.0.0', author='R2R', spec=spec, request_handler=True)
        def parameters(text, /, count=2, *, context=None):
            return {'text': text * count + context.request_id}
        self.assertEqual(invoke(parameters)['data'], {'text':'hihi'})
        with PrimitiveTest(parameters) as service:
            result = service.call({'text':'x','count':3}, context=InvocationContext(request_id='custom'))
        self.assertEqual(result['data'], {'text':'xxxcustom'})

    def test_local_helpers_are_not_loaded_by_production_imports(self):
        import subprocess
        subprocess.run([sys.executable, '-c',
            "import r2r, sys; assert 'r2r.testing' not in sys.modules; "
            "assert 'r2r.function_adapter' not in sys.modules"], check=True,
            env=dict(os.environ, PYTHONPATH=str(Path(r2r.__file__).parent.parent)))

    def test_full_declarations_still_required(self):
        for field in ('summary','args','inputs','outputs','waits','emits'):
            incomplete = {key:value for key,value in SPEC.items() if key != field}
            @r2r.primitive(name='R2R.Test.Strict',version='1.0.0',author='R2R',spec=incomplete)
            class Strict(r2r.R2RPrimitiveBase):
                def serve(self, request, context): return dict(text='hi')
            with self.assertRaisesRegex(RuntimeError, field):
                invoke(Strict, dict(text='hi'))

    def test_async_and_variadic_functions_fail_at_declaration(self):
        decorator = r2r.primitive(name='R2R.Test.Unsupported', version='1.0.0', author='R2R', spec=SPEC, request_handler=True)
        async def asynchronous(text):
            return dict(text=text)
        def variadic(**kwargs):
            return kwargs
        with self.assertRaisesRegex(ValueError, 'synchronous'):
            decorator(asynchronous)
        with self.assertRaisesRegex(ValueError, 'explicit parameters'):
            decorator(variadic)

    def test_signature_mismatch_rejected_at_declaration(self):
        with self.assertRaisesRegex(ValueError, 'request_schema.properties'):
            @r2r.primitive(name='R2R.Test.Mismatch',version='1.0.0',author='R2R',spec=SPEC, request_handler=True)
            def mismatched(other): return dict(text=other)


if __name__ == '__main__':
    unittest.main()
