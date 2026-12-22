"""Finite ordinary primitive using initialization parameters."""
import r2r


@r2r.primitive(name='R2R.Demo.ReceptionText', version='0.1.0', author='R2R', spec={
    'summary': '整理文本，演示普通 execute 原语和结果引用',
    'args': [{'name': 'text', 'type': 'string', 'required': True},
             {'name': 'prefix', 'type': 'string', 'default': ''},
             {'name': 'suffix', 'type': 'string', 'default': ''}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': [],
    'result_channels': [{'name': 'text', 'type': 'string'}]})
class UserPrimitive(r2r.R2RPrimitiveBase):
    def execute(self):
        return self.create_result().add_data('text', self.params.get('prefix', '') + self.params['text'].strip() + self.params.get('suffix', ''))
