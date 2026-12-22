import pytest
from r2r.replica_stage_runtime import StageJoinBuffer, completion, normalize_stage_results


def test_join_multiple_named_inputs_by_correlation_identity_and_preserve_sources():
    join = StageJoinBuffer(('image', 'depth'), 'meta.frame_id')
    join.add('image', {'meta': {'frame_id': 'f1'}, 'pixels': b'image'})
    join.add('image', {'meta': {'frame_id': 'f2'}, 'pixels': b'image2'})
    assert join.take_ready() is None
    join.add('depth', {'meta': {'frame_id': 'f2'}, 'meters': b'depth2'})
    # Ordered delivery waits for the earlier frame even though f2 is complete.
    assert join.take_ready() is None
    join.add('depth', {'meta': {'frame_id': 'f1'}, 'meters': b'depth'})
    first = join.take_ready()
    second = join.take_ready()
    assert first.frame_id == 'f1'
    assert first.sources['image']['pixels'] == b'image'
    assert first.sources['depth']['meters'] == b'depth'
    assert second.frame_id == 'f2'


def test_join_rejects_duplicate_port_for_same_frame_without_overwriting_source():
    join = StageJoinBuffer(('image', 'depth'), 'frame_id')
    join.add('image', {'frame_id': 9, 'pixels': b'original'})
    join.add('image', {'frame_id': 9, 'pixels': b'duplicate'})
    join.add('depth', {'frame_id': 9, 'depth': 1})
    result = join.take_ready()
    assert result.sources['image']['pixels'] == b'original'
    assert join.dropped == 1


def test_expired_incomplete_frame_does_not_block_later_completed_frame():
    now = [0.0]
    join = StageJoinBuffer(('image', 'depth'), 'frame_id', timeout_ms=100,
                           clock=lambda: now[0])
    join.add('image', {'frame_id': 'incomplete'})
    now[0] = .05
    join.add('image', {'frame_id': 'complete'})
    join.add('depth', {'frame_id': 'complete'})
    now[0] = .101
    result = join.take_ready()
    assert result.frame_id == 'complete'
    assert join.dropped == 1


def test_named_output_cardinality_contracts():
    assert normalize_stage_results({'mask': b'm', 'confidence': .9},
                                   ('mask', 'confidence'), 'one_to_one') == [
        {'mask': b'm', 'confidence': .9}
    ]
    assert normalize_stage_results(None, ('mask',), 'zero_or_one') is None
    assert normalize_stage_results([{'mask': b'a'}, {'mask': b'b'}],
                                   ('mask',), 'one_to_many') == [{'mask': b'a'}, {'mask': b'b'}]
    with pytest.raises(ValueError, match='exactly'):
        normalize_stage_results({'mask': b'm'}, ('mask', 'confidence'), 'one_to_one')
    with pytest.raises(ValueError, match='list or tuple'):
        normalize_stage_results({'mask': b'm'}, ('mask',), 'one_to_many')


def test_multi_output_completion_keeps_source_identity_and_child_indices():
    complete = completion('frame-a', {'image': b'raw'},
                          [{'mask': b'm1'}, {'mask': b'm2'}], 4,
                          ('mask',), 'one_to_many')
    assert complete.frame_id == 'frame-a'
    assert complete.sources['image'] == b'raw'
    assert complete.results == {'frame-a:0': {'mask': b'm1'}, 'frame-a:1': {'mask': b'm2'}}


def test_local_stage_map_uses_frame_identity_for_joined_inputs():
    from collections import deque
    from r2r.replica_stage_runtime import LocalStageMap

    class Input:
        eof = True
        def __init__(self, values): self.values = deque(values)
        def read(self, timeout=0): return self.values.popleft() if self.values else None

    class Primitive:
        params = {}

    declaration = dict(inputs=['image', 'depth'], outputs=['mask'],
        correlation_key='frame_id', cardinality='one_to_one')
    stage = lambda image, depth: {'mask': image['pixels'] + str(depth['depth'])}
    mapped = LocalStageMap(Primitive(), stage, declaration, {
        'image': Input([{'frame_id': 'a', 'pixels': 'A'}, {'frame_id': 'b', 'pixels': 'B'}]),
        'depth': Input([{'frame_id': 'b', 'depth': 2}, {'frame_id': 'a', 'depth': 1}]),
    })
    first, second = next(mapped), next(mapped)
    assert first.frame_id == 'a' and first.results == {'mask': 'A1'}
    assert second.frame_id == 'b' and second.results == {'mask': 'B2'}


def test_distributed_map_fills_worker_window_and_emits_in_input_order():
    from collections import deque
    from concurrent.futures import Future
    from threading import Timer
    from r2r.replica_stage_runtime import LocalStageMap

    class Input:
        eof = True
        def __init__(self, values): self.values = deque(values)
        def read(self, timeout=0): return self.values.popleft() if self.values else None

    class Primitive:
        params = {'__stage_queue_capacity': 4}

    declaration = dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id',
                       cardinality='one_to_one')
    submitted = []
    futures = {}
    def submit(frame_id, sources):
        future = futures[frame_id] = Future()
        submitted.append(frame_id)
        if frame_id == 'second':
            future.set_result('second-result')
        return future

    mapped = LocalStageMap(Primitive(), lambda image: {'mask': image['frame_id']}, declaration,
        {'image': Input([{'frame_id': 'first'}, {'frame_id': 'second'}])}, submit=submit)
    Timer(.04, lambda: futures['first'].set_result('first-result')).start()
    assert next(mapped) == 'first-result'
    assert submitted == ['first', 'second']
    assert next(mapped) == 'second-result'


def test_join_rejects_late_duplicates_after_completion_and_expiry():
    now = [0.0]
    join = StageJoinBuffer(('image', 'depth'), 'frame_id', timeout_ms=100, clock=lambda: now[0])
    join.add('image', {'frame_id': 'done'})
    join.add('depth', {'frame_id': 'done'})
    assert join.take_ready().frame_id == 'done'
    assert join.add('image', {'frame_id': 'done'}) is None
    join.add('image', {'frame_id': 'expired'})
    now[0] = .2
    join.expire()
    assert join.add('image', {'frame_id': 'expired'}) is None
    assert not join.frames


def test_local_fallback_has_no_transport_or_codec_cost_and_propagates_read_errors():
    from r2r.replica_stage_runtime import LocalStageMap
    class Input:
        eof = True
        def __init__(self): self.reads = 0
        def read(self, timeout):
            self.reads += 1
            if self.reads == 1:
                return {'frame_id': 'local'}
            raise OSError('reader failed')
    class Primitive:
        params = {}
    source = Input()
    mapped = LocalStageMap(Primitive(), lambda image: {'mask': image},
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': source})
    result = next(mapped)
    assert result.results['mask'] is result.sources['image']
    assert mapped._transport is None
    with pytest.raises(OSError, match='reader failed'):
        next(mapped)
    assert mapped.closed


def test_closing_stage_map_cancels_prefetched_futures():
    from collections import deque
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import LocalStageMap, StageCompletion
    class Input:
        eof = True
        values = deque([{'frame_id': 'a'}, {'frame_id': 'b'}])
        def read(self, timeout): return self.values.popleft() if self.values else None
    class Primitive:
        params = {}
    futures = []
    def submit(frame_id, sources):
        future = Future()
        futures.append(future)
        if frame_id == 'b':
            futures[0].set_result(StageCompletion('a', {}, {'mask': 1}, 99))
        return future
    mapped = LocalStageMap(Primitive(), None,
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': Input()}, submit=submit)
    assert next(mapped).sequence == 1
    mapped.close()
    assert futures[1].cancelled()
    assert not mapped._pending


def test_remote_loss_returns_work_to_local_owner_thread():
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import LocalStageMap, StageReplicaUnavailable
    class Input:
        eof = True
        def read(self, timeout): return {'frame_id': 'x'}
    class Primitive:
        params = {}
    def submit(*args):
        future = Future()
        future.set_exception(StageReplicaUnavailable())
        return future
    mapped = LocalStageMap(Primitive(), lambda image: {'mask': image['frame_id']},
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': Input()}, submit=submit)
    assert next(mapped).results == {'mask': 'x'}



def test_join_timeout_expires_missing_inputs_but_preserves_completed_frames():
    now = [0.0]
    join = StageJoinBuffer(('image', 'depth'), 'frame_id', timeout_ms=100,
                           clock=lambda: now[0])
    join.add('image', {'frame_id': 'missing'})
    join.add('image', {'frame_id': 'ready'})
    join.add('depth', {'frame_id': 'ready'})
    now[0] = 1.0
    assert join.take_ready().frame_id == 'ready'
    assert join.dropped == 1


def test_request_cancellation_discards_pending_frames_and_reuses_iterator():
    from collections import deque
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import LocalStageMap, StageRequestCancelled
    class Input:
        eof = False
        values = deque([{'frame_id': 'cancelled'}])
        def read(self, timeout): return self.values.popleft() if self.values else None
    class Primitive:
        params = {}
    future = Future()
    cancelled = [False]
    def safe_point():
        if cancelled[0]:
            cancelled[0] = False
            raise StageRequestCancelled()
    def submit(*args):
        cancelled[0] = True
        return future
    source = Input()
    mapped = LocalStageMap(Primitive(), lambda image: {'mask': image['frame_id']},
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': source}, submit=submit, safe_point=safe_point)
    with pytest.raises(StageRequestCancelled):
        next(mapped)
    assert future.cancelled() and not mapped.closed
    mapped.submit = None
    source.values.append({'frame_id': 'next-request'})
    assert next(mapped).results == {'mask': 'next-request'}
    mapped.close()


def test_prefetch_feeds_remotes_before_owner_compute_and_preserves_order():
    from collections import deque
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import LocalStageMap, StageCompletion

    class Input:
        eof = True
        values = deque({'frame_id': str(i)} for i in range(4))
        def read(self, timeout):
            return self.values.popleft() if self.values else None

    class Primitive:
        params = {'__stage_queue_capacity': 4}

    submitted, executed, futures = [], [], {}
    def submit(frame_id, sources):
        submitted.append(frame_id)
        if frame_id == '0':
            return None
        future = futures[frame_id] = Future()
        return future

    def stage(image):
        assert submitted == ['0', '1', '2', '3']
        executed.append(image['frame_id'])
        for frame_id, future in reversed(list(futures.items())):
            future.set_result(StageCompletion(frame_id, {}, {'mask': frame_id}, 99))
        return {'mask': image['frame_id']}

    mapped = LocalStageMap(Primitive(), stage,
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': Input()}, submit=submit, prefetch=lambda: True)
    results = list(mapped)
    assert [item.frame_id for item in results] == ['0', '1', '2', '3']
    assert [item.sequence for item in results] == [1, 2, 3, 4]
    assert executed == ['0']


def test_owner_runs_while_earlier_remote_is_pending_without_reordering():
    from collections import deque
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import LocalStageMap, StageCompletion

    class Input:
        eof = True
        values = deque([{'frame_id': 'remote'}, {'frame_id': 'local'}])
        def read(self, timeout):
            return self.values.popleft() if self.values else None

    class Primitive:
        params = {'__stage_queue_capacity': 2}

    remote = Future()
    def stage(image):
        remote.set_result(StageCompletion('remote', {}, {'mask': 'remote'}, 0))
        return {'mask': image['frame_id']}

    mapped = LocalStageMap(Primitive(), stage,
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': Input()}, submit=lambda frame, sources: remote if frame == 'remote' else None,
        prefetch=lambda: True)
    assert [item.frame_id for item in mapped] == ['remote', 'local']


def paced_map(method, frames, submit, *, distributed=True):
    import threading
    import time
    from r2r.replica_stage_runtime import LocalStageMap
    from r2r.replica_stream import ReplicaStream

    class Scheduler:
        stage_executor = last_delivery = None
        stage_lock = threading.RLock()
        clock = staticmethod(time.monotonic)
        submit_local_stage = ReplicaStream.submit_local_stage
        def delivery_delay(self, ready): return 0
        def _record_output(self, now): pass

    class Input:
        eof = True
        def read(self, timeout): return next(values, None)

    values = iter({'frame_id': frame} for frame in frames)
    return LocalStageMap(object(), method,
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id', cardinality='one_to_one'),
        {'image': Input()}, submit=submit, prefetch=lambda: distributed, scheduler=Scheduler())


def test_paced_owner_delivers_remote_while_later_local_compute_is_blocked():
    import threading
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import StageCompletion

    remote = Future()
    release = threading.Event()
    calls = []
    def stage(image):
        calls.append((image['frame_id'], threading.get_ident()))
        if image['frame_id'] == 'slow':
            remote.set_result(StageCompletion('remote', {}, {'mask': 1}, 99))
            assert release.wait(3)
        return {'mask': image['frame_id']}

    mapped = paced_map(stage, ['remote', 'slow', 'later'],
                       lambda frame, sources: remote if frame == 'remote' else None)
    try:
        assert next(mapped).frame_id == 'remote'
        assert [name for name, _ in calls] == ['slow']
        assert not mapped._pending[0][1].done()
        release.set()
        assert [item.frame_id for item in mapped] == ['slow', 'later']
        assert calls[0][1] == calls[1][1] != threading.get_ident()
    finally:
        release.set()
        mapped.close()
        mapped.scheduler.stage_executor.shutdown()


def test_paced_close_cancels_queued_work_and_waits_for_model_release():
    import threading
    from concurrent.futures import Future, ThreadPoolExecutor
    from r2r.replica_stage_runtime import StageCompletion

    remote = Future()
    release = threading.Event()
    cancelled = threading.Event()
    def stage(image):
        remote.set_result(StageCompletion('remote', {}, {'mask': 1}, 99))
        assert release.wait(3)
        return {'mask': 2}

    mapped = paced_map(stage, ['remote', 'running', 'queued'],
                       lambda frame, sources: remote if frame == 'remote' else None)
    assert next(mapped).frame_id == 'remote'
    queued = mapped._pending[1][1]
    queued.add_done_callback(lambda job: cancelled.set())
    with ThreadPoolExecutor(max_workers=1) as pool:
        closing = pool.submit(mapped.close)
        try:
            assert cancelled.wait(2) and queued.cancelled()
            assert not closing.done()
        finally:
            release.set()
            closing.result(timeout=2)
            mapped.scheduler.stage_executor.shutdown()
    assert not mapped._pending


def test_paced_local_only_avoids_executor_and_last_frame_obeys_delay():
    from unittest.mock import Mock
    mapped = paced_map(lambda image: {'mask': 1}, ['only'], lambda *_: None, distributed=False)
    mapped.scheduler.delivery_delay = Mock(side_effect=[.001, 0])
    assert next(mapped).frame_id == 'only'
    assert mapped.scheduler.stage_executor is None
    assert mapped.scheduler.delivery_delay.call_count == 2
    mapped.close()


def test_paced_stage_propagates_inference_timeout():
    from concurrent.futures import TimeoutError
    def stage(image):
        raise TimeoutError('inference timed out')
    mapped = paced_map(stage, ['failed'], lambda *_: None)
    try:
        with pytest.raises(TimeoutError, match='inference timed out'):
            next(mapped)
        assert mapped.closed
    finally:
        mapped.scheduler.stage_executor.shutdown()


@pytest.mark.parametrize('lead,window,available,expected', [
    (.04, 1, True, ['first', 'latest']),
    (0, 1, True, ['first']),
    (.04, 0, True, ['first']),
    (.04, 1, False, ['first']),
])
def test_pace_prefetch_keeps_head_order_and_respects_live_window(lead, window, available, expected):
    import threading
    from collections import deque
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import LocalStageMap, StageCompletion

    class Camera:
        frames = deque([{'frame_id': 'first'}])
        closed = False

        def read(self, timeout):
            return self.frames.popleft() if self.frames else None

        def pending(self):
            return len(self.frames)

    class Scheduler:
        clock = staticmethod(lambda: 1.0)
        stage_lock = threading.RLock()
        last_delivery = None
        stage_executor = None
        waiting = False

        def live_stage_window(self, capacity):
            return window if self.waiting else 1

        def delivery_delay(self, ready):
            if self.waiting:
                return 0
            self.waiting = True
            camera.frames.extend({'frame_id': key} for key in ('old', 'latest'))
            return .001

        def _record_output(self, now):
            pass

    sent = []

    def submit(frame, sources):
        sent.append(frame)
        job = Future()
        job.set_result(StageCompletion(frame, sources, {'mask': 1}, 0))
        return job

    camera = Camera()
    scheduler = Scheduler()
    mapped = LocalStageMap(object(), lambda **_: None,
        dict(inputs=['image'], outputs=['mask'], correlation_key='frame_id',
             cardinality='one_to_one', input_policy='latest'),
        {'image': camera}, submit=submit, scheduler=scheduler,
        prefetch=lambda: available or not scheduler.waiting)
    mapped.pacing_prefetch_s = lead
    try:
        assert next(mapped).frame_id == 'first'
        assert sent == expected
        if len(expected) > 1:
            assert next(mapped).frame_id == 'latest'
            assert mapped.dropped_inputs == 1
    finally:
        mapped.close()


def test_cancel_pacing_does_not_admit_new_work():
    from r2r.replica_stage_runtime import StageRequestCancelled
    from unittest.mock import Mock

    mapped = paced_map(lambda image: {'mask': 1}, ['only'], lambda *_: None,
                       distributed=False)
    mapped.latest_input = True
    mapped.pacing_prefetch_s = .04
    mapped.scheduler.delivery_delay = Mock(return_value=.02)
    mapped.safe_point = Mock(side_effect=StageRequestCancelled())
    mapped.prefetch = Mock(return_value=True)
    with pytest.raises(StageRequestCancelled):
        mapped._pace()
    mapped.prefetch.assert_not_called()
    mapped.close()


@pytest.mark.parametrize('mode', ['waiting', 'lost', 'model-error', 'reliable'])
def test_latest_can_explicitly_retire_only_replaceable_remote_heads(mode):
    from concurrent.futures import Future
    from r2r.replica_stage_runtime import StageReplicaUnavailable

    first = Future()
    if mode in ('lost', 'reliable'):
        first.set_exception(StageReplicaUnavailable('lost'))
    if mode == 'model-error':
        first.set_exception(RuntimeError('model-error'))
    computed = []
    retired = []

    def local(image):
        computed.append(image['frame_id'])
        return {'mask': image['frame_id']}

    def retire(ready, job, ready_next, unavailable):
        if job is not first or not (ready_next or unavailable):
            return False
        retired.append((ready.sequence, unavailable))
        return True

    mapped = paced_map(local, ['first', 'second'],
                       lambda key, sources: first if key == 'first' else None)
    mapped.latest_input = mode != 'reliable'
    mapped.streams['image'].pending = lambda: 1
    mapped.scheduler.live_stage_window = lambda limit: 2
    mapped.retire_head = retire
    try:
        if mode == 'model-error':
            with pytest.raises(RuntimeError, match='model-error'):
                next(mapped)
            assert not retired
        elif mode == 'reliable':
            assert [x.sequence for x in mapped] == [1, 2]
            assert not retired and 'first' in computed
        else:
            assert [(x.frame_id, x.sequence) for x in mapped] == [('second', 2)]
            assert retired == [(1, mode == 'lost')]
            assert computed == ['second']
    finally:
        mapped.close()
        if mapped.scheduler.stage_executor is not None:
            mapped.scheduler.stage_executor.shutdown()
