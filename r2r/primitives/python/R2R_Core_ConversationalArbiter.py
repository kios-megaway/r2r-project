"""Task-bound model arbitration with optional in-process image monitoring."""
import r2r


@r2r.primitive(name='R2R.Core.ConversationalArbiter', version='0.1.0', author='R2R', spec={
    'summary': '根据任务契约仲裁，支持在原语内部监测相机条件',
    'arbitration_protocol': 'r2r.arbitration.v2',
    'args': [{'name': 'model', 'type': 'object', 'summary': '任务内模型连接、预算和多模态配置'},
             {'name': 'profile', 'type': 'string', 'summary': '兼容已有的部署端模型配置名称'}],
    'inputs': [], 'outputs': [], 'waits': [], 'emits': []})
class UserPrimitive(r2r.Arbitrator):
    def setup(self):
        super().setup()
        config = self.params.get('__arbitration_monitor')
        if config is not None:
            if 'model' not in config:
                raise ValueError('the built-in image monitor requires its own lightweight monitor.model')
            from r2r.model_detection import ModelDetector
            self.detector = ModelDetector(config['model'])

    def monitor(self, sample, context):
        return self.detector.detect(sample, context)
