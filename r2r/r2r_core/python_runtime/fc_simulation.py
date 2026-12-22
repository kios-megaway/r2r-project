"""Explicit simulation backend for the minimal fulfillment example.

Never drives real actuators. Setting mode != simulation fails closed. State is
session-isolated; a process-shared controller lock prevents concurrent writers.
"""
from contextlib import contextmanager
import fcntl
import hashlib
import json
import os
from pathlib import Path
import re
import struct
import time
import uuid
import zlib
from fc_goal import canonical, read_goal
from fc_config import load_config


def now_ms():
    return time.time_ns() // 1_000_000


class Simulation:
    def __init__(self, session_id):
        path = os.environ.get('FC_ROBOT_CONFIG','')
        if not path:
            raise ValueError('FC_ROBOT_CONFIG is required; no implicit simulation')
        self.cfg = load_config(path)
        if self.cfg.get('mode') != 'simulation':
            raise ValueError('Only explicit simulation is implemented; real robot adapter required')
        if not re.fullmatch(r'[A-Za-z0-9_-]{1,128}',session_id):
            raise ValueError('invalid session')
        root = self.cfg.get('evidence_dir','')
        if not root or not Path(root).is_absolute():
            raise ValueError('absolute simulation evidence_dir required')
        self.session_id = session_id
        self.folder = Path(root) / session_id
        self.folder.mkdir(parents=True, exist_ok=True)
        self.state_path = self.folder / 'state.json'
        self.robot_id = self.cfg.get('robot_id','robot_01')

    @contextmanager
    def lock(self, name, nonblocking=False):
        with (self.folder / (name+'.lock')).open('a') as f:
            fcntl.flock(f, fcntl.LOCK_EX | (fcntl.LOCK_NB if nonblocking else 0))
            try:
                yield
            finally:
                fcntl.flock(f, fcntl.LOCK_UN)

    def _state(self):
        if self.state_path.exists():
            return json.loads(self.state_path.read_text())
        return {'location':'start','pose':'unknown','held':None,'packed':[],
                'goal_sha256':None,'batch_id':None,'item_index':-1,'positions':[0.0]*14,'revision':0}

    def state(self):
        with self.lock('state'):
            return self._state()

    def audit(self, event, **data):
        record = dict(data, event=event, session_id=self.session_id, pid=os.getpid(),
                      timestamp_ms=now_ms(), simulation=True)
        with self.lock('audit'):
            with (self.folder/'events.jsonl').open('a') as f:
                f.write(canonical(record)+'\n')
        return record

    def act(self, kind, params, goal, cancelled, step_id):
        with self.lock('controller', nonblocking=True):
            state = self.state()
            if goal and state['goal_sha256'] not in (None,goal['goal_sha256']):
                advance=(goal.get('schema_version')=='fc.item_goal.v1' and state.get('batch_id')==goal['batch_id']
                         and goal['item_index']==state.get('item_index',-1)+1 and state['held'] is None
                         and len(state['packed'])==goal['item_index'] and state['pose']=='transport')
                if not advance:raise ValueError('goal changed within session')
            self.audit('action_start',kind=kind,step_id=step_id,goal=goal)
            duration = self.cfg.get('action_duration_ms',200)
            if type(duration) is not int or not 0 <= duration <= 5000:
                raise ValueError('invalid simulation duration')
            deadline = time.monotonic()+duration/1000
            while time.monotonic()<deadline:
                if cancelled():
                    self.audit('action_cancelled',kind=kind,step_id=step_id)
                    raise InterruptedError('cancelled')
                time.sleep(.02)
            if cancelled():
                raise InterruptedError('cancelled')
            if kind=='control':
                if params.get('pose') != 'transport' or state['held'] is not None:
                    raise ValueError('transport pose requires empty hands')
                state['pose']='transport'
                state['positions']=[0.0]*14
            elif kind=='navigate':
                target = goal['navigation_target'] if goal else params.get('target')
                allowed = self.cfg.get('waypoints',[])
                if target not in allowed or state['pose']!='transport' or state['held'] is not None:
                    raise ValueError('invalid navigation target or posture')
                state['location']=target
            elif kind=='grasp':
                if not goal or state['location']!=goal['navigation_target'] or state['held'] is not None or (state['packed'] and goal.get('schema_version')!='fc.item_goal.v1'):
                    raise ValueError('invalid grasp state')
                if goal['arm'] not in ('left','right'):
                    raise ValueError('dual-arm simulation is not implemented')
                state['held']={k:goal[k] for k in ('target','arm','request_id','goal_sha256')}
                if goal.get('schema_version')=='fc.item_goal.v1':
                    state['held'].update(item_index=goal['item_index'],batch_id=goal['batch_id'])
                state['pose']='present'
                state['positions']=[.1]*14
            elif kind=='pack':
                if not goal or state['held'] is None or state['held']['goal_sha256']!=goal['goal_sha256']:
                    raise ValueError('pack does not match held object')
                if goal['pack_target']!='onboard_box':
                    raise ValueError('unsupported box')
                state['packed'].append(dict(state['held'],box=goal['pack_target'],placement=goal['placement']))
                state['held']=None
                state['pose']='clear'
                state['positions']=[.05]*14
            else:
                raise ValueError('unknown controller action')
            if '_command_positions' in params:
                state['positions']=list(params['_command_positions'])
            if goal:
                state['goal_sha256']=goal['goal_sha256']
                if goal.get('schema_version')=='fc.item_goal.v1':
                    state.update(batch_id=goal['batch_id'],item_index=goal['item_index'])
            state['revision']+=1
            with self.lock('state'):
                temp=self.folder/('state-'+uuid.uuid4().hex+'.tmp')
                temp.write_text(canonical(state)); os.replace(temp,self.state_path)
            self.audit('action_done',kind=kind,step_id=step_id,state=state,goal=goal)
            return state


def png(rgb, width=64, height=48):
    def chunk(kind,data):
        return struct.pack('>I',len(data))+kind+data+struct.pack('>I',zlib.crc32(kind+data)&0xffffffff)
    row=b'\x00'+bytes(rgb)*width
    return b'\x89PNG\r\n\x1a\n'+chunk(b'IHDR',struct.pack('>IIBBBBB',width,height,8,2,0,0,0))+chunk(b'IDAT',zlib.compress(row*height))+chunk(b'IEND',b'')


def frame(sim, port, epoch, seq):
    state=sim.state()
    # Clearly synthetic colors, not a photorealistic scene or grasp perception test.
    rgb=(40+state['revision']*9 % 170,120 if state['held'] else 40,180 if state['packed'] else 60)
    image=png(rgb)
    meta={'schema_version':'r2r.camera_frame.v1','source_id':sim.robot_id+'/'+port,
          'stream_epoch':epoch,'frame_id':str(seq),'captured_at_unix_ms':now_ms(),
          'image_sha256':hashlib.sha256(image).hexdigest(),'session_id':sim.session_id,
          'simulation':True,'simulation_state':state}
    header=canonical(meta).encode()
    return struct.pack('>I',len(header))+header+image,meta


def camera_execute(primitive):
    import r2r
    sim=Simulation(primitive._session_id)
    if primitive.params.get('rig_id')!=sim.robot_id:raise ValueError('rig mismatch')
    outputs={p:primitive.get_output_stream(p) for p in ('head','left_wrist','right_wrist')}
    if any(s is None for s in outputs.values()):raise ValueError('missing camera output')
    epoch=uuid.uuid4().hex;seq=0
    sim.audit('camera_started',epoch=epoch,ports=list(outputs))
    while not r2r.is_cancelled():
        for port,output in outputs.items():
            raw,meta=frame(sim,port,epoch,seq)
            if not output.write(raw):raise ValueError('camera publish failed')
            sim.audit('camera_frame',port=port,frame=meta)
        seq+=1;time.sleep(.05)
    return primitive.create_result(False,'Simulation camera cancelled')


def joints_execute(primitive):
    import r2r
    sim=Simulation(primitive._session_id)
    if primitive.params.get('robot_id')!=sim.robot_id:raise ValueError('robot mismatch')
    rate=primitive.params.get('rate_hz',50)
    if type(rate) is not int or not 1<=rate<=100:raise ValueError('invalid joint rate')
    output=primitive.get_output_stream('state')
    if output is None:raise ValueError('missing joints output')
    epoch=uuid.uuid4().hex;seq=0
    sim.audit('joints_started',epoch=epoch)
    while not r2r.is_cancelled():
        state=sim.state()
        record={'schema_version':'fc.joints.v1','robot_id':sim.robot_id,'session_id':sim.session_id,
                'stream_epoch':epoch,'sequence':seq,'sampled_at_unix_ms':now_ms(),
                'joint_names':['joint_'+str(i) for i in range(14)],'positions':state['positions'],
                'velocities':[0.0]*14,'gripper_states':{'holding':state['held'] is not None},'simulation':True}
        if not output.write(canonical(record).encode()):raise ValueError('joints publish failed')
        seq+=1;time.sleep(1/rate)
    return primitive.create_result(False,'Simulation joints cancelled')


def read_observations(primitive,sim,vision,cancelled):
    from fc_goal import strict_json
    # Reuse the same camera envelope checks as Milestone, including SHA and age.
    # Imported lazily to avoid catalog import cycles.
    from R2R_VLM_Milestone import decode_frame
    ports=['joints']+(['head','left_wrist','right_wrist'] if vision else [])
    inputs={p:primitive.get_input_stream(p) for p in ports}
    if any(x is None for x in inputs.values()):raise ValueError('missing observation stream')
    deadline=time.monotonic()+5
    while time.monotonic()<deadline:
        records={}
        for port,stream in inputs.items():
            if cancelled():raise InterruptedError('cancelled')
            raw=stream.read(timeout_ms=100)
            if raw is None:break
            if port=='joints':
                item=strict_json(raw)
                if item.get('schema_version')!='fc.joints.v1' or item.get('session_id')!=sim.session_id or item.get('robot_id')!=sim.robot_id:
                    raise ValueError('invalid joints identity')
                if item.get('joint_names')!=['joint_'+str(i) for i in range(14)] or len(item.get('positions',[]))!=14:
                    raise ValueError('invalid joint vector')
                timestamp=item.get('sampled_at_unix_ms')
                if type(timestamp) is not int or timestamp>now_ms():raise ValueError('invalid joint time')
                if now_ms()-timestamp>1000:break
            else:
                decoded=decode_frame(raw,0,1000)
                if decoded is None:break
                _,item,_=decoded;timestamp=item['captured_at_unix_ms']
                if item.get('session_id')!=sim.session_id or item['source_id']!=sim.robot_id+'/'+port:
                    raise ValueError('wrong camera binding')
            records[port]=item
        if len(records)==len(ports):
            timestamps=[x.get('captured_at_unix_ms',x.get('sampled_at_unix_ms')) for x in records.values()]
            if max(timestamps)-min(timestamps)<=500:
                return records
    raise TimeoutError('observations unavailable/stale/unsynchronized')


def action_execute(primitive,kind):
    import r2r
    # Worker primitive instances may be pooled: never inherit a previous task goal.
    primitive._fc_goal_hash=None
    sim=Simulation(primitive._session_id)
    params=primitive.params
    dynamic=params.get('goal_mode')=='stream'
    if params.get('goal_mode','static') not in ('static','stream'):
        raise ValueError('invalid goal_mode')
    if dynamic and any(k in params for k in ('target','arm','placement')):
        raise ValueError('mixed static and dynamic targets')
    if kind in ('grasp','pack') and not dynamic:
        raise ValueError('this example requires goal Stream for VLA')
    goal=read_goal(primitive,params.get('goal_timeout_ms',5000)) if dynamic or params.get('wait_for_goal',False) or '__foreach_goal' in params else None
    observations=read_observations(primitive,sim,kind in ('grasp','pack'),r2r.is_cancelled)
    sim.audit('observations',step_id=primitive._step_id,goal=goal,observations=observations)
    state=sim.act(kind,params,goal,r2r.is_cancelled,primitive._step_id)
    result=primitive.create_result(True,'SIMULATION '+kind+' completed; not real hardware/VLA')
    result.add_data('simulation',True)
    if goal:result.add_data('goal_sha256',goal['goal_sha256'])
    return result


def execute_guarded(primitive,fn,*args):
    try:return fn(primitive,*args)
    except Exception as exc:
        return primitive.create_result(False,'FC simulation failed: '+type(exc).__name__)
