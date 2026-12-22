#!/usr/bin/env python3
"""Submit exactly one request to an already running R2R.FC.Goal.WebSocket.

Reads token from environment, never command-line args. Acceptance != execution success.
"""
import argparse
import asyncio
import json
import os
from pathlib import Path
import uuid
import yaml
import websockets


async def main(args):
    token=os.environ.get('FC_GOAL_TOKEN','')
    if not token:
        raise SystemExit('Set FC_GOAL_TOKEN in this process environment')
    cfg=yaml.safe_load(args.config.read_text())[args.profile]
    allowed=cfg['targets']
    if args.target is not None and args.target not in allowed:
        raise SystemExit('Unknown target; choose one of: '+', '.join(allowed))
    if cfg.get('host','127.0.0.1')!='127.0.0.1':
        raise SystemExit('This example supports loopback only')
    url='ws://127.0.0.1:'+str(cfg['port'])
    async with websockets.connect(url,open_timeout=5,max_size=16384,compression=None) as ws:
        await ws.send(json.dumps({'type':'auth','token':token}))
        ready=json.loads(await asyncio.wait_for(ws.recv(),5))
        if ready.get('accepts')=='submit_batch':
            entries=yaml.safe_load(args.batch.read_text()) if args.batch else [{'target':args.target,'quantity':args.quantity}]
            if not isinstance(entries,list) or not entries:raise SystemExit('Batch must be a nonempty list')
            items=[]
            for entry in entries:
                if not isinstance(entry,dict) or set(entry)-{'target','quantity','instruction'} or entry.get('target') not in allowed:
                    raise SystemExit('Invalid batch entry or target')
                target=entry['target']
                items.append(dict(target=target,quantity=entry.get('quantity',1),
                                  instruction=entry.get('instruction') or '收集并放置：'+target,**allowed[target]))
            request=dict(type='submit_batch',session_id=ready['session_id'],request_id=args.request_id or uuid.uuid4().hex,items=items)
        else:
            if args.batch or args.quantity!=1:raise SystemExit('Current task accepts one goal, not a batch')
            request=dict(type='submit_goal',session_id=ready['session_id'],request_id=args.request_id or uuid.uuid4().hex,
                         instruction=args.instruction or '拿取并装箱：'+args.target,target=args.target,**allowed[args.target])
        await ws.send(json.dumps(request,ensure_ascii=False))
        response=json.loads(await asyncio.wait_for(ws.recv(),5))
        print(json.dumps(response,ensure_ascii=False,indent=2))
        if response.get('type')!='goal_accepted':
            raise SystemExit(1)

if __name__=='__main__':
    p=argparse.ArgumentParser(description=__doc__)
    p.add_argument('--config',type=Path,default=Path(__file__).with_name('goal.example.yaml'))
    p.add_argument('--profile',default='robot_01_user_goal')
    choice=p.add_mutually_exclusive_group(required=True)
    choice.add_argument('--target')
    choice.add_argument('--batch',type=Path,help='YAML (or JSON) list of target/quantity entries for foreach')
    p.add_argument('--quantity',type=int,default=1)
    p.add_argument('--instruction')
    p.add_argument('--request-id')
    asyncio.run(main(p.parse_args()))
