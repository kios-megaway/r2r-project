"""Managed VLA mock: policy switching, shared configuration and explicit stop receipts."""
import argparse
import asyncio
import json
from pathlib import Path
import sys

ROOT = Path(__file__).resolve().parents[3]
sys.path.insert(0, str(ROOT))
for sdk in (ROOT / 'r2r_core/python_runtime', ROOT / 'python_runtime'):
    if (sdk / 'r2r/resources.py').is_file():
        sys.path.insert(0, str(sdk))
        break
from r2r.resources import ResourceManager, ResourceSpec
from workflow import (ActionController, ManagedActionAdapter, ManagedTarget, ResourceCatalog,
                      RunStore, WorkflowRuntime, compile_workflow, receipt)
from workflow.__main__ import load

HERE = Path(__file__).resolve().parent
TARGET = 'R2R.VLA.ManagedMock__acme'


class MockVLA:
    """Simulation only. A real backend must obtain stopped confirmation from its controller."""
    def __init__(self, mode):
        self.mode = mode
        self.started, self.release = asyncio.Event(), asyncio.Event()
        self.results = {}

    async def execute(self, context, inputs):
        context.verify_authority()
        policy, robot = context.resource('policy'), context.resource('robot')
        self.started.set()
        if self.mode != 'normal':
            await self.release.wait()
        context.verify_authority()
        result = receipt(context.invocation_id, 'COMPLETED', stopped=True,
                         output={'done': True, 'policy': policy['skill'], 'robot': robot['robot']})
        self.results[context.invocation_id] = result
        return result

    async def query(self, invocation_id):
        return self.results.get(invocation_id, receipt(invocation_id, 'RUNNING'))

    async def cancel(self, invocation_id):
        if self.mode == 'confirmed-cancel':
            result = receipt(invocation_id, 'CANCELLED', stopped=True)
            self.results[invocation_id] = result
            return result
        return receipt(invocation_id, 'UNKNOWN')


async def run(store_path, mode='normal', request_key='managed_demo'):
    caps, bindings = load(HERE / 'capabilities.yaml'), load(HERE / 'bindings.yaml')
    compiled = compile_workflow(load(HERE / 'workflow.yaml'), caps, bindings)
    backend = MockVLA(mode)
    with ResourceManager(HERE, max_entries=4) as manager, RunStore(store_path) as store:
        catalog = ResourceCatalog(manager, [ResourceSpec.from_file(p) for p in (HERE / 'resources').rglob('resource.json')])
        contract = caps['capabilities']['open_door']
        target = ManagedTarget(backend, contract['input_schema'], contract['output_schema'],
                               ('reception_robot/arm',), ('policy', 'robot'))
        controller = ActionController(store, {TARGET: target}, resources=catalog)
        runtime = WorkflowRuntime(store, {'managed_action': ManagedActionAdapter(controller)})
        try:
            rid = runtime.start(compiled, {}, request_key=request_key)
            if mode != 'normal' and store.get(rid)['state'] in ('PENDING', 'RUNNING'):
                await backend.started.wait()
                result = await runtime.cancel(rid)
            else:
                result = await runtime.wait(rid)
            held = controller.authority.held()
            facts = [e['payload'] for e in store.events(rid, limit=1000) if e['kind'] == 'RESOURCES_PINNED']
            summary = {'execution_mode': 'mock', 'run_id': rid, 'state': result['state'],
                       'output': result['output'], 'held_devices': held, 'resource_facts': facts}
            if mode in ('unconfirmed-cancel', 'reconcile'):
                # Simulate the device later completing; the workflow remains stopped.
                backend.release.set()
                for call in store.calls(rid):
                    await controller.wait(call['invocation_id'])
                if mode == 'reconcile':
                    summary['reconciled_state'] = (await runtime.reconcile(rid))['state']
                    summary['held_after_reconcile'] = controller.authority.held()
            return summary
        finally:
            backend.release.set()
            await runtime.close()
            await controller.close()


def main():
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--store', required=True)
    parser.add_argument('--request-key', default='managed_demo')
    parser.add_argument('--mode', choices=['normal', 'confirmed-cancel', 'unconfirmed-cancel', 'reconcile'], default='normal')
    args = parser.parse_args()
    result = asyncio.run(run(args.store, args.mode, args.request_key))
    print(json.dumps(result, ensure_ascii=False, indent=2))


if __name__ == '__main__':
    main()
