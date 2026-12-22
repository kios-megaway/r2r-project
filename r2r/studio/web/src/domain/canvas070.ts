import { MarkerType, type Node } from '@vue-flow/core'
import { isIntent070, arbitrationSources070, at, diagram070, inherited, pathKey, references, scopes, sourcesFor, serviceEventSources070, scopeDependencies, label070, type Path, type Scope } from './task070'
import { catalog } from './catalog'
import type { Dict, Position } from './types'

/** Primitive services have a detail view too, without changing the runtime's step scopes. */
export function canvasScopes(task: Dict): Scope[] {
  const all = scopes(task), result = all.map(s=>s.kind==='arbitration'&&s.path.at(-2)!=='arbitrators'?{...s,label:'意图仲裁'}:s)
  for (const owner of all) for (const [id, value] of Object.entries(owner.value.services || {}) as [string,Dict][]) {
    if (value.primitive) result.push({key:`${owner.key}/service:${id}`, path:[...owner.path,'services',id], label:value.name||id, kind:'service', value, parent:owner.key})
  }
  return result
}
export function declarationPath(task: Dict, scope: Scope, field: string, id: string): Path {
  const owners=scopes(task).filter(s=>s.path.length<=scope.path.length && s.path.every((p,i)=>scope.path[i]===p) && s.value[field]?.[id])
  return [...(owners.at(-1)?.path||[]),field,id]
}

/** A preview uses the same dependencies as the editable graph, including parallel roots. */
export function miniature070(task: Dict, scope: Scope) {
  const graph=diagram070(task,scope,{},null,true)
  const nodes=graph.nodes.filter(n=>n.id!=='@arbitration')
  if (!nodes.length) return {nodes:[],edges:[],width:240,height:60}
  const xs=[...new Set(nodes.map(n=>n.position.x))].sort((a,b)=>a-b)
  const ys=[...new Set(nodes.map(n=>n.position.y))].sort((a,b)=>a-b)
  const mini=nodes.map(n=>({id:n.id,label:label070(n.data.step),x:12+xs.indexOf(n.position.x)*92,y:12+ys.indexOf(n.position.y)*36}))
  return {nodes:mini,edges:graph.edges.filter(e=>mini.some(n=>n.id===e.source)&&mini.some(n=>n.id===e.target)).map(e=>({id:e.id,source:mini.find(n=>n.id===e.source)!,target:mini.find(n=>n.id===e.target)!})),width:xs.length*92+12,height:ys.length*36+12}
}

/** Project declarations and real dependencies; never invent ordering between independent steps. */
export function canvas070(task: Dict, scope: Scope, positions: Record<string,Position>, selection: Path, showLabels=true) {
  const selected=at(task,selection), selectedId=pathKey(selection)===pathKey([...scope.path,'arbitration'])?'@arbitration':selection.at(-2)==='arbitrators'?'@arbiter:'+selection.at(-1):selection.at(-2)==='steps'?selected?.step_id:null
  const graph=diagram070(task,scope,positions,selectedId,true)
  const all=canvasScopes(task), services=inherited(task,scope,'services'), sources=sourcesFor(task,scope)
  const component=(id:string,kind:string,value:Dict,path:Path): Node=>({id,type:'component070',position:positions[`${scope.key}/${id}`]||{x:0,y:0},data:{kind,step:value,path,label:String(path.at(-1)),selected:pathKey(path)===pathKey(selection)}})
  function edge(source:string,target:string,kind:string,label:string,sourceHandle='out',targetHandle='in') {
    if(source===target)return
    const id=`${kind}:${source}:${target}`
    if(graph.edges.some(e=>e.id===id))return
    const colors:Dict={source:'#70d8c0',producer:'#70d8c0',subscription:'#70d8c0',service:'#8caeda',entry:'#9eb1c9',result:'#70d8c0',context:'#70d8c0'}
    graph.edges.push({id,source,target,sourceHandle,targetHandle,label,type:'smoothstep',markerEnd:MarkerType.ArrowClosed,style:{stroke:colors[kind]||'#9eb1c9',strokeWidth:1.6,...(kind==='service'?{strokeDasharray:'4 5'}:{})},data:{kind}})
  }
  for(const n of graph.nodes){
    const child=all.find(s=>pathKey(s.path)===pathKey(n.data.path))
    if(child){n.data.preview=miniature070(task,child);n.data.expandable=true}
  }
  const sourceId=(id:string)=>`@source:${id}`, serviceId=(id:string)=>`@service:${id}`
  const usedSources=new Set<string>(), usedServices=new Set<string>()
  function scan(value:unknown,target:string,owner=scope){
    if(Array.isArray(value)){value.forEach(v=>scan(v,target,owner));return}
    if(!value||typeof value!=='object')return
    const v=value as Dict, local=all.find(s=>s.value===v)||owner
    const visibleService=(id:string)=>services[id] && pathKey(declarationPath(task,local,'services',id))===pathKey(declarationPath(task,scope,'services',id))
    const visibleSource=(id:string)=>{const field=inherited(task,local,'data_sources')[id]?'data_sources':'event_sources';return sources[id] && pathKey(declarationPath(task,local,field,id))===pathKey(declarationPath(task,scope,inherited(task,scope,'data_sources')[id]?'data_sources':'event_sources',id))}
    if(v.service && visibleService(v.service)){usedServices.add(v.service);edge(serviceId(v.service),target,'service','调用服务')}
    const bindingKeys=['params','request','inputs','observe','interrupt','waits']
    for(const r of bindingKeys.flatMap(k=>references(v[k]))){
      const id=/^(?:sources|data_sources)\.([^.]+)(?:\.|$)/.exec(r.value)?.[1]
      if(id && visibleSource(id)){usedSources.add(id);edge(sourceId(id),target,'source','读取数据')}
    }
    if(v.repeat?.wait_for && visibleSource(v.repeat.wait_for)){usedSources.add(v.repeat.wait_for);edge(sourceId(v.repeat.wait_for),target,'subscription','等待新事件')}
    // Only semantic subscriptions, never arbitrary strings in params.
    const arbiter=all.find(s=>s.kind==='arbitration'&&s.value===v)
    for(const id of arbiter?arbitrationSources070(task,arbiter):Array.isArray(v.event_sources)?v.event_sources:[])if(visibleSource(id)){usedSources.add(id);edge(sourceId(id),target,'subscription','事件订阅')}
    for(const child of v.steps||[])scan(child,target,local)
    if(v.arbitration)scan(v.arbitration,target,local)
  }
  for(const n of graph.nodes)scan(n.data.step,n.id)
  if(scope.value.arbitration)scan(scope.value.arbitration,'@arbitration')
  if(scope.kind==='arbitration'&&scope.value.service)scan({service:scope.value.service},'@implementation')
  for(const ref of references(scope.value.result||scope.value.inputs)){
    const id=/^(?:sources|data_sources)\.([^.]+)(?:\.|$)/.exec(ref.value)?.[1]
    if(id && sources[id])usedSources.add(id)
  }
  const triggers=scope.kind==='service'?serviceEventSources070(scope.value.on_event,sources):[]
  const eventInputs=scope.kind==='arbitration'?arbitrationSources070(task,scope):triggers
  for(const id of eventInputs)if(sources[id]){usedSources.add(id);edge(sourceId(id),'@entry','subscription',scope.kind==='service'?'映射为服务请求':'仲裁事件')}
  // Sources visible in this graph include declared producers even when the consumer is nested.
  if(scope.kind==='task')for(const id of Object.keys(sources))if(sources[id].producer?.service)usedSources.add(id)
  let previous=-1
  while(previous!==usedSources.size+usedServices.size){
    previous=usedSources.size+usedServices.size
    for(const id of usedSources){const p=sources[id]?.producer?.service;const field=inherited(task,scope,'data_sources')[id]?'data_sources':'event_sources';const local=pathKey(declarationPath(task,scope,field,id).slice(0,-2))===pathKey(scope.path);if(p && services[p] && (scope.kind==='task'||local)){usedServices.add(p);edge(serviceId(p),sourceId(id),'producer','发布结果')}}
    for(const id of usedServices)for(const input of serviceEventSources070(services[id]?.on_event,sources))if(sources[input]){usedSources.add(input);edge(sourceId(input),serviceId(id),'subscription','事件触发')}
  }
  // Local services are independent reusable definitions and may legitimately have no caller yet.
  for(const id of Object.keys(scope.value.services||{}))usedServices.add(id)
  for(const id of usedSources){
    const field=inherited(task,scope,'data_sources')[id]?'data_sources':'event_sources'
    graph.nodes.push(component(sourceId(id),'source',sources[id],declarationPath(task,scope,field,id)))
  }
  for(const id of usedServices){
    const path=declarationPath(task,scope,'services',id), child=all.find(s=>pathKey(s.path)===pathKey(path))
    const node=component(serviceId(id),'service',services[id],path)
    node.data.expandable=true
    if(child)node.data.preview=miniature070(task,child)
    graph.nodes.push(node)
  }
  // An external request/event or scope activation is a real execution entry, not a synthetic dependency.
  const entryId='@entry'
  const entryLabel=scope.kind==='service'?'服务请求':scope.kind==='arbitration'?'仲裁事件':scope.kind==='group'?'子流程激活':'任务启动'
  if((scope.kind==='service' && scope.value.primitive)||scope.kind==='arbitration'){
    graph.nodes.push(component('@implementation','implementation',scope.value,scope.path))
    const impl=graph.nodes.at(-1)!
    impl.data.label=scope.value.primitive||scope.value.service
    impl.data.method=scope.kind==='arbitration'?'arbitrate(event, context)':'serve(request, context)'
    impl.data.channels=catalog.get(scope.value.primitive)?.resultChannels?.map(p=>p.name)||[]
    if(scope.kind==='service')edge(entryId,impl.id,'entry','serve(request, context)')
    else {
      edge(entryId,impl.id,'context','event / context')
      if(Object.keys(scope.value.inputs||{}).length)edge('@result',impl.id,'context','context.inputs')
      for(const step of scope.value.steps||[])if(!(scope.value.steps||[]).some((other:Dict)=>scopeDependencies(task,scope,other).includes(step.step_id))&&!references(scope.value.inputs).some(r=>r.value.startsWith(`steps.${step.step_id}.`)))edge(step.step_id,impl.id,'dependency','准备完成')
    }
  }
  for(const s of scope.value.steps||[])if(!isIntent070(s) && scopeDependencies(task,scope,s).length===0)edge(entryId,s.step_id,'entry',entryLabel)
  // Event/context are invocation inputs, not execution edges. Individual
  // bindings are presented on the consuming step; do not recurse into children.
  if(graph.edges.some(e=>e.source===entryId||e.target===entryId)){
    const n=component(entryId,'entry',{},scope.path);n.data.label=entryLabel;graph.nodes.push(n)
  }
  const results=scope.value.result||scope.value.inputs
  if(results && Object.keys(results).length){
    const n=component('@result','result',results,scope.path);n.data.label=scope.kind==='arbitration'?'仲裁输入':'命名输出';graph.nodes.push(n)
    for(const [channel,value] of Object.entries(results))for(const ref of references(value)){
      const step=/^steps\.([^.]+)\./.exec(ref.value)?.[1],source=/^(?:sources|data_sources)\.([^.]+)(?:\.|$)/.exec(ref.value)?.[1]
      if(step && graph.nodes.some(n=>n.id===step))edge(step,n.id,'result',channel)
      else if(source && usedSources.has(source))edge(sourceId(source),n.id,'result',channel)
      else if(/^(request|event|context)(\.|$)/.test(ref.value) && graph.nodes.some(n=>n.id===entryId))edge(entryId,n.id,'result',channel)
    }
    // Empty/constant-only result mappings don't need a floating diagram block.
    if(!graph.edges.some(e=>e.target===n.id||e.source===n.id))graph.nodes.splice(graph.nodes.indexOf(n),1)
  }
  for(const n of graph.nodes)if(n.data.step.service)n.data.servicePath=declarationPath(task,scope,'services',n.data.step.service)
  for(const n of graph.nodes)if(n.type==='step070' && n.id!=='@arbitration'){
    n.data.unbound=!!isIntent070(n.data.step) && !scope.value.arbitration && !scope.value.arbitrators?.[n.data.step.arbiter]
  }
  // Place data production above arbitration; standalone service definitions use a separate shelf.
  if(scope.value.arbitration){
    const groups=graph.nodes.filter(n=>n.type==='step070'&&n.id!=='@arbitration')
    const arbiter=graph.nodes.find(n=>n.id==='@arbitration')!
    arbiter.position=positions[`${scope.key}/@arbitration`]||{x:Math.max(330,(groups.length-1)*160),y:210}
    groups.forEach((n,i)=>{n.position=positions[`${scope.key}/${n.id}`]||{x:i*320,y:510}})
    const src=graph.nodes.filter(n=>n.data.kind==='source'),producing=graph.nodes.filter(n=>n.data.kind==='service'&&graph.edges.some(e=>e.source===n.id&&e.data?.kind==='producer'))
    const pipeline:Node[]=[]
    for(const producer of producing){const input=src.find(n=>graph.edges.some(e=>e.source===n.id&&e.target===producer.id));if(input&&!pipeline.includes(input))pipeline.push(input);pipeline.push(producer);for(const n of src.filter(n=>graph.edges.some(e=>e.source===producer.id&&e.target===n.id)))if(!pipeline.includes(n))pipeline.push(n)}
    src.filter(n=>!pipeline.includes(n)).forEach(n=>pipeline.push(n))
    pipeline.forEach((n,i)=>{n.position=positions[`${scope.key}/${n.id}`]||{x:i*320,y:0}})
  }else{
    const operational=graph.nodes.filter(n=>n.type==='step070'||n.data.kind==='implementation')
    const offset=graph.nodes.some(n=>n.data.kind==='entry')?300:0
    operational.forEach(n=>{if(!positions[`${scope.key}/${n.id}`])n.position={x:n.position.x+offset,y:n.position.y+180}})
    graph.nodes.filter(n=>n.data.kind==='source').forEach((n,i)=>{if(!positions[`${scope.key}/${n.id}`])n.position={x:i*320,y:0}})
    const serviceTop=Math.max(240,...operational.map(n=>n.position.y))+300
    graph.nodes.filter(n=>n.data.kind==='service').forEach((n,i)=>{if(!positions[`${scope.key}/${n.id}`])n.position={x:i*320,y:serviceTop}})
    const entry=graph.nodes.find(n=>n.id===entryId);if(entry&&!positions[`${scope.key}/${entryId}`])entry.position={x:0,y:270}
    const result=graph.nodes.find(n=>n.id==='@result');if(result&&!positions[`${scope.key}/@result`])result.position={x:Math.max(0,...operational.map(n=>n.position.x))+340,y:270}
    const implementation=graph.nodes.find(n=>n.id==='@implementation')
    if(scope.kind==='arbitration'&&implementation&&!positions[`${scope.key}/@implementation`])implementation.position={x:result?result.position.x+320:Math.max(0,...operational.filter(n=>n!==implementation).map(n=>n.position.x))+340,y:270}
  }
  const pendingNodes=graph.nodes.filter(n=>n.data.unbound)
  const pendingIds=new Set(pendingNodes.map(n=>n.id))
  graph.nodes=graph.nodes.filter(n=>!pendingIds.has(n.id))
  graph.edges=graph.edges.filter(e=>!pendingIds.has(e.source)&&!pendingIds.has(e.target))
  for(const n of [...graph.nodes])if(n.data.kind!=='service' && !graph.edges.some(e=>e.source===n.id||e.target===n.id)){
    graph.nodes.splice(graph.nodes.indexOf(n),1)
    if(n.data.kind!=='source' && n.id!=='@entry')pendingNodes.push(n)
  }
  const serviceShelf: Node[] = []
  if(scope.value.arbitration){
    for(const n of graph.nodes)if(n.data.kind==='service' && !graph.edges.some(e=>e.source===n.id && e.data?.kind==='producer'))serviceShelf.push(n)
    for(const n of graph.nodes)n.data.serviceBindings=[...new Set(graph.edges.filter(e=>e.target===n.id&&e.data?.kind==='service').map(e=>e.source.replace('@service:','')))]
    const hidden=new Set(serviceShelf.map(n=>n.id))
    graph.nodes=graph.nodes.filter(n=>!hidden.has(n.id))
    graph.edges=graph.edges.filter(e=>!hidden.has(e.source)&&!hidden.has(e.target))
  }
  for(const n of [...graph.nodes])if(n.data.kind!=='service' && !graph.edges.some(e=>e.source===n.id||e.target===n.id)){graph.nodes.splice(graph.nodes.indexOf(n),1);if(n.data.kind!=='source'&&n.id!=='@entry')pendingNodes.push(n)}
  for(const e of graph.edges){
    if(e.target==='@arbitration' && e.source.startsWith('@source:')){e.sourceHandle='data-out';e.targetHandle='event-in'}
    if(e.data?.kind==='intent'){e.targetHandle='intent-in';e.style={stroke:'#bfa1ec',strokeWidth:2}}
    // Labels are optional; edges always remain so the graph cannot appear disconnected.
    if(!showLabels)e.label=undefined
    e.labelBgStyle={fill:'#182530',fillOpacity:.96};e.labelStyle={fill:'#d7e5ed',fontSize:11};e.labelBgPadding=[5,3]
  }
  return {...graph,serviceShelf,pendingNodes}
}
