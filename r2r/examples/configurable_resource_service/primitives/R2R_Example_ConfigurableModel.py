"""Mock inference with replaceable JSON weights; no model framework required."""
import r2r


@r2r.primitive(name='R2R.Example.ConfigurableModel', version='1.0.0', author='R2R',
    spec=dict(summary='通过资源包 API 切换权重的 mock 推理原语',
        args=[], inputs=[], outputs=[], waits=[], emits=[],
        config_schema=dict(type='object', additionalProperties=False, properties=dict(
            weights=dict(type='string', default='', title='权重资源包'),
            device=dict(type='string', default='cpu', title='推理设备'))),
        request_schema=dict(type='object', additionalProperties=False,
            properties=dict(value=dict(type='number', default=1))),
        result_channels=[dict(name='prediction', type='float'), dict(name='weights', type='string')]))
class UserPrimitive(r2r.R2RPrimitiveBase):
    def setup(self):
        self._weights_lease = None
        self.model = dict(scale=1., bias=0.)
        if self.config['weights']:
            manager = self.create_resource_manager(max_entries=1)
            # The built-in json loader is sufficient for mock weights. Real models
            # register their own ResourceLoader here before acquiring the lease.
            self._weights_lease = self.acquire_resource('weights', manager=manager)
            value = self._weights_lease.value
            if not isinstance(value, dict) or type(value.get('scale')) not in (int, float):
                raise ValueError('mock weights must contain a numeric scale')
            self.model = dict(scale=float(value['scale']), bias=float(value.get('bias', 0)))
        self.report_status(details=dict(model=self.model, device=self.config['device']))

    def serve(self, request, context):
        return dict(prediction=request['value'] * self.model['scale'] + self.model['bias'],
                    weights=self.config['weights'])

    def teardown(self):
        if getattr(self, '_weights_lease', None) is not None:
            self._weights_lease.close()
            self._weights_lease = None
        self.model = None
