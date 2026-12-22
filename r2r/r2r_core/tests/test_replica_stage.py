import inspect
import pytest

from r2r import replica_stage
from r2r.core import _collect_replica_stages


def test_replica_stage_is_declarative_and_does_not_wrap_method():
    class Primitive:
        @replica_stage(setup="load_model", teardown="close_model")
        def infer(self, frame):
            return {"mask": frame}

        def load_model(self, context):
            pass

        def close_model(self, context):
            pass

    method = Primitive.infer
    assert method.function.__name__ == "infer"
    declaration = {
        "name": "infer", "setup": "load_model", "teardown": "close_model",
        "inputs": None, "outputs": None, "correlation_key": "frame_id",
        "cardinality": "one_to_one"
    }
    assert method.__r2r_replica_stage__ == declaration
    assert _collect_replica_stages(Primitive) == {"infer": declaration}
    instance = Primitive()
    assert instance.infer is instance.infer
    assert instance.infer(b"frame") == {"mask": b"frame"}


def test_replica_stage_supports_default_stage_lifecycle():
    class Primitive:
        @replica_stage
        def infer(self, frame):
            return frame

    assert _collect_replica_stages(Primitive)["infer"] == {
        "name": "infer", "setup": None, "teardown": None,
        "inputs": None, "outputs": None, "correlation_key": "frame_id",
        "cardinality": "one_to_one"
    }


def test_replica_stage_rejects_missing_lifecycle_hook():
    class Primitive:
        @replica_stage(setup="load_model")
        def infer(self, frame):
            return frame

    with pytest.raises(ValueError, match="hook"):
        _collect_replica_stages(Primitive)


def test_replica_stage_rejects_async_methods():
    async def infer():
        return None

    with pytest.raises(TypeError, match="synchronous"):
        replica_stage(infer)


def test_replica_stage_rejects_invalid_hook_names():
    with pytest.raises(ValueError, match="method name"):
        replica_stage(setup="not a method")


def test_stage_lifecycle_uses_narrow_hooks_and_never_full_lifecycle():
    from r2r.base import R2RPrimitiveBase

    events = []

    class Primitive(R2RPrimitiveBase):
        @replica_stage(setup="load_inference", teardown="close_inference")
        def infer(self, image):
            return image

        def setup(self):
            events.append("full-setup")

        def teardown(self):
            events.append("full-teardown")

        def load_inference(self, context):
            events.append(("stage-setup", context["replica_id"]))

        def close_inference(self, context):
            events.append(("stage-teardown", context["replica_id"]))

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    context = {"replica_id": "replica-1"}
    primitive.initialize_replica_stage("infer", context)
    assert primitive.infer("image") == "image"
    primitive.release_replica_stage("infer", context)
    assert events == [("stage-setup", "replica-1"), ("stage-teardown", "replica-1")]


def test_stage_lifecycle_uses_overridable_default_hooks():
    from r2r.base import R2RPrimitiveBase

    events = []

    class Primitive(R2RPrimitiveBase):
        @replica_stage
        def infer(self, image):
            return image

        def setup_replica_stage(self, stage_name, context):
            events.append(("setup", stage_name))

        def teardown_replica_stage(self, stage_name, context):
            events.append(("teardown", stage_name))

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    primitive.initialize_replica_stage("infer", {})
    primitive.release_replica_stage("infer", {})
    assert events == [("setup", "infer"), ("teardown", "infer")]


def test_failed_stage_setup_runs_teardown_and_preserves_cleanup_failure():
    from r2r.base import R2RPrimitiveBase

    events = []

    class Primitive(R2RPrimitiveBase):
        @replica_stage(setup="load", teardown="close")
        def infer(self, value):
            return value

        def load(self, context):
            events.append("setup")
            raise RuntimeError("load failed")

        def close(self, context):
            events.append("teardown")
            raise OSError("cleanup failed")

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    with pytest.raises(RuntimeError, match="load failed") as captured:
        primitive.initialize_replica_stage("infer", {})
    assert isinstance(captured.value.__cause__, OSError)
    assert primitive._lifecycle_cleanup_failed is True
    assert events == ["setup", "teardown"]


def test_local_stage_map_joins_named_inputs_and_returns_completion():
    from r2r.base import R2RPrimitiveBase

    class Stream:
        def __init__(self, values):
            self.values = list(values)
            self.closed = False

        def read(self, timeout=None):
            return self.values.pop(0) if self.values else None

    class Primitive(R2RPrimitiveBase):
        @replica_stage(inputs=("image", "depth"), outputs=("mask",),
                       correlation_key="frame_id")
        def infer(self, image, depth):
            return {"mask": image["pixels"] + depth["depth"]}

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    primitive.params = {}
    mapped = primitive.infer.map(
        image=Stream([{"frame_id": "f1", "pixels": "img"}]),
        depth=Stream([{"frame_id": "f1", "depth": "depth"}]),
    )
    completion = next(mapped)
    assert completion.frame_id == "f1"
    assert completion.sources["image"]["pixels"] == "img"
    assert completion.results == {"mask": "imgdepth"}


def test_map_requires_explicit_output_contract():
    from r2r.base import R2RPrimitiveBase

    class Primitive(R2RPrimitiveBase):
        @replica_stage(inputs=("image",))
        def infer(self, image):
            return {"mask": image}

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    primitive.params = {}
    with pytest.raises(ValueError, match="declared output"):
        primitive.infer.map(image=object())


@pytest.mark.parametrize('kind', ['async', 'generator', 'async_generator'])
def test_stage_rejects_non_synchronous_methods(kind):
    async def asynchronous(self, image): return image
    def generator(self, image): yield image
    async def async_generator(self, image): yield image
    with pytest.raises(TypeError, match='synchronous'):
        replica_stage({'async': asynchronous, 'generator': generator,
                       'async_generator': async_generator}[kind])


def test_stage_declaration_validates_argument_names_and_hook_signature():
    class WrongInput:
        @replica_stage(inputs=('image',))
        def infer(self, other): return other
    with pytest.raises(ValueError, match='input names'):
        _collect_replica_stages(WrongInput)
    class WrongHook:
        @replica_stage(setup='load')
        def infer(self, image): return image
        def load(self, stage_name, context): pass
    with pytest.raises(ValueError, match='accept context'):
        _collect_replica_stages(WrongHook)


def test_subclass_override_without_decorator_removes_remote_stage():
    class Base:
        @replica_stage
        def infer(self, image): return image
    class Child(Base):
        def infer(self, image): return image
    assert set(_collect_replica_stages(Base)) == {'infer'}
    assert not _collect_replica_stages(Child)


def test_stage_safe_point_restarts_only_between_settled_requests():
    from types import SimpleNamespace
    from r2r.services import ResidentService, _RestartStream
    lifecycle = SimpleNamespace(operation={'status': 'PENDING'})
    service = SimpleNamespace(service_cancelled=lambda: False, _active=None,
        _stream_thread=object(), _stage_lifecycle=lifecycle)
    with pytest.raises(_RestartStream):
        ResidentService._stage_safe_point(service)
    service._active = object()
    service._cancelled = lambda: False
    ResidentService._stage_safe_point(service)


def test_stage_lifecycle_config_restart_uses_only_stage_hooks():
    from types import SimpleNamespace
    from r2r.base import R2RPrimitiveBase
    from r2r.lifecycle import StepLifecycle
    events = []

    class Primitive(R2RPrimitiveBase):
        __r2r_spec__ = {'config_schema': {'type': 'object', 'properties': {
            'threshold': {'type': 'integer', 'default': 5}}}}

        @replica_stage(setup='load', teardown='unload')
        def infer(self, image): return image

        def configure(self, config): raise AssertionError('full configure')
        def setup(self): raise AssertionError('full setup')
        def teardown(self): raise AssertionError('full teardown')
        def load(self, context): events.append(('load', self.config['threshold']))
        def unload(self, context): events.append(('unload', self.config['threshold']))

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    primitive.params = {'__replica_stage_only': True, '__replica_stage': 'infer'}
    lifecycle = StepLifecycle(primitive, resident=True)
    lifecycle.initialize()
    lifecycle.desired = {'threshold': 7}
    lifecycle.desired_revision = 2
    lifecycle.operation = {'status': 'PENDING'}
    service = SimpleNamespace(_active=None, service_cancelled=lambda: False,
        emit=lambda *a, **k: None, ready=lambda: None)
    assert lifecycle.maintain(service)
    assert lifecycle.applied == {'threshold': 7}
    assert lifecycle.applied_revision == 2
    assert lifecycle.generation == 2
    assert lifecycle.operation['status'] == 'SUCCEEDED'
    lifecycle.release()
    assert events == [('load', 5), ('unload', 5), ('load', 7), ('unload', 7)]



def test_loading_stage_runtime_preserves_public_decorator():
    import importlib
    import r2r
    importlib.import_module('r2r.replica_stage_runtime')
    assert r2r.replica_stage is replica_stage
    assert callable(r2r.replica_stage)


def test_latest_stage_admits_only_fresh_frames_and_keeps_source_identity():
    from collections import deque
    from r2r.base import R2RPrimitiveBase

    class Camera:
        def __init__(self):
            self.frames = deque()
            self.decoded = []

        def pending(self):
            return len(self.frames)

        def read_raw(self, timeout):
            return self.frames.popleft() if self.frames else None

        def read(self, timeout):
            value = self.read_raw(timeout)
            self.decoded.append(value)
            return value

    class Primitive(R2RPrimitiveBase):
        @replica_stage(inputs=('image',), outputs=('mask',), input_policy='latest')
        def infer(self, image):
            return {'mask': image['frame_id']}

    Primitive.__r2r_replica_stages__ = _collect_replica_stages(Primitive)
    primitive = Primitive()
    primitive.params = {}
    camera = Camera()
    mapped = primitive.infer.map(image=camera)
    for turn in range(2):
        camera.frames.extend({'frame_id': i + 25*turn} for i in range(25))
        newest = camera.frames[-1]
        result = next(mapped)
        assert result.sources['image'] is newest
        assert result.sequence == turn+1
        assert result.frame_id == str(newest['frame_id'])
        assert result.results == {'mask': newest['frame_id']}
    assert mapped.dropped_inputs == 48
    assert len(camera.decoded) == 2
    mapped.close()


def test_latest_stage_rejects_ambiguous_multi_source_sampling():
    with pytest.raises(ValueError, match='exactly one'):
        replica_stage(inputs=('rgb', 'depth'), input_policy='latest')
    with pytest.raises(ValueError, match='input_policy'):
        replica_stage(inputs=('rgb',), input_policy='invalid')
