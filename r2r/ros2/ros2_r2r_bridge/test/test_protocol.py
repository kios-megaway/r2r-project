import time

import pytest

from r2r.ros_contracts import QoS, Stamp, TimeAligner, interface_hash, transform_point
from r2r.ros_protocol import Ledger, ProtocolError
from ros2_r2r_bridge.topics import TopicHistory


@pytest.mark.parametrize('offered,requested,failures', [
    ({},{},[]),
    ({'reliability':'best_effort'},{},['reliability']),
    ({},{'durability':'transient_local'},['durability']),
    ({'deadline_ns':20},{'deadline_ns':10},['deadline_ns']),
    ({'deadline_ns':10},{'deadline_ns':20},[]),
    ({},{'deadline_ns':10},['deadline_ns']),
    ({'deadline_ns':10},{},[]),
    ({},{'liveliness':'manual_by_topic'},['liveliness']),
    ({'liveliness_lease_duration_ns':20},{'liveliness_lease_duration_ns':10},['liveliness_lease_duration_ns']),
    ({'history':'keep_last','depth':1},{'history':'keep_all','depth':50},[]),
])
def test_request_offered_compatibility(offered,requested,failures):
    assert QoS.parse(offered).compatible_with(requested)==failures


def test_ledger_replay_conflict_restart_and_terminal_races(tmp_path):
    path=str(tmp_path/'requests.sqlite')
    ledger=Ledger(path,max_records=2)
    ident='a'*32
    record,fresh=ledger.submit(ident,'add',{'a':1},'service')
    assert fresh and record['state']=='PENDING'
    assert not ledger.submit(ident,'add',{'a':1},'service')[1]
    with pytest.raises(ProtocolError,match='another payload'):
        ledger.submit(ident,'add',{'a':2},'service')
    ledger.feedback(ident,{'value':1})
    ledger.update(ident,state='SUCCEEDED',result={'sum':1})
    ledger.update(ident,state='CANCELED')
    assert ledger.get(ident)['state']=='SUCCEEDED'
    ledger.submit('b'*32,'add',{},'service')
    ledger.close()
    recovered=Ledger(path,max_records=2)
    assert recovered.get(ident)['result']=={'sum':1}
    assert recovered.get('b'*32)['state']=='UNKNOWN'
    with pytest.raises(ProtocolError,match='capacity'):
        recovered.submit('c'*32,'add',{},'service')
    recovered.close()


def test_transient_history_volatile_join_and_explicit_gap():
    history=TopicHistory(QoS(depth=2,durability='transient_local'))
    history.append({'v':0});history.append({'v':1})
    cursor=history.open('late',QoS(durability='transient_local'))['cursor']
    assert history.read('late',cursor)['samples'][0]['message']=={'v':0}
    volatile=history.open('volatile',QoS())['cursor']
    assert not history.read('volatile',volatile)['samples']
    history.append({'v':2})
    assert history.read('late',cursor)['gap']


def test_keep_all_capacity_expiry_and_deadline():
    now=[1]
    history=TopicHistory(QoS(history='keep_all',lifespan_ns=10,deadline_ns=4),max_messages=1,clock=lambda:now[0])
    history.append({'v':1})
    history.open('r',QoS())
    with pytest.raises(ProtocolError,match='budget'):
        history.append({'v':2})
    now[0]=12
    state=history.status()
    assert state['expired']==1 and state['deadline_missed']==2
    history.append({'v':3})
    assert history.status()['retained']==1


def test_bounded_feedback_and_no_terminal_overwrite():
    ledger=Ledger()
    ident='d'*32
    ledger.submit(ident,'fibonacci',{},'action')
    for i in range(100):ledger.feedback(ident,{'n':i})
    record=ledger.get(ident)
    assert len(record['feedback'])==64 and record['feedback'][0]['sequence']==37
    ledger.update(ident,state='SUCCEEDED',result={})
    ledger.feedback(ident,{'late':True})
    assert ledger.get(ident)['feedback_sequence']==100


def test_interface_hash_includes_sections_and_rejects_conflicting_definitions(tmp_path):
    digest=interface_hash('example_interfaces/srv/AddTwoInts')
    assert digest.startswith('R2RI01_')
    path=tmp_path/'example_interfaces/srv'
    path.mkdir(parents=True)
    (path/'AddTwoInts.srv').write_text('int64 a\nint64 b\n---\nfloat64 sum\n')
    assert interface_hash('example_interfaces/srv/AddTwoInts',[tmp_path])!=digest


def test_source_time_alignment_epoch_uncertainty_and_frame_transform():
    aligner=TimeAligner(['camera','lidar'],10,max_samples=2)
    aligner.add('camera',Stamp(100,'robot',1,1),{'frame':'camera'})
    aligner.add('lidar',Stamp(106,'robot',1,1),{'frame':'lidar'})
    matched=aligner.match('camera')
    assert matched['lidar']['delta_ns']==6
    aligner.add('camera',Stamp(200,'robot',1,5),{})
    aligner.add('lidar',Stamp(207,'robot',1,1),{})
    assert aligner.match('camera')['lidar'] is None
    with pytest.raises(ValueError,match='clock'):
        aligner.add('camera',Stamp(1,'robot',2),{})
    transform={'transform':{'translation':{'x':1,'y':2,'z':3},'rotation':{'x':0,'y':0,'z':0,'w':1}}}
    assert transform_point({'x':1,'y':0,'z':0},transform)==dict(x=2,y=2,z=3)
    transform['transform']['rotation']['w']=0
    with pytest.raises(ValueError,match='quaternion'):
        transform_point(dict(x=0,y=0,z=0),transform)


def test_ledger_exclusive_lock_and_failed_constructor_cleanup(tmp_path):
    path = str(tmp_path / 'requests.sqlite')
    ledger = Ledger(path)
    with pytest.raises(BlockingIOError):
        Ledger(path)
    ledger.submit('e'*32, 'add', {}, 'service')
    ledger.close()
    with pytest.raises(ValueError, match='byte limit'):
        Ledger(path, max_bytes=1)
    reopened = Ledger(path)
    assert reopened.get('e'*32)['state'] == 'UNKNOWN'
    reopened.close()


def test_late_confirmed_outcome_resolves_unknown_only():
    ledger = Ledger()
    ident = 'f'*32
    ledger.submit(ident, 'add', {}, 'service')
    ledger.update(ident, state='UNKNOWN', message='transport timeout')
    assert ledger.update(ident, state='SUCCEEDED')['state'] == 'UNKNOWN'
    assert ledger.resolve(ident, state='SUCCEEDED', result={'sum':42})['reconciled']
    assert ledger.resolve(ident, state='CANCELED')['state'] == 'SUCCEEDED'


def test_history_checks_each_expiry_and_reader_ownership():
    now = [1]
    history = TopicHistory(QoS(durability='transient_local'), clock=lambda:now[0])
    history.append({'v':1}, remaining_lifespan_ns=100)
    history.append({'v':2}, remaining_lifespan_ns=10)
    cursor = history.open('reader', QoS(durability='transient_local'))['cursor']
    now[0] = 12
    assert history.status()['expired'] == 1
    assert history.read('reader',cursor)['samples'][0]['message'] == {'v':1}
    now[0] = 50_000_000_000
    history.keepalive('reader')
    now[0] = 100_000_000_000
    assert 'reader' in history.readers
    history.keepalive('reader')
    now[0] += 60_000_000_001
    with pytest.raises(ProtocolError, match='expired'):
        history.keepalive('reader')


def test_time_policy_source_age_future_frame_and_uncertainty():
    from ros2_r2r_bridge.spacetime import SpaceTime
    space = SpaceTime.__new__(SpaceTime)
    space.clock = lambda:dict(nanoseconds=1_000_000_000,clock_id='robot',epoch=1,uncertainty_ns=10)
    space.uncertainty_ns = 10
    message = dict(header=dict(stamp=dict(sec=0,nanosec=999_999_980),frame_id='camera'))
    policy = dict(clock_id='robot',frame_id='camera',max_age_ns=100,future_tolerance_ns=10)
    assert space.validate(message,policy)['nanoseconds'] == 999_999_980
    with pytest.raises(ProtocolError,match='frame'):
        space.validate(message,dict(policy,frame_id='lidar'))
    with pytest.raises(ProtocolError,match='age'):
        space.validate(message,dict(policy,max_age_ns=25))
    message['header']['stamp']['nanosec'] = 1_000_000_010
    with pytest.raises(ProtocolError):
        space.validate(message,policy)
    space.clock = lambda:dict(nanoseconds=1_000_000_000,clock_id='robot',epoch=1,uncertainty_ns=None)
    message['header']['stamp']['nanosec'] = 999_999_980
    with pytest.raises(ProtocolError,match='uncertainty'):
        space.validate(message,policy)


def test_transform_rejects_nonfinite_translation():
    transform = dict(transform=dict(translation=dict(x=float('nan'),y=0,z=0),rotation=dict(x=0,y=0,z=0,w=1)))
    with pytest.raises(ValueError,match='translation'):
        transform_point(dict(x=0,y=0,z=0),transform)


def test_failed_terminal_commit_keeps_outcome_unknown_and_recovers(tmp_path,monkeypatch):
    path=str(tmp_path/'requests.sqlite')
    ledger=Ledger(path)
    ident='a'*32
    ledger.submit(ident,'add',{},'service')
    ledger.update(ident,state='EXECUTING')
    def fail(record):
        raise OSError('simulated full disk')
    monkeypatch.setattr(ledger,'_save',fail)
    with pytest.raises(OSError,match='full disk'):
        ledger.update(ident,state='SUCCEEDED',result={'sum':42})
    assert ledger.get(ident)['state']=='UNKNOWN'
    assert ledger.get(ident)['result'] is None
    assert ledger.update(ident,state='ABORTED')['state']=='UNKNOWN'
    ledger.close()
    recovered=Ledger(path)
    assert recovered.get(ident)['state']=='UNKNOWN'
    recovered.close()


def test_result_over_capacity_cannot_become_false_business_failure():
    ledger=Ledger(max_bytes=2048)
    ident='b'*32
    ledger.submit(ident,'add',{},'service')
    with pytest.raises(ProtocolError,match='capacity'):
        ledger.update(ident,state='SUCCEEDED',result={'large':'x'*3000})
    assert ledger.get(ident)['state']=='UNKNOWN'
    assert ledger.update(ident,state='ABORTED')['state']=='UNKNOWN'
