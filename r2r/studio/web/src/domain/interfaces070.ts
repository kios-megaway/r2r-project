import { catalog } from './catalog'
import { identityLabel } from './identity'
import { references, resultChannels, stepReferences, type Scope } from './task070'
import type { Dict } from './types'

export interface InterfacePort070 {name:string; path:string; declared:boolean}
/** Only this scope's interface is inspected; nested implementations own their namespaces. */
export function scopeInterface070(task:Dict, scope:Scope) {
 const inputs=new Map<string,InterfacePort070>()
 const add=(path:string,declared=false)=>{
  if(!/^(request|context|event|input)(\.|$)/.test(path))return
  const existing=inputs.get(path)
  inputs.set(path,{name:path.replace(/^(request|context|event|input)\./,''),path,declared:declared||!!existing?.declared})
 }
 if(scope.kind==='service'){const spec=catalog.get(scope.value.primitive);for(const key of Object.keys(scope.value.request_schema?.properties||spec?.requestSchema?.properties||{}))add('request.'+key,true);if(!scope.value.request_schema&&!spec?.requestSchema)for(const hint of spec?.serviceRequestHints||[])add('request.'+hint.name,true)}
 if(scope.kind==='group')for(const key of Object.keys(scope.value.request_schema?.properties||{}))add('context.'+key,true)
 if(scope.kind==='group'&&!scope.value.context?.from&&!scope.value.context?.$ref)for(const key of Object.keys(scope.value.context||{}))add('context.'+key,true)
 for(const ref of [...(scope.value.steps||[]).flatMap((step:Dict)=>stepReferences(step)),...references(scope.value.result),...references(scope.kind==='arbitration'?scope.value.inputs:undefined)])add(ref.value)
 const mapping=scope.kind==='arbitration'?scope.value.inputs:scope.value.result
 const outputs:InterfacePort070[]=Object.keys(mapping||{}).map(name=>({name,path:name,declared:true}))
 for(const port of scope.value.result_channels||[])if(!outputs.some(p=>p.name===port.name))outputs.push({name:port.name,path:port.name,declared:true})
 if(scope.kind==='service'&&scope.value.primitive)for(const port of catalog.get(scope.value.primitive)?.resultChannels||[])if(!outputs.some(p=>p.name===port.name))outputs.push({name:port.name,path:port.name,declared:true})
 const candidates:{name:string;path:string;label:string}[]=(scope.value.steps||[]).flatMap((step:Dict)=>resultChannels(task,scope,step).map(channel=>({name:channel,path:`steps.${step.step_id}.result.${channel}`,label:identityLabel(step.name,step.step_id)+' · '+channel})))
 return {inputs:[...inputs.values()],outputs,candidates}
}
