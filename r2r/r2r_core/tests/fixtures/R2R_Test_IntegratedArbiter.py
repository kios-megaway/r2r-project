"""User-defined detection method in the same primitive as model arbitration."""
import r2r


@r2r.primitive(name='R2R.Test.IntegratedArbiter',version='1.0.0',author='tests',spec={
    'summary':'Image monitor and model arbitration in one owner',
    'args':[{'name':'model','type':'object'}],
    'inputs':[],'outputs':[],'waits':[],'emits':[]})
class UserPrimitive(r2r.Arbitrator):
    def monitor(self,sample,context):
        if context.cancelled():return None
        return r2r.Detection('visitor',sample.message.data.endswith(b'visitor'),{'count':1})
