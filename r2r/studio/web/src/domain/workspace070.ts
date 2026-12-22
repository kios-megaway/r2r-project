import { MarkerType, type Node } from '@vue-flow/core'
import { canvas070, canvasScopes, declarationPath } from './canvas070'
import { referenceField070, isIntent070, arbitrationSources070, eventTriggerLabel070, serviceEventSources070, sourcesFor, inherited, label070, pathKey, references, scopes, stepReferences, type Path, type Scope } from './task070'
import { identityLabel } from './identity'
import type { Dict, Position } from './types'

/** Execution and resource topology are different projections of the same YAML. */
export function process070(task: Dict, scope: Scope, positions: Record<string, Position>, selection: Path, showLabels = true) {
  const raw = canvas070(task, scope, positions, selection, showLabels)
  let nodes = [...raw.nodes,...raw.pendingNodes.filter(n=>n.type==='step070'&&!n.data.unbound)].filter(n => !['source', 'service'].includes(n.data.kind))
  // The arbiter's decision and event subscriptions are edited as a contract.
  // Its optional preparation graph contains only the finite preparation steps.
  if (scope.kind === 'arbitration') nodes = nodes.filter(n => n.id !== '@implementation')
  let ids = new Set(nodes.map(n => n.id))
  let edges = raw.edges.filter(e => ids.has(e.source) && ids.has(e.target) && !(e.data?.kind==='entry' && e.target!=='@implementation'))
  const addEntry = () => {
    if (ids.has('@entry')) return
    nodes.push({id: '@entry', type: 'component070', position: positions[`${scope.key}/@entry`] || {x: 0, y: 80}, data: {kind: 'entry', label: scope.kind === 'service' ? '服务请求' : scope.kind === 'arbitration' ? '本次事件' : scope.kind === 'group' ? '流程输入' : '任务输入', step: {}, path: scope.path}})
    ids.add('@entry')
  }
  // Show only authored data bindings from the scope input, never inferred start wires.
  for (const n of nodes.filter(n => n.type === 'step070' && n.id !== '@arbitration' && !isIntent070(n.data.step))) {
    for(const ref of stepReferences(n.data.step).filter(r=>/^(context|event|request|input)(\.|$)/.test(r.value))) {
      addEntry()
      edges.push({id:`input:${n.id}:${ref.path.join('.')}`,source:'@entry',target:n.id,sourceHandle:'reference:'+ref.value,targetHandle:'input:'+referenceField070(ref).join('.'),label:showLabels?bindingLabel070({from:ref.value}):undefined,type:'smoothstep',markerEnd:MarkerType.ArrowClosed,style:{stroke:'#70d8c0'},data:{kind:'reference'}})
    }
  }
  for (const n of nodes) {
    n.data = {...n.data, compact: !!(scope.value.arbitration||scope.value.arbitrators)}
    if(n.id==='@entry')n.data.label=scope.kind==='service'?'服务请求':scope.kind==='arbitration'?'本次事件':scope.kind==='group'?'流程输入':'任务输入'
    if(n.id==='@entry')n.data.availableInputs=[...new Set((scope.value.steps||[]).flatMap((step:Dict)=>stepReferences(step)).filter((ref:{value:string})=>/^(context|event|request|input)(\.|$)/.test(ref.value)).map((ref:{value:string})=>bindingLabel070({from:ref.value})))]
    if(n.id==='@entry')n.data.inputPaths=[...new Set((scope.value.steps||[]).flatMap((step:Dict)=>stepReferences(step)).map((ref:{value:string})=>ref.value).filter((path:string)=>/^(context|event|request|input)(\.|$)/.test(path)))]
    if(n.type==='step070')n.data.inputBindings=stepReferences(n.data.step).map(ref=>({name:referenceField070(ref).join('.'),source:bindingLabel070({from:ref.value})}))
    if (n.data.kind === 'arbitration') n.data.triggerCount = n.data.sources?.length || 0
    // Definitions live in the service view; a call retains a direct navigation.
    if (n.data.step.service) n.data.servicePath = declarationPath(task, scope, 'services', n.data.step.service)
  }
  if (scope.value.arbitration || scope.value.arbitrators) {
    const groups = nodes.filter(n => n.data.kind !== 'arbitration' && n.type === 'step070')
    const columns = Math.max(1, groups.length)
    const arbiters = nodes.filter(n => n.data.kind === 'arbitration')
    arbiters.forEach((arbiter,i)=>{arbiter.position=positions[`${scope.key}/${arbiter.id}`]||{x:arbiters.length===1?(columns-1)*135:i*320,y:15}})
    groups.forEach((n, i) => {n.position = positions[`${scope.key}/${n.id}`] || {x: i * 270, y: 260}})
  }
  // Standalone mappings from a resource are shown in the contract, not as
  // disconnected output blocks. No invented dependency is added to keep them.
  nodes = nodes.filter(n => n.type==='step070'||edges.some(e => e.source === n.id || e.target === n.id))
  ids = new Set(nodes.map(n => n.id))
  edges = edges.filter(e => ids.has(e.source) && ids.has(e.target))
  return {nodes, edges, pendingNodes: raw.pendingNodes.filter(n=>n.data.unbound)}
}

/** Visibility filters only the projection; dependency and root discovery stay intact. */
export function flowVisibility070<T extends {nodes: Node[]; edges: any[]}>(graph:T, showData=true, showControl=true):T {
  const control = new Set(['intent','entry','boundary','dependency'])
  return {...graph, nodes:graph.nodes.map(n=>({...n,data:{...n.data,showData,showControl}})), edges:graph.edges.filter(e=>(e.data?.flow==='control'||control.has(e.data?.kind))?showControl:showData)}
}

export interface Usage070 {label: string; path: Path; role: string}
export interface Resource070 {id: string; kind: 'service' | 'source'; path: Path; owner: Scope; value: Dict; uses: Usage070[]; producer?: Usage070; trigger?: string}

/** Declaration identity includes the scope, so local names may safely shadow. */
export function resources070(task: Dict): Resource070[] {
  const all = canvasScopes(task), result: Resource070[] = []
  for (const owner of all) {
    for (const [id, value] of Object.entries(owner.value.services || {}) as [string, Dict][])
      result.push({id, kind: 'service', path: [...owner.path, 'services', id], owner, value, uses: [], trigger:eventTriggerLabel070(value.on_event?.trigger)||serviceEventSources070(value.on_event,sourcesFor(task,owner)).join('、')})
    for (const field of ['event_sources', 'data_sources']) {
      if (Array.isArray(owner.value[field])) continue
      for (const [id, value] of Object.entries(owner.value[field] || {}) as [string, Dict][])
        result.push({id, kind: 'source', path: [...owner.path, field, id], owner, value, uses: []})
    }
  }
  const resolve = (owner: Scope, kind: Resource070['kind'], id: string) => {
    const field = kind === 'service' ? 'services' : inherited(task, owner, 'data_sources')[id] ? 'data_sources' : 'event_sources'
    const path = declarationPath(task, owner, field, id)
    return result.find(r => r.kind === kind && pathKey(r.path) === pathKey(path))
  }
  const use = (owner: Scope, kind: Resource070['kind'], id: string, path: Path, label: string, role: string) => {
    const resource = resolve(owner, kind, id)
    if (resource && !resource.uses.some(u => pathKey(u.path) === pathKey(path) && u.role === role)) resource.uses.push({path, label, role})
  }
  const bindings = (owner: Scope, value: unknown, path: Path, label: string) => {
    for (const ref of references(value)) {
      const id = /^(?:sources|data_sources)\.([^.]+)(?:\.|$)/.exec(ref.value)?.[1]
      if (id) use(owner, 'source', id, path, label, '读取')
    }
  }
  for (const owner of all) {
    for (const [i, step] of (owner.value.steps || []).entries()) {
      const path = [...owner.path, 'steps', i], bindingOwner = all.find(s => pathKey(s.path) === pathKey(path)) || owner, label = `${owner.label} / ${label070(step)}`
      if (step.service) use(owner, 'service', step.service, path, label, '调用')
      // Child scopes own their bindings. Do not lift their events to the parent.
      for (const key of ['params', 'request', 'observe', 'interrupt', 'waits']) bindings(bindingOwner, step[key], path, label)
      if (step.repeat?.wait_for) use(bindingOwner, 'source', step.repeat.wait_for, path, label, '循环等待')
    }
    for (const [id, service] of Object.entries(owner.value.services || {}) as [string, Dict][])
      if (service.primitive) bindings(owner, service.params, [...owner.path, 'services', id], `${id} / 初始化参数`)
    bindings(owner, owner.value.inputs, owner.path, `${owner.label} / 判断输入`)
    bindings(owner, owner.value.result, owner.path, `${owner.label} / 返回值`)
    bindings(owner, owner.value.params, owner.path, owner.label)
    if (owner.kind === 'arbitration') {
      for (const id of arbitrationSources070(task,owner)) use(owner, 'source', id, owner.path, `${owner.label} / 触发输入`, '触发判断')
      if (owner.value.service) use(owner, 'service', owner.value.service, owner.path, owner.label, '判断')
    }
    if (owner.kind === 'service' && owner.value.on_event) {
      for(const trigger of serviceEventSources070(owner.value.on_event, sourcesFor(task, owner))) use(owner, 'source', trigger, owner.path, owner.label, '触发服务')
      bindings(owner, owner.value.on_event.request, owner.path, `${owner.label} / 事件请求`)
    }
  }
  for (const resource of result.filter(r => r.kind === 'source')) {
    const producer = resource.value.producer?.service
    if (producer) {
      const service = resolve(resource.owner, 'service', producer)
      if (service) resource.producer = {path: service.path, label: identityLabel(service.value.name,producer), role: '生产服务'}
      use(resource.owner, 'service', producer, resource.path, resource.id, '发布数据')
    }
  }
  for(const service of result.filter(r=>r.kind==='service'&&r.value.publish?.source)) {
    const owner=all.find(s=>pathKey(s.path)===pathKey(service.path))||service.owner
    const source=resolve(owner,'source',service.value.publish.source)
    if(source)source.producer={path:service.path,label:identityLabel(service.value.name,service.id),role:'结果发布服务'}
    use(owner,'source',service.value.publish.source,service.path,service.id,'发布结果')
    if(source)use(source.owner,'service',service.id,source.path,source.id,'发布数据')
  }
  return result
}

export function arbitrationRoutes070(task: Dict, scope: Scope): {step: Dict; path: Path; label: string}[] {
  const owner = canvasScopes(task).find(s => s.key === scope.parent)
  const name=scope.path.at(-2)==='arbitrators'?scope.path.at(-1):undefined
  return (owner?.value.steps || []).flatMap((step: Dict, i: number) => isIntent070(step) && (name===undefined||step.arbiter===name) ? [{step, path: [...owner!.path, 'steps', i] as Path, label: label070(step)}] : [])
}

export function bindingLabel070(value: unknown): string {
  const refs = references(value)
  if (!refs.length) return '固定值'
  return refs.map(ref => {
    const source = /^data_sources\.([^.]+)(?:\.(.+))?$/.exec(ref.value)
    if(source)return `数据通道 ${source[1]}${source[2]?' / '+source[2]:''}`
    const match = /^(steps|sources)\.([^.]+)\.(?:result|data)(?:\.(.+))?$/.exec(ref.value)
    if (match) return `${match[1] === 'steps' ? '步骤' : '数据通道'} ${match[2]}${match[3] ? ' / ' + match[3] : ''}`
    return ref.value.replace(/^context\.intent\.slots(?=\.|$)/, '当前意图参数').replace(/^context\.turn_id$/, '当前轮次编号').replace(/^context\.resume$/, '恢复信息').replace(/^event\.data\.?/, '本次事件 / ').replace(/^request\.?/, '服务请求 / ').replace(/^input\.?/, '任务初始输入 / ')
  }).join('、')
}
