"""Managed VLA simulation. No hardware commands are issued by this example."""
import asyncio
from workflow import receipt


class ReceptionVLA:
    def __init__(self, options):
        self.delay_s = options.get('delay_s', .2)
        self.cancel_stops = options.get('cancel_stops', True)
        self.results = {}

    async def execute(self, context, inputs):
        context.verify_authority()
        policy = context.resource('policy')
        robot = context.resource('robot')
        # Replace this await with a device action identified by context.invocation_id.
        # Every actual device command must verify current authority at its entrance.
        await asyncio.sleep(self.delay_s)
        context.verify_authority()
        result = receipt(context.invocation_id, 'COMPLETED', stopped=True,
                         output={'done': True, 'policy': policy['skill'], 'robot': robot['robot']})
        self.results[context.invocation_id] = result
        return result

    async def query(self, invocation_id):
        # Real implementations query the controller/driver, including after restart.
        return self.results.get(invocation_id, receipt(invocation_id, 'UNKNOWN'))

    async def cancel(self, invocation_id):
        old = self.results.get(invocation_id)
        if old:
            return old
        if not self.cancel_stops:
            return receipt(invocation_id, 'UNKNOWN')
        # Simulation: no physical device is moving. Real implementations must first
        # receive a stopped acknowledgement from their controller/driver.
        result = receipt(invocation_id, 'CANCELLED', stopped=True)
        self.results[invocation_id] = result
        return result


def create(options):
    return ReceptionVLA(options)
