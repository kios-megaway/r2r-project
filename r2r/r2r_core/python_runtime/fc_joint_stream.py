"""Explicit simulated VLA -> joint command -> feedback protocol.

VLA predicts bounded trajectories but never calls Simulation.act in stream mode.
A resident Joint.Control owns execution; VLA completes only after matching feedback.
This is a testable adapter contract, not a production actuator safety implementation.
"""
import hashlib
import math
import time
import uuid
from fc_goal import canonical, strict_json, validate_snapshot
from fc_simulation import Simulation, now_ms, read_observations

MAX_TRAJECTORY_POINTS = 16
JOINT_NAMES = ['joint_'+str(i) for i in range(14)]


def digest(value):
    return hashlib.sha256(canonical(value).encode()).hexdigest()


def check_command(command, session, robot, port, controller_id, instance_id):
    required = {'schema_version','session_id','robot_id','controller_id','controller_instance',
                'producer_step','command_id','created_at_unix_ms','expires_at_unix_ms',
                'kind','goal','joint_names','trajectory','command_sha256'}
    if not isinstance(command, dict) or set(command) != required:
        raise ValueError('invalid command envelope')
    if command['schema_version'] != 'fc.joint_command.v1' or command['session_id'] != session or command['robot_id'] != robot:
        raise ValueError('wrong command scope')
    if command['controller_id'] != controller_id or command['controller_instance'] != instance_id:
        raise ValueError('wrong controller instance')
    if command['kind'] != port.removesuffix('_commands') or command['kind'] not in ('grasp','pack'):
        raise ValueError('wrong command port')
    for key in ('producer_step','command_id'):
        if not isinstance(command[key], str) or not 1 <= len(command[key]) <= 128:
            raise ValueError('invalid command identity')
    if command['joint_names'] != JOINT_NAMES:
        raise ValueError('joint order mismatch')
    for key in ('created_at_unix_ms','expires_at_unix_ms'):
        if type(command[key]) is not int:
            raise ValueError('invalid command clock')
    now = now_ms()
    if command['created_at_unix_ms'] > now or command['expires_at_unix_ms'] <= now or not 0 < command['expires_at_unix_ms']-command['created_at_unix_ms'] <= 30000:
        raise ValueError('expired/future command')
    goal = validate_snapshot(canonical(command['goal']), session)
    unsigned = {k:v for k,v in command.items() if k != 'command_sha256'}
    if command['command_sha256'] != digest(unsigned):
        raise ValueError('command hash mismatch')
    points = command['trajectory']
    if not isinstance(points, list) or not 1 <= len(points) <= MAX_TRAJECTORY_POINTS:
        raise ValueError('invalid trajectory size')
    previous = 0
    for point in points:
        if not isinstance(point, dict) or set(point) != {'time_from_start_ms','positions','gripper'}:
            raise ValueError('invalid trajectory point')
        at = point['time_from_start_ms']
        if type(at) is not int or not previous < at <= 5000:
            raise ValueError('invalid trajectory timing')
        previous = at
        values = point['positions']
        if not isinstance(values,list) or len(values) != 14 or any(type(x) not in (float,int) or not math.isfinite(x) or abs(x)>1 for x in values):
            raise ValueError('simulation joint limits exceeded')
        if point['gripper'] not in ('hold','release'):
            raise ValueError('invalid gripper command')
    if points[-1]['gripper'] != ('hold' if command['kind']=='grasp' else 'release'):
        raise ValueError('wrong final gripper state')
    return goal


class CommandExecutor:
    """Bounded in-memory dedup; no eviction and no replay after restart epoch."""
    def __init__(self, sim, controller_id, instance_id):
        self.sim=sim; self.controller_id=controller_id; self.instance_id=instance_id
        self.history={}

    def accept(self, command, port, cancelled):
        # Replay only EXACT previously accepted bytes, even after expiry, never reexecute.
        key=(command.get('producer_step'),command.get('command_id')) if isinstance(command,dict) else (None,None)
        if not all(isinstance(v,str) for v in key):raise ValueError('missing command identity')
        if key in self.history:
            old,result=self.history[key]
            if old!=canonical(command):raise ValueError('conflicting duplicate command')
            return dict(result, replay=True)
        goal=check_command(command,self.sim.session_id,self.sim.robot_id,port,self.controller_id,self.instance_id)
        if len(self.history)>=256:raise ValueError('command history full; explicit restart required')
        if cancelled():raise InterruptedError('cancelled before execution')
        self.sim.audit('joint_command_accepted',controller_id=self.controller_id,command=command)
        try:
            # Simulation.act checks cancellation, posture and business transitions.
            # End positions come from the command, not the VLA process changing state.
            positions=command['trajectory'][-1]['positions']
            state=self.sim.act(command['kind'],{'_command_positions':positions},goal,cancelled,command['producer_step'])
            status='COMPLETED'
        except Exception as exc:
            state={};status='CANCELLED' if cancelled() else 'FAILED'
        result={'schema_version':'fc.joint_feedback.v1','session_id':self.sim.session_id,'robot_id':self.sim.robot_id,
                'controller_id':self.controller_id,'controller_instance':self.instance_id,
                'producer_step':command['producer_step'],'command_id':command['command_id'],
                'command_sha256':command['command_sha256'],'goal_sha256':goal['goal_sha256'],
                'status':status,'finished_at_unix_ms':now_ms(),'positions':state.get('positions',[])}
        self.history[key]=(canonical(command),result)
        self.sim.audit('joint_command_result',controller_id=self.controller_id,result=result)
        return result


def controller_execute(primitive):
    import r2r
    sim=Simulation(primitive._session_id)
    ports={name:primitive.get_input_stream(name) for name in ('grasp_commands','pack_commands')}
    ports={k:v for k,v in ports.items() if v is not None}
    output=primitive.get_output_stream('feedback')
    if not ports or output is None:raise ValueError('command inputs and feedback output required')
    # Initialize actual resources here in a future hardware adapter. The fixture
    # validates its joint-state source before advertising readiness.
    read_observations(primitive,sim,False,r2r.is_cancelled)
    epoch=uuid.uuid4().hex
    executor=CommandExecutor(sim,primitive._step_id,epoch)
    ready={'schema_version':'fc.joint_feedback.v1','session_id':primitive._session_id,'robot_id':sim.robot_id,
           'controller_id':primitive._step_id,'controller_instance':epoch,'status':'READY'}
    sim.audit('joint_controller_ready',controller_id=primitive._step_id,instance_id=epoch)
    last=0
    while not r2r.is_cancelled():
        if time.monotonic()-last>.15:
            if not output.write(canonical(ready).encode()):raise RuntimeError('feedback publication failed')
            last=time.monotonic()
        for port,stream in ports.items():
            raw=stream.read(timeout_ms=30)
            if raw is None:continue
            if r2r.is_cancelled():break
            try:
                command=strict_json(raw)
                result=executor.accept(command,port,r2r.is_cancelled)
                if not output.write(canonical(result).encode()):raise RuntimeError('feedback publication failed')
            except (ValueError,TypeError,KeyError,InterruptedError) as exc:
                sim.audit('joint_command_rejected',controller_id=primitive._step_id,port=port,error=type(exc).__name__)
                # Malformed/untrusted commands don't generate forged correlated successes.
    return primitive.create_result(False,'Simulation joint controller stopped')


def vla_execute(primitive, kind):
    import r2r
    from fc_goal import read_goal
    primitive._fc_goal_hash=None
    sim=Simulation(primitive._session_id)
    if primitive.params.get('goal_mode','stream')!='stream':raise ValueError('goal Stream required')
    goal=read_goal(primitive,primitive.params.get('goal_timeout_ms',5000))
    observations=read_observations(primitive,sim,True,r2r.is_cancelled)
    sim.audit('observations',step_id=primitive._step_id,goal=goal,observations=observations)
    commands=primitive.get_output_stream('commands');feedback=primitive.get_input_stream('feedback')
    if commands is None or feedback is None:raise ValueError('VLA requires commands output and controller feedback input')
    timeout=primitive.params.get('control_timeout_ms',5000)
    if type(timeout) is not int or not 1<=timeout<=30000:raise ValueError('invalid control timeout')
    controller=primitive.params.get('controller_id','joint_controller')
    deadline=time.monotonic()+timeout/1000
    ready=None
    while time.monotonic()<deadline and not r2r.is_cancelled():
        raw=feedback.read(timeout_ms=100)
        if raw is None:continue
        event=strict_json(raw)
        if isinstance(event,dict) and event.get('schema_version')=='fc.joint_feedback.v1' and event.get('session_id')==primitive._session_id and event.get('robot_id')==sim.robot_id and event.get('controller_id')==controller and event.get('status')=='READY':
            if not isinstance(event.get('controller_instance'),str):raise ValueError('missing controller epoch')
            ready=event;break
    if ready is None:raise TimeoutError('joint controller not READY')
    created=now_ms()
    command={'schema_version':'fc.joint_command.v1','session_id':primitive._session_id,'robot_id':sim.robot_id,
             'controller_id':controller,'controller_instance':ready['controller_instance'],
             'producer_step':primitive._step_id,'command_id':uuid.uuid4().hex,
             'created_at_unix_ms':created,'expires_at_unix_ms':created+timeout,
             'kind':kind,'goal':goal,'joint_names':JOINT_NAMES,
             'trajectory':[{'time_from_start_ms':200,'positions':[.1 if kind=='grasp' else .05]*14,
                            'gripper':'hold' if kind=='grasp' else 'release'}]}
    command['command_sha256']=digest(command)
    sim.audit('vla_prediction',step_id=primitive._step_id,command=command)
    deadline=time.monotonic()+timeout/1000;last=0
    while time.monotonic()<deadline and not r2r.is_cancelled():
        if time.monotonic()-last>=.15:
            if not commands.write(canonical(command).encode()):raise RuntimeError('command publication failed')
            last=time.monotonic()
        raw=feedback.read(timeout_ms=50)
        if raw is None:continue
        event=strict_json(raw)
        if not isinstance(event,dict) or any(event.get(k)!=command[k] for k in ('session_id','robot_id','controller_id','controller_instance','producer_step','command_id','command_sha256')):continue
        if event.get('schema_version')!='fc.joint_feedback.v1' or event.get('goal_sha256')!=goal['goal_sha256']:continue
        if time.monotonic()>=deadline:break
        if event.get('status')!='COMPLETED':raise RuntimeError('controller did not complete the command')
        if event.get('positions')!=command['trajectory'][-1]['positions']:raise ValueError('controller position feedback mismatch')
        if r2r.is_cancelled():raise InterruptedError('cancelled after feedback')
        sim.audit('vla_operation_completed',step_id=primitive._step_id,goal=goal,feedback=event)
        result=primitive.create_result(True,'SIMULATION VLA behavior completed after joint feedback')
        result.add_data('goal_sha256',goal['goal_sha256']);result.add_data('command_id',command['command_id'])
        return result
    raise TimeoutError('joint completion unconfirmed; no automatic new action')
