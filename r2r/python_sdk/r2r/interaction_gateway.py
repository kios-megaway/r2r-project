"""Optional authenticated HTTP/SSE facade over configured R2R tasks.

Run separately from the Daemon. A single backend worker owns session routing;
HTTP handlers only enqueue commands or read bounded cached snapshots.
"""
import argparse
from collections import deque
import hashlib
import fcntl
import hmac
from http.server import BaseHTTPRequestHandler, ThreadingHTTPServer
import json
import os
from pathlib import Path
import re
import sqlite3
import stat
import threading
import time
import urllib.parse
import uuid
from .management import TaskClient, SessionClient, DaemonError

TERMINAL = frozenset({'COMPLETED', 'CANCELLED', 'FAILED'})
IDENT = re.compile(r'[A-Za-z0-9_-]{1,80}\Z')


class GatewayError(Exception):
    def __init__(self, status, code): self.status=status;self.code=code


class Gateway:
    def __init__(self, agents, tokens, *, socket_path=None, state_path=':memory:', tasks=None, sessions=None, token_config=None, permissions=None):
        if not agents:raise ValueError('agents are required')
        for alias, config in agents.items():
            if not IDENT.fullmatch(alias) or set(config)-{'task_id','source','autostart_client'} or not config.get('task_id'):
                raise ValueError('agent requires task_id')
            if 'autostart_client' in config and (not isinstance(config['autostart_client'],str) or not IDENT.fullmatch(config['autostart_client'])):
                raise ValueError('invalid autostart_client')
        if token_config is None:
            if not tokens: raise ValueError('agents and client tokens are required')
            if any(not isinstance(p,str) or not IDENT.fullmatch(p) for p in tokens):raise ValueError('invalid client principal')
            if any(not isinstance(t,str) or len(t)<24 for t in tokens.values()) or len(set(tokens.values()))!=len(tokens):
                raise ValueError('client tokens must be distinct and contain at least 24 characters')
        self.permissions=permissions if permissions is not None else (token_config or {}).get('permissions',{})
        if not isinstance(self.permissions,dict) or set(self.permissions)-(set(tokens or {}) | set((token_config or {}).get('clients',[])) | set((token_config or {}).get('client_token_env',{}))):raise ValueError('invalid port permissions')
        for principal, grants in self.permissions.items():
            if not isinstance(grants,dict) or set(grants)-set(agents):raise ValueError('invalid agent permission')
            for grant in grants.values():
                if not isinstance(grant,dict) or set(grant)-{'inputs','outputs','control'}:raise ValueError('invalid port permission')
                for direction in ('inputs','outputs'):
                    names=grant.get(direction,[])
                    if not isinstance(names,list) or any(not isinstance(n,str) or not IDENT.fullmatch(n) for n in names):raise ValueError('invalid port permission names')
                if 'control' in grant and type(grant['control']) is not bool:raise ValueError('invalid control permission')
        for alias,config in agents.items():
            principal=config.get('autostart_client')
            if principal and 'source' not in config and not self.permissions.get(principal,{}).get(alias,{}).get('control'):raise ValueError('autostart client requires control permission')

        self.state_lock=None
        if state_path!=':memory:':
            fd=os.open(state_path,os.O_CREAT|os.O_RDWR|os.O_NOFOLLOW,0o600);os.fchmod(fd,0o600);os.close(fd)
            fd=os.open(state_path+'.lock',os.O_CREAT|os.O_RDWR|os.O_NOFOLLOW,0o600)
            info=os.fstat(fd)
            if not stat.S_ISREG(info.st_mode) or info.st_uid!=os.geteuid():
                os.close(fd);raise ValueError('invalid interaction state lock')
            os.fchmod(fd,0o600);self.state_lock=os.fdopen(fd,'a')
            try:fcntl.flock(self.state_lock,fcntl.LOCK_EX|fcntl.LOCK_NB)
            except OSError:
                self.state_lock.close();raise ValueError('interaction state is already owned by another gateway')
        if token_config is not None:
            try:
                from .interaction_tokens import provision_tokens, token_path
                tokens = provision_tokens(token_config, token_path(state_path))
            except Exception:
                if self.state_lock is not None: self.state_lock.close()
                raise
        for config in agents.values():
            if 'autostart_client' in config and config['autostart_client'] not in tokens:
                if self.state_lock is not None:self.state_lock.close()
                raise ValueError('autostart_client must name a configured client')
        self.agents=agents;self.tokens=tokens

        self.tasks=tasks or TaskClient(socket_path=socket_path, timeout=3)
        self.sessions=sessions or SessionClient(socket_path=socket_path, timeout=3)
        self.lock=threading.RLock();self.changed=threading.Condition(self.lock)
        self.stop=threading.Event();self.threads={};self.saved={}
        self.db=sqlite3.connect(state_path,check_same_thread=False)
        self.db.execute('PRAGMA journal_mode=WAL')
        self.db.execute('CREATE TABLE IF NOT EXISTS conversations (key TEXT PRIMARY KEY, state TEXT NOT NULL)')
        for key,raw in self.db.execute('SELECT key,state FROM conversations'):
            state=json.loads(raw)
            if state['agent'] not in agents or key.split(':',1)[0] not in tokens:continue
            state['events']=deque(state['events'],maxlen=512)
            state.setdefault('terminal',False)
            if state.get('pending') or state.get('inflight'):
                # Commands accepted before a crash are never silently replayed across it.
                state['pending']=[];state['state']='UNKNOWN';state['error']='gateway_restarted_with_pending_command'
            self.threads[key]=state
        with self.lock:
            for alias,config in agents.items():
                principal=config.get('autostart_client')
                if principal is None:continue
                key=principal+':'+alias
                if key not in self.threads:
                    key,state=self._get(principal,alias)
                    state['pending'].append({'kind':'start'});state['state']='QUEUED'
                    self._event(state,'session.start_requested',reason='autostart');self._save(key,state)
        self.worker=threading.Thread(target=self._work,name='r2r-interaction',daemon=True);self.worker.start()

    def authenticate(self, token):
        for principal,secret in self.tokens.items():
            if hmac.compare_digest(token.encode(),secret.encode()):return principal
        raise GatewayError(401,'unauthorized')

    def _save(self,key,state):
        version=(state['cursor'],len(state['pending']),state.get('inflight'),state['run_id'],state['session_id'],state['state'],state.get('terminal'),state['error'],state['backend_cursor'],tuple(sorted(state.get('port_cursors',{}).items())))
        if self.saved.get(key)==version:return
        payload=dict(state,events=list(state['events']))
        self.db.execute('INSERT OR REPLACE INTO conversations VALUES (?,?)',(key,json.dumps(payload,ensure_ascii=False)))
        self.db.commit();self.saved[key]=version

    def _event(self,thread,kind,**data):
        thread['cursor']+=1
        event=dict(id=thread['cursor'],type=kind,time_ms=int(time.time()*1000),generation=thread['generation'])
        event.update(data);thread['events'].append(event)
        while len(thread['events'])>1 and sum(len(json.dumps(e)) for e in thread['events'])>4194304:thread['events'].popleft()
        self.changed.notify_all()

    def _get(self,principal,agent):
        if agent not in self.agents:raise GatewayError(404,'agent_not_found')
        if 'source' not in self.agents[agent] and agent not in self.permissions.get(principal,{}):raise GatewayError(403,'agent_forbidden')
        if self.permissions and agent not in self.permissions.get(principal,{}):raise GatewayError(403,'agent_forbidden')
        key=principal+':'+agent
        if key not in self.threads:
            if len(self.threads)>=128:raise GatewayError(429,'conversation_capacity')
            state={'agent':agent,'state':'IDLE','session_id':None,'run_id':None,'generation':0,
                'terminal':False,'cursor':0,'backend_cursor':0,'journal_cursor':0,'events':deque(maxlen=512),
                'messages':{},'pending':[],'error':None,'updated_at_ms':int(time.time()*1000)}
            self.threads[key]=state;self._save(key,state)
        return key,self.threads[key]

    def send(self,principal,agent,body):
        if self.permissions:self._grant(principal,agent,'inputs',self.agents.get(agent,{}).get('source'))
        if set(body)-{'text','message_id'}:raise GatewayError(400,'unknown_input_field')
        text=body.get('text');mid=body.get('message_id')
        if not isinstance(text,str) or not text.strip() or len(text.encode())>4096:raise GatewayError(400,'invalid_text')
        if not isinstance(mid,str) or not IDENT.fullmatch(mid):raise GatewayError(400,'invalid_message_id')
        with self.lock:
            key,state=self._get(principal,agent)
            digest=hashlib.sha256(text.encode()).hexdigest()
            if mid in state['messages']:
                if state['messages'][mid]!=digest:raise GatewayError(409,'message_identity_conflict')
                return {'accepted':True,'duplicate':True,'message_id':mid,'generation':state['generation']}
            if state['state']=='UNKNOWN':raise GatewayError(409,'outcome_unknown')
            if len(state['pending'])>=32 or len(state['messages'])>=4096:raise GatewayError(429,'input_capacity')
            state['messages'][mid]=digest
            state['pending'].append({'kind':'send','message_id':mid,'text':text})
            if state.get('terminal') or not state['session_id']:state['state']='QUEUED'
            self._event(state,'input.accepted',message_id=mid)
            self._save(key,state)
            return {'accepted':True,'duplicate':False,'message_id':mid,'generation':state['generation']}

    def _grant(self,principal,agent,direction,port=None):
        if agent not in self.agents:raise GatewayError(404,'agent_not_found')
        if 'source' in self.agents[agent] and not self.permissions:return
        grant=self.permissions.get(principal,{}).get(agent,{})
        if direction=='control':
            if not grant.get('control',False):raise GatewayError(403,'control_forbidden')
        elif port not in grant.get(direction,[]):raise GatewayError(403,'port_forbidden')

    def _contract(self,agent):
        document=self.tasks.get(self.agents[agent]['task_id'])
        plan=document.get('task',document).get('plan',{})
        from .msg.registry import normalize_type_name
        return {k:dict(v,type=normalize_type_name(v['type'])[0]) for k,v in plan.get('data_sources',{}).items() if v.get('external')}

    def ports(self,principal,agent):
        if agent not in self.agents:raise GatewayError(404,'agent_not_found')
        if 'source' not in self.agents[agent] and agent not in self.permissions.get(principal,{}):raise GatewayError(403,'agent_forbidden')
        result={'inputs':{},'outputs':{}}
        with self.lock:current=self.threads.get(principal+':'+agent)
        contract=current.get('port_contract') if current and not current.get('terminal') else None
        for name,definition in (contract or self._contract(agent)).items():
            access=definition['external']
            for direction in ('inputs','outputs'):
                if access not in ('duplex','input' if direction=='inputs' else 'output'):continue
                try:self._grant(principal,agent,direction,name)
                except GatewayError:continue
                result[direction][name]={k:v for k,v in definition.items() if k in ('type','schema','description','delivery','capacity','max_age_ms','max_skew_ms')}
        return result

    def write(self,principal,agent,body):
        if set(body)-{'port','message_id','type','data','timestamp_ms','correlation'}:raise GatewayError(400,'unknown_input_field')
        port=body.get('port');self._grant(principal,agent,'inputs',port)
        with self.lock:
            current=self.threads.get(principal+':'+agent)
        definition=(current.get('port_contract') if current and not current.get('terminal') and current.get('port_contract') else self._contract(agent)).get(port)
        if not definition or definition['external'] not in ('input','duplex'):raise GatewayError(404,'input_not_found')
        mid=body.get('message_id')
        if not isinstance(mid,str) or not IDENT.fullmatch(mid):raise GatewayError(400,'invalid_message_id')
        from .msg.registry import normalize_type_name
        if not isinstance(body.get('type'),str) or normalize_type_name(body['type'])[0]!=definition['type']:raise GatewayError(400,'input_type_mismatch')
        body=dict(body,type=definition['type'])
        if not isinstance(body.get('data'),dict):raise GatewayError(400,'invalid_message_data')
        if 'timestamp_ms' in body and type(body['timestamp_ms']) is not int:raise GatewayError(400,'invalid_timestamp')
        if 'correlation' in body and not isinstance(body['correlation'],dict):raise GatewayError(400,'invalid_correlation')
        from .msg.codec import from_jsonable, to_jsonable, encode_cdr
        try:
            value=from_jsonable(definition['type'],body['data'])
            message={k:v for k,v in body.items() if k!='port'};message['data']=to_jsonable(value)
            raw=encode_cdr(definition['type'],value)
        except (ValueError,TypeError,KeyError):raise GatewayError(400,'invalid_message_data')
        if len(raw)>1048576:raise GatewayError(413,'message_too_large')
        digest=hashlib.sha256(json.dumps({'port':port,**message},sort_keys=True,allow_nan=False).encode()).hexdigest()
        with self.lock:
            key,state=self._get(principal,agent)
            if mid in state['messages']:
                if state['messages'][mid]!=digest:raise GatewayError(409,'message_identity_conflict')
                return {'accepted':True,'duplicate':True,'message_id':mid,'generation':state['generation']}
            if state['state']=='UNKNOWN':raise GatewayError(409,'outcome_unknown')
            if len(state['pending'])>=32 or len(state['messages'])>=4096:raise GatewayError(429,'input_capacity')
            if sum(len(json.dumps(c)) for c in state['pending'])+len(raw)*2>4194304:raise GatewayError(429,'input_bytes_capacity')
            state['messages'][mid]=digest
            state['pending'].append({'kind':'write','port':port,'message':message,'input_size':len(raw)})
            if state.get('terminal') or not state['session_id']:state['state']='QUEUED'
            self._event(state,'input.accepted',port=port,message_id=mid)
            self._save(key,state);self.changed.notify_all()
            return {'accepted':True,'duplicate':False,'message_id':mid,'generation':state['generation']}

    def read(self,principal,agent,port,after=0):
        self._grant(principal,agent,'outputs',port)
        if type(after) is not int or after<0:raise GatewayError(400,'invalid_cursor')
        with self.lock:
            key,state=self._get(principal,agent)
            page=state.get('port_pages',{}).get(port,{'messages':[],'next_cursor':0,'truncated':False})
            if after>page['next_cursor']:raise GatewayError(409,'future_cursor')
            first=page['messages'][0]['sequence'] if page['messages'] else page['next_cursor']+1
            return {'messages':[m for m in page['messages'] if m['sequence']>after],
                'next_cursor':page['next_cursor'],'truncated':page.get('truncated',False) or after+1<first,'generation':state['generation'],'closed':page.get('closed',state.get('terminal',False))}

    def _poll_ports(self,principal,state):
        if 'source' in self.agents[state['agent']]:return
        ports=self.ports(principal,state['agent'])
        for port,definition in ports['outputs'].items():
            after=state.setdefault('port_cursors',{}).get(port,0)
            page=self.sessions.call('session_io',dict(session_id=state['session_id'],action='read',port=port,after=after,limit=32))
            messages=[]
            for item in page['messages']:
                value=dict(item)
                messages.append(value)
            with self.lock:
                pages=state.setdefault('port_pages',{});previous=pages.get(port,{}).get('messages',[])
                capacity=min(definition.get('capacity',32),256)
                combined=(previous+messages)[-capacity:]
                while len(json.dumps(combined))>2097152 and combined:combined.pop(0)
                pages[port]={'messages':combined,'next_cursor':page['next_cursor'],'truncated':page.get('truncated',False) or pages.get(port,{}).get('truncated',False),'closed':page.get('closed',False)}
                if page.get('truncated'):self._event(state,'gap',scope='port',port=port)
                state['port_cursors'][port]=page['next_cursor']
                for message in messages:self._event(state,'port.data',port=port,message=message)

    def command(self,principal,agent,command,body):
        self._grant(principal,agent,'control')
        with self.lock:
            key,state=self._get(principal,agent)
            if command=='receipt':
                if set(body)!={'output_id','status'} or body['status'] not in ('ACCEPTED','STARTED','COMPLETED','CANCELLED','FAILED','UNKNOWN'):
                    raise GatewayError(400,'invalid_receipt')
                if not isinstance(body['output_id'],str) or len(body['output_id'])>160:raise GatewayError(400,'invalid_output_id')
                pending=dict(kind='receipt',**body)
            else:
                if body:raise GatewayError(400,'unknown_cancel_field')
                pending={'kind':'cancel'}
                # Do not start an unstarted task merely to cancel it.
                state['pending']=[c for c in state['pending'] if c['kind'] not in ('send','start','write')]
            if len(state['pending'])>=32:raise GatewayError(429,'input_capacity')
            state['pending'].append(pending);self._save(key,state);self.changed.notify_all()
            return {'accepted':True}

    def snapshot(self,principal,agent):
        with self.lock:
            _,state=self._get(principal,agent)
            return {k:state[k] for k in ('state','terminal','generation','cursor','error','updated_at_ms')}

    def events(self,principal,agent,after):
        if type(after) is not int or after<0:raise GatewayError(400,'invalid_cursor')
        with self.lock:
            _,state=self._get(principal,agent)
            if after>state['cursor']:raise GatewayError(409,'future_cursor')
            first=state['events'][0]['id'] if state['events'] else state['cursor']+1
            return {'events':[e for e in state['events'] if e['id']>after and (not e.get('port') or e['port'] in self.permissions.get(principal,{}).get(agent,{}).get('outputs',[]) or e['type'].startswith('input.'))],
                'next_cursor':state['cursor'],'truncated':after<first-1,'first_cursor':first}

    def _set(self,state,status,error=None):
        state['updated_at_ms']=int(time.time()*1000)
        if state['state']!=status or state.get('error')!=error:
            state['state']=status;state['error']=error
            self._event(state,'state',state=status,error=error,generation=state['generation'])

    def _tick(self,key,state):
        # One backend worker serializes mutable session routing. No HTTP handler waits here.
        with self.lock:
            command=None
            if state['pending'] and (state['state']!='UNKNOWN' or state['pending'][0]['kind']=='cancel'):
                command=state['pending'].pop(0)
            if command:
                state['inflight']=command['kind'];self._save(key,state)
        try:
            if command:
                if command['kind'] in ('send','start','write'):
                    if not state['session_id'] or state.get('terminal'):
                        with self.lock:
                            self._set(state,'STARTING');state['run_id']='http_'+uuid.uuid4().hex
                            state['session_id']=None;self._save(key,state)
                        receipt=self.tasks.run(self.agents[state['agent']]['task_id'],run_request_id=state['run_id'])
                        with self.lock:
                            state['session_id']=receipt['session_id'];state['generation']+=1;state['terminal']=False
                            state['backend_cursor']=0;state['journal_cursor']=0;state['port_cursors']={};state['port_pages']={};self._save(key,state)
                    deadline=time.monotonic()+5
                    while True:
                        try:
                            if 'source' in self.agents[state['agent']]:self.sessions.conversation_status(state['session_id'])
                            else:
                                active=self.sessions.call('session_io',dict(session_id=state['session_id']))
                                with self.lock:
                                    contract={}
                                    for direction,access in (('inputs','input'),('outputs','output')):
                                        for name,definition in active[direction].items():
                                            contract[name]=dict(definition,external='duplex' if name in contract else access)
                                    state['port_contract']=contract
                            break
                        except Exception:
                            if time.monotonic()>=deadline:raise
                            time.sleep(.05)
                    if command['kind']=='write':
                        try:result=self.sessions.call('session_io',dict(session_id=state['session_id'],action='write',port=command['port'],message=command['message']))
                        except DaemonError as error:
                            if not isinstance(error.details,dict) or error.details.get('accepted') is not False:raise
                            result=error.details
                        with self.lock:
                            self._event(state,'input.published' if result.get('accepted') else 'input.rejected',port=command['port'],message_id=command['message']['message_id'],result=result)
                            self._set(state,'RUNNING')
                    if command['kind']=='send':
                        self.sessions.conversation_reply(state['session_id'],self.agents[state['agent']]['source'],
                            command['text'],event_id=command['message_id'])
                        with self.lock:self._set(state,'THINKING')
                elif command['kind']=='cancel':
                    if not state['session_id'] and state.get('run_id'):
                        recovered=self.tasks.lookup_run(state['run_id'])
                        state['session_id']=recovered.get('session_id')
                        if not state['session_id']:raise ValueError('unresolved launch receipt')
                    if state['session_id']:self.sessions.call('cancel',{'session_id':state['session_id']})
                    with self.lock:
                        if state['session_id']:self._set(state,'STOPPING')
                        else:state['terminal']=True;self._set(state,'CANCELLED')
                elif command['kind']=='receipt':
                    if not state['session_id']:raise ValueError('no active output')
                    self.sessions.conversation_output_receipt(state['session_id'],command['output_id'],command['status'])
                with self.lock:state.pop('inflight',None);self._save(key,state)
            if not state['session_id'] or state.get('terminal') or state['state']=='UNKNOWN':return
            sid=state['session_id']
            report=self.sessions.get(sid)
            status=report['summary']['status']
            if status in ('COMPLETED','FAILED','CANCELLED','INTERRUPTED'):
                with self.lock:
                    state['terminal']=True;self._set(state,'CANCELLED' if status=='INTERRUPTED' else status)
            else:
                if 'source' in self.agents[state['agent']]:current=self.sessions.conversation_status(sid)
                else:
                    try:current=self.sessions.conversation_status(sid)
                    except Exception:current={'state':'RUNNING'}
                with self.lock:
                    if state['state']!='STOPPING':self._set(state,current['state'])
            if 'source' not in self.agents[state['agent']]:
                try:self._poll_ports(key.split(':',1)[0],state)
                except Exception:
                    if not state.get('terminal'):raise
                with self.lock:
                    state['updated_at_ms']=int(time.time()*1000);self._save(key,state)
                return
            try:
                page=self.sessions.conversation_events(sid,after=state['backend_cursor'],limit=256)
            except Exception:
                if state.get('terminal'):return
                raise
            with self.lock:
                if page.get('truncated'):self._event(state,'gap',scope='conversation')
                for event in page['events']:
                    kind=event['kind']
                    if kind in ('text.delta','text.commit','text.revoke'):
                        payload={k:v for k,v in event.items() if k not in ('kind','cursor','timestamp_ms')}
                        self._event(state,kind,**payload)
                    elif kind=='output':
                        output={k:v for k,v in event['output'].items() if k in ('output_id','decision_id','text','kind','status','slot_targets')}
                        self._event(state,'output',output=output)
                    elif kind=='output_receipt':self._event(state,'output.receipt',receipt={k:v for k,v in event.items() if k in ('output_id','status','reason')})
                state['backend_cursor']=page['next_cursor']
                state['updated_at_ms']=int(time.time()*1000);self._save(key,state)
        except Exception as error:
            with self.lock:
                # Lost command replies may mean the command executed. Never repeat it automatically.
                if not state.get('terminal'):self._set(state,'UNKNOWN' if command else 'UNAVAILABLE',type(error).__name__)
                self._save(key,state)

    def _work(self):
        while not self.stop.wait(.1):
            with self.lock:items=list(self.threads.items())
            for key,state in items:
                if self.stop.is_set():break
                self._tick(key,state)

    def close(self):
        self.stop.set();self.worker.join(10)
        if self.worker.is_alive():raise RuntimeError('backend worker did not stop')
        self.db.close()
        if self.state_lock:self.state_lock.close()


class HTTPServer(ThreadingHTTPServer):
    daemon_threads=True
    allow_reuse_address=True
    def __init__(self,address,gateway):
        self.gateway=gateway;self.slots=threading.BoundedSemaphore(32);self.stream_slots=threading.BoundedSemaphore(16)
        super().__init__(address,Handler)
    def process_request(self,request,address):
        if not self.slots.acquire(False):
            request.sendall(b'HTTP/1.1 503 Service Unavailable\r\nConnection: close\r\nContent-Length: 0\r\n\r\n');request.close();return
        try:super().process_request(request,address)
        except BaseException:self.slots.release();raise
    def process_request_thread(self,request,address):
        try:super().process_request_thread(request,address)
        finally:self.slots.release()


class Handler(BaseHTTPRequestHandler):
    protocol_version='HTTP/1.1'
    def log_message(self,*args):pass
    def _json(self,status,value):
        raw=json.dumps(value,ensure_ascii=False).encode()
        self.send_response(status);self.send_header('Content-Type','application/json; charset=utf-8')
        self.send_header('Cache-Control','no-store');self.send_header('Content-Length',str(len(raw)));self.end_headers();self.wfile.write(raw)
    def do_GET(self):self._handle(False)
    def do_POST(self):self._handle(True)
    def _handle(self,post):
        self.connection.settimeout(15)
        gateway=self.server.gateway
        streaming=False
        try:
            auth=self.headers.get('Authorization','')
            principal=gateway.authenticate(auth[7:] if auth.startswith('Bearer ') else '')
            path=urllib.parse.urlsplit(self.path);parts=path.path.strip('/').split('/')
            if len(parts) not in (3,4) or parts[:2]!=['v1','agents']:raise GatewayError(404,'not_found')
            agent=parts[2];action=parts[3] if len(parts)==4 else ''
            if post:
                if self.headers.get('Transfer-Encoding'):raise GatewayError(400,'chunked_requests_not_supported')
                try:length=int(self.headers.get('Content-Length','0'))
                except ValueError:raise GatewayError(400,'invalid_length')
                if not 0<=length<=2097152:raise GatewayError(413,'request_too_large')
                from .model_arbitration import strict_json
                try:body=strict_json(self.rfile.read(length))
                except (ValueError,UnicodeError):raise GatewayError(400,'invalid_json')
                if not isinstance(body,dict):raise GatewayError(400,'object_required')
                if action=='inputs':result=gateway.write(principal,agent,body)
                elif action=='messages':
                    if 'source' in gateway.agents.get(agent,{}):result=gateway.send(principal,agent,body)
                    else:
                        candidates=[(name,definition) for name,definition in gateway.ports(principal,agent)['inputs'].items() if definition['type'] in ('r2r_msgs/msg/Prompt','std_msgs/msg/String')]
                        if len(candidates)!=1:raise GatewayError(409,'select_input_port')
                        name,definition=candidates[0];text=body.get('text')
                        if set(body)-{'text','message_id'} or not isinstance(text,str) or not text.strip() or len(text.encode())>4096:raise GatewayError(400,'invalid_text')
                        result=gateway.write(principal,agent,dict(port=name,type=definition['type'],data={'text':text} if definition['type']=='r2r_msgs/msg/Prompt' else {'data':text},message_id=body.get('message_id')))
                elif action in ('cancel','receipts'):result=gateway.command(principal,agent,'receipt' if action=='receipts' else 'cancel',body)
                else:raise GatewayError(404,'not_found')
                self._json(202,result)
            elif not action:self._json(200,gateway.snapshot(principal,agent))
            elif action=='ports':self._json(200,gateway.ports(principal,agent))
            elif action=='outputs':
                query=urllib.parse.parse_qs(path.query)
                try:after=int(query.get('after',['0'])[0])
                except ValueError:raise GatewayError(400,'invalid_cursor')
                self._json(200,gateway.read(principal,agent,query.get('port',[''])[0],after))
            elif action=='events':
                query=urllib.parse.parse_qs(path.query)
                try:after=int(query.get('after',[self.headers.get('Last-Event-ID','0')])[0])
                except ValueError:raise GatewayError(400,'invalid_cursor')
                page=gateway.events(principal,agent,after)
                if query.get('stream')!=['1']:self._json(200,page);return
                if not self.server.stream_slots.acquire(False):raise GatewayError(429,'stream_capacity')
                streaming=True
                self.send_response(200);self.send_header('Content-Type','text/event-stream');self.send_header('Cache-Control','no-cache')
                self.send_header('Connection','close');self.end_headers();self.close_connection=True
                until=time.monotonic()+30
                while time.monotonic()<until and not gateway.stop.is_set():
                    if page['truncated']:
                        self.wfile.write(b'event: gap\ndata: {"type":"gap","truncated":true}\n\n')
                    for event in page['events']:
                        self.wfile.write(('id: '+str(event['id'])+'\ndata: '+json.dumps(event,ensure_ascii=False)+'\n\n').encode())
                    after=page['next_cursor'];self.wfile.write(b': heartbeat\n\n');self.wfile.flush()
                    with gateway.changed:gateway.changed.wait(1)
                    page=gateway.events(principal,agent,after)
            else:raise GatewayError(404,'not_found')
        except GatewayError as error:
            self.close_connection=True;self._json(error.status,{'error':error.code})
        except (BrokenPipeError,ConnectionResetError,TimeoutError):self.close_connection=True
        except Exception:
            self.close_connection=True;self._json(500,{'error':'gateway_error'})
        finally:
            if streaming:self.server.stream_slots.release()


def main():
    parser=argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--config',type=Path,required=True)
    parser.add_argument('--host',default='127.0.0.1');parser.add_argument('--port',type=int,default=8766)
    args=parser.parse_args()
    from .model_arbitration import strict_json
    config=strict_json(args.config.read_bytes())
    state=Path(config.get('state_path',Path(os.environ.get('XDG_STATE_HOME',Path.home()/'.local/state'))/'r2r/interaction.sqlite3'))
    if not state.is_absolute():state=args.config.resolve().parent/state
    state.parent.mkdir(parents=True,exist_ok=True,mode=0o700)
    gateway=Gateway(config['agents'],None,socket_path=config.get('socket_path'),state_path=str(state),token_config=config)
    os.chmod(state,0o600)
    server=HTTPServer((args.host,args.port),gateway)
    try:server.serve_forever()
    except KeyboardInterrupt:pass
    finally:server.server_close();gateway.close()


if __name__=='__main__':main()
