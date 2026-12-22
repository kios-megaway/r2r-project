"""Optional model-backed arbitrator with an overridable sensor monitor."""
from .base import R2RPrimitiveBase


class Arbitrator(R2RPrimitiveBase):
    """Implement monitor(sample, context); business execution stays in the Task."""
    def setup(self):
        if 'model' in self.params or 'profile' in self.params:
            self._model_adapter()

    def _model_adapter(self):
        if not hasattr(self, 'model'):
            if ('model' in self.params) == ('profile' in self.params):
                raise ValueError('configure one model or legacy profile, or override arbitrate(event, context)')
            from .model_arbitration import ModelArbitrator
            self.model = ModelArbitrator(self.params.get('model', self.params.get('profile')))
        return self.model

    def arbitrate(self, event, context):
        model = self._model_adapter()
        sequence = 0
        def emit(text):
            nonlocal sequence
            sequence += 1
            self.publish('arbitration_stream/' + context['base']['session_id'],
                         {'decision_id': context['base']['decision_id'], 'sequence': sequence, 'text': text})
        import r2r
        return model.arbitrate(event, context, on_text=emit, cancelled=r2r.is_cancelled)

    def monitor(self, sample, context):
        """Return Detection(s), or None for unknown. Called off the transport thread."""
        raise NotImplementedError('implement monitor(sample, context)')

    def monitor_status(self):
        runner = getattr(self, '_arbitration_monitor', None)
        return runner.snapshot() if runner is not None else {'state': 'DISABLED'}

    def serve(self, request, context):
        if request != {'operation': 'monitor.status'}:
            raise ValueError('only monitor.status is supported')
        return self.monitor_status()
