import { MarkerType, type Edge, type Node } from '@vue-flow/core'
import { identityLabel } from './identity'
import { catalog, title } from './catalog'
import { deps, editDocument, type Parsed } from './document'
import type { Arg, Dict, Issue, Position } from './types'

export type Path = (string | number)[]
export interface Scope { key: string; path: Path; label: string; kind: 'task'|'group'|'service'|'arbitration'; value: Dict; parent?: string }
export interface Reference { path: Path; value: string; expression?: boolean }
export function referencePath070(value: unknown): string | undefined {
  if (typeof value === 'string') return /^\$\{([^{}\s]+)\}$/.exec(value)?.[1]
  if (value && typeof value === 'object') return (value as Dict).from || (value as Dict).$ref
}
export const referenceValue070 = (ref: Reference, path: string): string => ref.expression ? '${'+path+'}' : path
export const referenceField070 = (ref: Reference): Path => ref.expression ? ref.path : ref.path.slice(0,-1)

export const at = (value: any, path: Path): any => path.reduce((v, k) => v?.[k], value)
export const pathKey = (path: Path) => JSON.stringify(path)
const isObject = (v: any): v is Dict => !!v && typeof v === 'object' && !Array.isArray(v)
export const is070 = (task?: Dict): boolean => !!task && !task.operations && !(task.steps || []).some((s: Dict) => s.foreach || s.action === 'R2R.Core.OperationPipeline') && (!!task.services || !!task.arbitration || !!task.arbitrators || !!task.data_sources || !!task.event_sources || (task.steps || []).some((s: Dict) => s.service || s.steps || s.depends_on || s.branches || references(s).length))

/** Preserve legacy arbitration barriers as explicit completion/skip dependencies. */
export function migrateTaskGraph070(task: Dict): Dict {
  if (![1,2].includes(task.graph_version === undefined ? 1 : task.graph_version)) throw new Error('graph_version 仅支持 1 或 2')
  const result: Dict = structuredClone(task)
  if (result.graph_version === 2) return result
  const arbitrated = (node: Dict): boolean => !!node.arbitration || !!node.arbitrators || !!node.on_intent || (node.steps || []).some(arbitrated)
  function walk(scope: Dict) {
    const preceding: string[] = []; let barrier = ''
    for (const step of scope.steps || []) {
      if (!step || typeof step.step_id !== 'string' || !/^[A-Za-z0-9_-]{1,80}$/.test(step.step_id)) throw new Error('迁移需要有效的步骤 ID')
      if (isIntent070(step)) { walk(step); continue }
      const dependency = step.steps ? [...preceding] : barrier ? [barrier + '.__settled__'] : []
      if (dependency.length) step.depends_on = step.depends_on === undefined ? dependency : {and:[step.depends_on,dependency]}
      preceding.push(step.step_id + '.__settled__')
      if (step.steps) { barrier = step.step_id; walk(step) }
    }
  }
  if (arbitrated(result)) walk(result)
  result.graph_version = 2
  return result
}
export function migrateGraph070(parsed: Parsed, index: number): string {
  const task = parsed.tasks[index]!, next = migrateTaskGraph070(task)
  return editDocument(parsed, doc => {
    const base = parsed.paths[index]!
    doc.setIn([...base, 'graph_version'], 2)
    function walk(before: Dict, after: Dict, path: Path) {
      for (const [i, step] of (before.steps || []).entries()) {
        const replacement = after.steps[i]
        if (JSON.stringify(step.depends_on) !== JSON.stringify(replacement.depends_on))
          doc.setIn([...base, ...path, 'steps', i, 'depends_on'], replacement.depends_on)
        if (step.steps) walk(step, replacement, [...path, 'steps', i])
      }
    }
    walk(task,next,[])
  })
}
export function scopes(task: Dict): Scope[] {
  const result: Scope[] = []
  function walk(value: Dict, path: Path, key: string, label: string, kind: Scope['kind'], parent?: string) {
    result.push({key, path, label, kind, value, parent})
    for (const [id, service] of Object.entries(value.services || {})) if (isObject(service) && Array.isArray(service.steps))
      walk(service, [...path, 'services', id], `${key}/service:${id}`, service.name || id, 'service', key)
    if (isObject(value.arbitration)) walk(value.arbitration, [...path, 'arbitration'], `${key}/arbitration`, '仲裁准备', 'arbitration', key)
    for (const [id,binding] of Object.entries(value.arbitrators || {})) if(isObject(binding)) walk(binding,[...path,'arbitrators',id],`${key}/arbiter:${id}`,binding.name||id,'arbitration',key)
    for (const [i, step] of (value.steps || []).entries()) if (isObject(step) && Array.isArray(step.steps))
      walk(step, [...path, 'steps', i], `${key}/step:${step.step_id}`, step.name || step.step_id, 'group', key)
  }
  walk(task, [], 'task', task.name || task.id, 'task')
  return result
}
export function inherited(task: Dict, scope: Scope, field: string): Dict {
  const ancestors = scopes(task).filter(s => s.path.length <= scope.path.length && s.path.every((p, i) => p === scope.path[i]))
  return Object.assign({}, ...ancestors.map(s => isObject(s.value[field]) ? s.value[field] : {}))
}
export function sourcesFor(task: Dict, scope: Scope): Dict { return {...inherited(task, scope, 'event_sources'), ...inherited(task, scope, 'data_sources')} }
export const isIntent070 = (step: Dict): boolean => !!step.on_intent || !!step.arbiter
export function intentNames070(step: Dict): string[] {
  return Array.isArray(step.on_intent) ? step.on_intent : isIntent070(step) ? [step.step_id] : []
}
export function arbitrationSources070(task: Dict, scope: Scope): string[] {
  const all = scopes(task)
  const owner = scope.kind === 'arbitration' ? all.find(s => s.key === scope.parent) : scope
  const binding = scope.kind === 'arbitration' ? scope.value : owner?.value.arbitration
  if (!binding) return []
  const target = scope.path.at(-2)==='arbitrators' ? 'arbitrators.'+scope.path.at(-1) : 'arbitration'
  const declared=Object.entries(task.data_sources||{}).filter(([,value]:[string,any])=>value.external && value.external!=='output' && (value.target===target||value.target==='arbitration')).map(([name])=>name)
  if (declared.length || Array.isArray(binding.event_sources)) return [...new Set([...(binding.event_sources||[]),...declared])]
  if (scope.path.at(-2)==='arbitrators') return []
  const primitive = binding.primitive || inherited(task, owner!, 'services')[binding.service]?.primitive || ''
  const modelBacked = isObject(binding.model) || isObject(binding.params?.model) || isObject(inherited(task, owner!, 'services')[binding.service]?.params?.model) || primitive.split('@')[0] === 'R2R.Core.ConversationalArbiter'
  if (owner?.path.length !== 0 || all.filter(s => s.kind === 'arbitration').length !== 1 || !modelBacked) return []
  return Object.entries(task.event_sources || {}).filter(([, source]) => (source as Dict).delivery === undefined || (source as Dict).delivery === 'event').map(([id]) => id)
}
export function addArbitrator070(parsed: Parsed, index: number, scope: Scope, id: string, binding: Dict): string {
  const task = parsed.tasks[index]!, current = at(task, scope.path)
  if (task.graph_version !== 2) throw new Error('平级仲裁器需要先迁移到图版本 2')
  if (!validId(id)) throw new Error('请输入有效的仲裁器 ID')
  if (!['task','group'].includes(scope.kind)) throw new Error('请在任务或子流程作用域添加仲裁器')
  if (current.arbitrators?.[id]) throw new Error('此作用域已有同名仲裁器')
  if (Object.keys(current.arbitrators || {}).length >= 16) throw new Error('每个作用域最多 16 个仲裁器')
  const original = id === 'main' ? 'main_1' : 'main'
  return editDocument(parsed, doc => {
    const base = [...parsed.paths[index]!, ...scope.path]
    if (current.arbitration) {
      const node = doc.getIn([...base,'arbitration'], true)
      doc.setIn([...base,'arbitrators',original], node)
      if (!Array.isArray(current.arbitration.event_sources))
        doc.setIn([...base,'arbitrators',original,'event_sources'], arbitrationSources070(task,scope))
      doc.deleteIn([...base,'arbitration'])
      for (const [i, step] of (current.steps || []).entries())
        if (isIntent070(step)) doc.setIn([...base,'steps',i,'arbiter'], original)
    }
    doc.setIn([...base,'arbitrators',id], binding)
  })
}
export function references(value: unknown, path: Path = []): Reference[] {
  if (typeof value === 'string') { const ref=referencePath070(value); return ref ? [{path,value:ref,expression:true}] : [] }
  if (Array.isArray(value)) return value.flatMap((v, i) => references(v, [...path, i]))
  if (!isObject(value)) return []
  if (typeof value.from === 'string') return [{path: [...path, 'from'], value: value.from}]
  if (typeof value.$ref === 'string') return [{path: [...path, '$ref'], value: value.$ref}]
  return Object.entries(value).flatMap(([k, v]) => references(v, [...path, k]))
}
export function eventTriggerSources070(rule: unknown): string[] {
  let nodes=0
  const visit=(value:unknown,depth:number):string[]=>{
    if(depth>8 || ++nodes>128)throw new Error('trigger 逻辑超过深度或大小限制')
    if(typeof value==='string' && value.length)return [value]
    if(!isObject(value) || Object.keys(value).length!==1 || !('and' in value || 'or' in value))throw new Error('trigger 应为数据源名称或 and/or 逻辑')
    const operands=value.and??value.or
    if(!Array.isArray(operands) || !operands.length)throw new Error('trigger 的 and/or 需要非空数组')
    return operands.flatMap(child=>visit(child,depth+1))
  }
  return [...new Set(visit(rule,0))]
}
export function serviceEventSources070(onEvent: Dict | undefined, sources: Dict): string[] {
  if (!isObject(onEvent) || 'source' in onEvent) return []
  if ('trigger' in onEvent) {
    try{return eventTriggerSources070(onEvent.trigger)}catch{return []}
  }
  const ids = new Set(references(onEvent.request).flatMap(ref => {
    const id = /^(?:sources|data_sources)\.([^.]+)(?:\.|$)/.exec(ref.value)?.[1]
    return id ? [id] : []
  }))
  if (ids.size !== 1) return []
  const [id] = ids
  const source = sources[id!]
  return source && ['event', 'signal', 'pubsub'].includes(source.kind ?? 'event') ? [id!] : []
}
export function eventTriggerLabel070(rule: unknown): string {
  if(typeof rule==='string')return rule
  if(!isObject(rule))return ''
  const operands=rule.and??rule.or
  return Array.isArray(operands)?'('+operands.map(eventTriggerLabel070).join(rule.and?' 且 ':' 或 ')+')':''
}
function renamedEventTrigger070(rule: unknown, old: string, next: string): unknown {
  if(typeof rule==='string')return rule===old?next:rule
  if(Array.isArray(rule))return rule.map(value=>renamedEventTrigger070(value,old,next))
  if(isObject(rule))return Object.fromEntries(Object.entries(rule).map(([key,value])=>[key,renamedEventTrigger070(value,old,next)]))
  return rule
}
export function stepReferences(step: Dict) {
  return [...(step.steps?['context']:[]),'params','request','inputs','waits','observe','interrupt'].flatMap(k => references(step[k], [k]))
}
export function dependencies(step: Dict): string[] {
  const refs = stepReferences(step).map(r => /^steps\.([^.]+)\./.exec(r.value)?.[1]).filter(Boolean) as string[]
  return [...new Set([...deps(step.params?.sources?.map((v:Dict)=>v.signal)).map(v=>v.split('.')[0]!), ...deps(step.depends_on).map(v=>v.split('.')[0]!), ...deps(step.waits?.start).map(v => v.split('.')[0]!), ...refs])]
}
/** Arbitration executes an ordinary child group as a barrier: earlier running
 * calls settle before entering it, and later siblings wait until it returns.
 * Composition/preparation graphs and finite DAG groups keep explicit deps. */
export function scopeDependencies(task: Dict, scope: Scope, step: Dict): string[] {
  const result = dependencies(step)
  if (task.graph_version===2 || !['task','group'].includes(scope.kind) || !scopes(task).some(s=>s.value.arbitration) || isIntent070(step)) return result
  const body: Dict[] = (scope.value.steps||[]).filter((s:Dict)=>!isIntent070(s))
  const i = body.indexOf(step), before = body.slice(0,i)
  if (step.steps) result.push(...before.map(s=>s.step_id))
  else {const barrier=[...before].reverse().find(s=>s.steps);if(barrier)result.push(barrier.step_id)}
  return [...new Set(result)]
}
export function resultChannels(task: Dict, scope: Scope, step: Dict): string[] {
  const service = inherited(task, scope, 'services')[step.service]
  const spec = catalog.get(step.action || service?.primitive)
  return [...new Set([...(step.result_channels || service?.result_channels || spec?.resultChannels || []).map((p:Dict) => p.name), ...Object.keys(service?.result || {}), ...Object.keys(step.result || {})])]
}
/** Formal request contracts take precedence over legacy source hints. */
export function schemaFields070(schema: Dict): Arg[] {
  return Object.entries(schema.properties || {}).map(([name, field]: [string, any]) => ({
    name, type: field.type || 'any', required: (schema.required || []).includes(name),
    ...(Object.hasOwn(field, 'default') ? {default: field.default} : {}),
    ...(Array.isArray(field.enum) ? {enum: field.enum} : {}), summary: field.description || field.title || '',
  }))
}
export function requestSchema070(task: Dict, scope: Scope, step: Dict): Dict | undefined {
  const service = inherited(task, scope, 'services')[step.service]
  return step.steps ? step.request_schema : service?.steps ? service.request_schema : catalog.get(step.action || service?.primitive)?.requestSchema
}

/** The runtime infers only unmapped compact service intents. Never materialize it on export. */
export function inferredRequestSchema070(task: Dict, scope: Scope, step: Dict): Dict | undefined {
  if (task.graph_version !== 2 || !isIntent070(step) || step.steps !== undefined || typeof step.service !== 'string' || Object.hasOwn(step,'slots') || Object.hasOwn(step,'request')) return
  const schema = requestSchema070(task,scope,step)
  return schema?.type === 'object' ? schema : undefined
}

export function arbiterModelOwner070(task: Dict, path: Path): { path: Path; value: Dict } {
  const binding = at(task,path)
  if (!isObject(binding)) throw new Error('仲裁绑定不存在')
  if (binding.service !== undefined) {
    const owner = scopes(task).filter(scope => scope.path.length <= path.length && scope.path.every((part,i)=>path[i]===part) && isObject(scope.value.services?.[binding.service])).sort((a,b)=>b.path.length-a.path.length)[0]
    if (!owner) throw new Error('仲裁服务不存在：'+binding.service)
    return {path:[...owner.path,'services',binding.service],value:owner.value.services[binding.service]}
  }
  return {path,value:binding}
}

export function setArbiterModel070(parsed: Parsed, index: number, path: Path, model: Dict): string {
  const task = parsed.tasks[index]!, binding = at(task,path), owner = arbiterModelOwner070(task,path)
  if (!isObject(model)) throw new Error('模型参数必须是对象')
  if (binding.model && (owner.value.params?.model || owner.value.params?.profile)) throw new Error('存在重复模型配置，请先保留一份')
  if (owner.value.params?.profile) throw new Error('请先移除兼容 profile，再配置 model')
  return editDocument(parsed,doc => {
    const base: Path = parsed.paths[index]!
    doc.setIn([...base,...owner.path,'params','model'],model)
    if (binding.model !== undefined) doc.deleteIn([...base,...path,'model'])
    if (!binding.primitive && !binding.service) doc.setIn([...base,...path,'primitive'],'R2R.Core.ConversationalArbiter')
  })
}

export function requestHints070(task: Dict, scope: Scope, step: Dict): Arg[] {
  if(step.steps)return step.request_schema?schemaFields070(step.request_schema):Object.keys(step.context||{}).map(name=>({name,summary:'子流程的命名输入；内部通过 context.'+name+' 读取'}))
  const service = inherited(task, scope, 'services')[step.service]
  const schema = requestSchema070(task, scope, step)
  if (schema) {
    const fields = schemaFields070(schema)
    return step.service !== undefined ? fields : [...(catalog.get(step.action)?.args || []), ...fields]
  }
  if (!service?.steps) {
    const spec = catalog.get(step.action || service?.primitive)
    const hints = spec?.serviceRequestHints || []
    return step.service !== undefined ? hints : [...(spec?.args || []), ...hints.filter(h=>!spec?.args.some(a=>a.name===h.name))]
  }
  const names = new Set<string>()
  // Child services/groups own their request namespace; inspect only this service's bindings.
  for (const value of [service.result, ...(service.steps || []).flatMap((s: Dict) => [s.request, s.params])])
    for (const ref of references(value)) {
      const name = /^request\.([^.]+)/.exec(ref.value)?.[1]
      if (name) names.add(name)
    }
  return [...names].map(name => ({name, summary: '组合服务内部读取的请求字段；展开内部步骤可查看用途'}))
}
export function bindResult070(parsed: Parsed, index: number, scope: Scope, source: string, channel: string, target: string, field: string): string {
  const task = parsed.tasks[index]!, steps: Dict[] = scope.value.steps || []
  const from = steps.find(s => s.step_id === source), to = steps.find(s => s.step_id === target)
  if (!from || !to || isIntent070(to) || (to.steps && task.graph_version!==2)) throw new Error('请将输出通道连接到同一画布内的步骤或步骤组')
  if (!resultChannels(task, scope, from).includes(channel)) throw new Error('此输出通道已不存在')
  if (!/^[A-Za-z_][A-Za-z0-9_]*$/.test(field) || ['__proto__','constructor','prototype'].includes(field)) throw new Error('请选择有效的目标输入字段')
  // Reuse the cycle and activation checks, but store only the data dependency.
  connect070(parsed, index, scope, source, target)
  const key = to.steps ? 'context' : to.service !== undefined ? 'request' : 'params'
  if (referencePath070(to[key])) throw new Error('目标使用整体引用，请先切换为逐字段输入')
  return patch070(parsed, index, [...scope.path, 'steps', steps.indexOf(to), key, field], '${steps.'+source+'.result.'+channel+'}')
}
/** Labels are scoped like paths; an identically named inner step never renames its parent. */
export function referenceLabels070(task: Dict,scope: Scope):Record<string,string> {
 const labels:Record<string,string>={}
 for(const step of scope.value.steps||[])labels['steps.'+step.step_id]=identityLabel(step.name||catalog.get(step.action)?.summary,step.step_id)
 for(const [id,source] of Object.entries(sourcesFor(task,scope)))labels['sources.'+id]=labels['data_sources.'+id]=identityLabel(source.name,id)
 for(const [id,service] of Object.entries(inherited(task,scope,'services')))labels[id]=identityLabel(service.name,id)
 return labels
}
/** Include declared nested properties in the same reference tree; whole objects remain selectable. */
export function schemaReferencePaths070(schema:Dict|undefined,prefix:string,depth=0):string[] {
 if(depth>16)return [prefix]
 return [prefix,...Object.entries(schema?.properties||{}).filter(([key])=>/^[A-Za-z_][A-Za-z0-9_]*$/.test(key)&&!['__proto__','constructor','prototype'].includes(key)).flatMap(([key,value])=>schemaReferencePaths070(value as Dict,prefix+'.'+key,depth+1))]
}
export function referenceOptions(task: Dict, scope: Scope, exclude?: string): string[] {
  const values = ['event.data', 'event.data.text', 'context.intent.slots', 'context.turn_id', 'context.resume', 'invocation.invocation_id', 'invocation.parent_id', 'invocation.batch_id']
  for(const name of Object.keys(scope.value.context||{}))values.push('context.'+name)
  if(scope.kind==='group')values.push(...schemaReferencePaths070(scope.value.request_schema,'context'))
  if (scope.kind === 'service') values.push(...schemaReferencePaths070(scope.value.request_schema||catalog.get(scope.value.primitive)?.requestSchema,'request'), ...[scope.value.result, ...(scope.value.steps||[]).flatMap((s:Dict)=>[s.request,s.params])].flatMap(value=>references(value).map(r=>r.value).filter(value=>value.startsWith('request.'))))
  for (const id of Object.keys(task.input || {})) values.push(`input.${id}`)
  for (const [id, source] of Object.entries(sourcesFor(task, scope))) {
    values.push(...schemaReferencePaths070(source.schema,`data_sources.${id}`))
  }
  for (const s of scope.value.steps || []) if (s.step_id !== exclude && !isIntent070(s)) {
    values.push(`steps.${s.step_id}.result`)
    for (const channel of resultChannels(task, scope, s)) values.push(`steps.${s.step_id}.result.${channel}`)
  }
  return [...new Set(values)]
}
export function patch070(parsed: Parsed, index: number, path: Path, value: unknown, remove = false): string {
  return editDocument(parsed, doc => {
    const absolute = [...parsed.paths[index]!, ...path]
    if (remove) doc.deleteIn(absolute)
    else doc.setIn(absolute, value)
  })
}
const validId = (id: string) => /^[A-Za-z_][A-Za-z0-9_-]{0,63}$/.test(id) && !['__proto__','constructor','prototype'].includes(id)

/** Rename only references owned by this graph, including its output mapping. Nested graphs have independent step namespaces. */
export function rename070(parsed: Parsed, index: number, scope: Scope, old: string, next: string): string {
  if (!validId(next)) throw new Error('ID 使用字母或下划线开头，后接字母、数字、下划线、连字符，最多 64 字符。')
  const steps: Dict[] = scope.value.steps || []
  if (steps.some(s => s.step_id === next && next !== old)) throw new Error('此作用域已有同名步骤')
  const pos = steps.findIndex(s => s.step_id === old)
  if (pos < 0) throw new Error('步骤已不存在')
  const prefix = `steps.${old}.`
  return editDocument(parsed, doc => {
    const base = [...parsed.paths[index]!, ...scope.path]
    doc.setIn([...base, 'steps', pos, 'step_id'], next)
    if (next !== old && isIntent070(steps[pos]!) && !Array.isArray(steps[pos]?.on_intent)) doc.setIn([...base, 'steps', pos, 'on_intent'], [old])
    function renameBindings(value: unknown, path: Path) {
      for (const ref of references(value)) if (ref.value.startsWith(prefix))
        doc.setIn([...base, ...path, ...ref.path], referenceValue070(ref, `steps.${next}.${ref.value.slice(prefix.length)}`))
    }
    for (const [i, step] of steps.entries()) {
      for (const key of [...(step.steps?['context']:[]),'params','request','inputs','observe','interrupt']) renameBindings(step[key], ['steps',i,key])
      if (step.depends_on !== undefined) doc.setIn([...base,'steps',i,'depends_on'], renameDeps(step.depends_on,old,next))
      if (Array.isArray(step.params?.sources)) for (const [j,source] of step.params.sources.entries()) if (typeof source.signal === 'string') doc.setIn([...base,'steps',i,'params','sources',j,'signal'],renameDeps(source.signal,old,next))
      if (step.params?.reset !== undefined) doc.setIn([...base,'steps',i,'params','reset'],renameDeps(step.params.reset,old,next))
      if (step.waits !== undefined) doc.setIn([...base,'steps',i,'waits'], renameDeps(step.waits,old,next))
    }
    for (const key of ['result','inputs','repeat']) renameBindings(scope.value[key], [key])
  })
}
function renameDeps(v: any, old: string, next: string): any {
  if (typeof v === 'string') return v === old || v.startsWith(old + '.') ? next + v.slice(old.length) : v
  if (Array.isArray(v)) return v.map(x => renameDeps(x,old,next))
  if (isObject(v)) return Object.fromEntries(Object.entries(v).map(([k,x]) => [k,renameDeps(x,old,next)]))
  return v
}
export function delete070(parsed: Parsed, index: number, scope: Scope, path: Path): string {
  const task = parsed.tasks[index]!, value = at(task,path)
  if (path.at(-2) === 'steps') {
    const id = value?.step_id
    for (const step of scope.value.steps || []) if (step !== value && dependencies(step).includes(id)) throw new Error(`请先移除 ${step.step_id} 对 ${id} 的引用`)
    for (const key of ['result','inputs','repeat']) if (references(scope.value[key]).some(r => r.value.startsWith(`steps.${id}.`))) throw new Error(`请先修改此作用域的 ${key} 引用`)
  } else if (path.at(-2) === 'arbitrators') {
    const owner = at(task,path.slice(0,-2)), id = path.at(-1)
    if(Object.values(task.data_sources||{}).some((source:any)=>source.target===`arbitrators.${id}`))throw new Error(`仲裁器 ${id} 仍有外部数据源绑定`)
    if ((owner.steps || []).some((step: Dict) => isIntent070(step) && step.arbiter === id))
      throw new Error(`仲裁器 ${id} 仍有意图子流程，请先重新分配归属`)
    if (Object.keys(owner.arbitrators).length === 1) return patch070(parsed,index,path.slice(0,-1),undefined,true)
  } else if (path.at(-2) === 'services') {
    // Conservative across descendants: shadowed names may still be in use. Never silently break a binding.
    const id = path.at(-1)
    const used = (v: any): boolean => isObject(v) ? v.service === id || Object.values(v).some(used) : Array.isArray(v) && v.some(used)
    if (used(task)) throw new Error(`服务 ${id} 仍被步骤、仲裁或数据源引用`)
  } else if (['data_sources','event_sources'].includes(String(path.at(-2)))) {
    const id = String(path.at(-1))
    const used = (v: any, key = ''): boolean => references(v).some(ref=>new RegExp('^(sources|data_sources)\\.'+id+'(\\.|$)').test(ref.value)) || (Array.isArray(v) ? v.some(x => typeof x === 'string' && key === 'event_sources' ? x === id : used(x,key)) : isObject(v) ? Object.entries(v).some(([k,x]) => used(x,k)) : typeof v === 'string' && ((['from','$ref'].includes(key) && v.startsWith(`sources.${id}.`)) || (['source','wait_for'].includes(key) && v === id)))
    const source=at(task,path)
    if(source.kind==='stream') {
      const variable=source.binding||id
      const bound=(v:any):boolean=>isObject(v)?Object.entries(v).some(([k,x])=>['inputs','outputs'].includes(k)&&isObject(x)&&Object.values(x).includes(variable)||bound(x)):Array.isArray(v)&&v.some(bound)
      if(bound(task))throw new Error(`数据源 ${id} 仍有端口连接`)
    }
    if (used(task)) throw new Error(`数据源 ${id} 仍有订阅、循环或输入绑定`)
  }
  return patch070(parsed,index,path,undefined,true)
}
export function connect070(parsed: Parsed, index: number, scope: Scope, source: string, target: string, sourceHandle?: string | null): string {
  if (source === target) throw new Error('循环请使用重复组，不能建立步骤自依赖')
  const steps: Dict[] = scope.value.steps || [], s = steps.find(x => x.step_id === source), t = steps.find(x => x.step_id === target)
  if (!s || !t) throw new Error('只连接同一作用域的步骤')
  if (isIntent070(s) || isIntent070(t)) throw new Error('意图由仲裁触发；在子流程内部设置执行依赖')
  if (deps(t.depends_on).includes(source) && !sourceHandle?.startsWith('branch:')) return parsed.text
  const reaches = (id: string, seen = new Set<string>()): boolean => {
    if (id === target) return true
    if (seen.has(id)) return false
    seen.add(id)
    return scopeDependencies(parsed.tasks[index]!,scope,steps.find(x => x.step_id === id) || {}).some(d => reaches(d,seen))
  }
  if (reaches(source)) throw new Error('此依赖将形成执行环')
  if (sourceHandle?.startsWith('branch:')) {
    const branch = sourceHandle.slice(7)
    if (!(branch in (s.branches?.cases || {}))) throw new Error('分支已不存在')
    if (t.waits?.start !== undefined) throw new Error('此步骤已有信号条件，请在属性中明确编辑 AND/OR')
    return patch070(parsed,index,[...scope.path,'steps',steps.indexOf(t),'waits','start'],`${source}.${branch}`)
  }
  if (t.depends_on !== undefined && typeof t.depends_on !== 'string' && !Array.isArray(t.depends_on)) throw new Error('已有组合依赖，请在属性中显式编辑')
  return patch070(parsed,index,[...scope.path,'steps',steps.indexOf(t),'depends_on'],[...deps(t.depends_on),source])
}

export function issues070(task: Dict): Issue[] {
  const out: Issue[] = [], all = scopes(task)
  if (![1,2].includes(task.graph_version === undefined ? 1 : task.graph_version)) out.push({severity:'error',message:'graph_version 仅支持 1 或 2',field:'graph_version'})
  for (const scope of all) {
    const add = (message: string, step?: string, severity: Issue['severity'] = 'error') => out.push({severity, message: `${scope.label}：${message}`, step, field: scope.key})
    const steps: Dict[] = scope.value.steps || [], ids = new Set<string>(), services = inherited(task,scope,'services'), sources = sourcesFor(task,scope)
    for (const s of steps) {
      if (!isObject(s) || typeof s.step_id !== 'string') { add('每个步骤需要 step_id'); continue }
      if (ids.has(s.step_id)) add(`重复步骤 ${s.step_id}`,s.step_id)
      ids.add(s.step_id)
    }
    for (const s of steps) {
      if (!isObject(s)) continue
      if ([!!s.action, !!s.service, Array.isArray(s.steps)].filter(Boolean).length !== 1) add('每个步骤选择 action、service 或步骤组之一',s.step_id)
      if (['service','arbitration'].includes(scope.kind) && ((s.steps && task.graph_version!==2) || s.background || s.loop || s.race || s.retry)) add('组合与准备图内部使用有限调用步骤',s.step_id)
      if (s.service && !services[s.service]) add(`服务不存在：${s.service}`,s.step_id)
      if (s.steps && !s.steps.length) add('子流程至少需要一个步骤',s.step_id)
      if (s.transition?.after_success && !['resume','wait'].includes(s.transition.after_success)) add('成功策略仅支持 resume / wait',s.step_id)
      if (s.transition?.after_failure && s.transition.after_failure!=='hold') add('当前失败策略仅支持 hold',s.step_id)
      if (s.action && !catalog.has(s.action)) add(`原语未收录在本地目录：${s.action}`,s.step_id,'warning')
      for (const dep of scopeDependencies(task,scope,s)) if (!ids.has(dep)) add(`引用不在当前步骤作用域：${dep}`,s.step_id)
      if (isObject(s.repeat) && s.repeat.wait_for && !sources[s.repeat.wait_for]) add(`循环等待的数据源不存在：${s.repeat.wait_for}`,s.step_id)
      for (const ref of stepReferences(s)) {
        const source = /^(?:sources|data_sources)\.([^.]+)(?:\.|$)/.exec(ref.value)?.[1]
        if (source && !sources[source]) add(`数据源不存在：${source}`,s.step_id)
      }
      const seen = new Set<string>(), active = new Set<string>()
      const cycle = (id: string): boolean => { if (active.has(id)) return true; if (seen.has(id)) return false; seen.add(id); active.add(id); const found = scopeDependencies(task,scope,steps.find(x => x.step_id === id) || {}).some(cycle); active.delete(id); return found }
      if (cycle(s.step_id)) add('存在执行或结果引用环；请使用重复组',s.step_id)
    }
    for (const [id, service] of Object.entries(scope.value.services || {})) {
      if (!isObject(service)) { add(`服务 ${id} 应为对象`); continue }
      if ([!!service.primitive,Array.isArray(service.steps)].filter(Boolean).length !== 1) add(`服务 ${id} 选择原语或组合步骤之一`)
      if (service.steps && !service.steps.length) add(`组合服务 ${id} 至少需要一个内部步骤`)
      if (service.steps && !isObject(service.result)) add(`组合服务 ${id} 需要 result 通道映射`)
      if (service.primitive && catalog.get(service.primitive)?.supportsService === false) add(`原语 ${service.primitive} 未声明 serve 支持`,undefined,'warning')
      if (service.on_event !== undefined && !isObject(service.on_event)) add(`服务 ${id} 的 on_event 应为对象`)
      else if (isObject(service.on_event)) {
        if('source' in service.on_event)add(`服务 ${id} 的 on_event.source 已移除，请使用 trigger`)
        const triggers=serviceEventSources070(service.on_event,sources)
        if('trigger' in service.on_event){
          try{eventTriggerSources070(service.on_event.trigger)}catch(error){add(`服务 ${id}: ${(error as Error).message}`)}
        }else if(!triggers.length && !('source' in service.on_event))add(`服务 ${id} 的事件请求需引用唯一的事件数据源，或显式指定 trigger`)
        for(const trigger of triggers)if(!sources[trigger])add(`服务 ${id} 订阅的数据源 ${trigger} 不存在`)
      }
    }
    for (const [id, source] of Object.entries(sources)) {
      if (source.producer?.service && !services[source.producer.service]?.on_event) add(`数据源 ${id} 的结果发布服务需要 on_event 订阅`)
      if(source.external && !['input','output','duplex'].includes(source.external))add(`数据源 ${id} 的外部访问方向无效`)
      if(source.external && !source.type)add(`外部数据源 ${id} 需要标准消息类型`)
      if(source.external && source.kind==='stream' && source.target)add(`流数据源 ${id} 使用端口变量连接`)
      if(source.target?.startsWith('arbitrators.') && !task.arbitrators?.[source.target.slice(12)])add(`数据源 ${id} 的仲裁目标不存在`)
      if(source.external && source.target && source.target!=='arbitration' && !source.target.startsWith('arbitrators.'))add(`数据源 ${id} 的仲裁目标无效`)
      if (source.delivery && !['event','latest','snapshot'].includes(source.delivery)) add(`数据源 ${id} 的 delivery 无效`)
      if (source.capacity!==undefined && (!Number.isInteger(source.capacity)||source.capacity<1||source.capacity>1024)) add(`数据源 ${id} 的容量范围为 1..1024`)
    }
    const peers = scope.value.arbitrators
    if (peers !== undefined) {
      if (!isObject(peers) || !Object.keys(peers).length || Object.keys(peers).length>16) add('arbitrators 应为含 1–16 项的命名对象')
      if (scope.value.arbitration) add('arbitration 和 arbitrators 不能同时声明')
      if (task.graph_version !== 2) add('平级仲裁器需要 graph_version: 2')
      for (const step of steps) if(isIntent070(step) && (!step.arbiter || !peers?.[step.arbiter])) add('意图子流程需要选择本层 arbiter',step.step_id)
      for (const binding of Object.values(peers||{}) as Dict[])
        if (binding.priority!==undefined && (!Number.isInteger(binding.priority)||binding.priority < -1000||binding.priority > 1000)) add('仲裁 priority 必须是 -1000..1000 的整数')
      const priorities=new Map<string,Set<number>>()
      for(const [name,binding] of Object.entries(peers||{}) as [string,Dict][])for(const id of [...new Set([...(binding.event_sources||[]),...Object.entries(task.data_sources||{}).filter(([,source]:[string,any])=>source.external&&source.external!=='output'&&(source.target==='arbitration'||source.target===`arbitrators.${name}`)).map(([id])=>id)])]) {
        const used=priorities.get(id)||new Set<number>(),priority=binding.priority??0
        if(used.has(priority))add('共享事件源的仲裁器需要不同的 priority')
        used.add(priority);priorities.set(id,used)
      }
    }
    const a = scope.kind==='arbitration' && scope.path.at(-2)==='arbitrators' ? scope.value : scope.value.arbitration
    if (a) {
      if ([!!a.primitive,!!a.service].filter(Boolean).length > 1 || (!a.primitive && !a.service && !isObject(a.model))) add('仲裁需要 model、primitive 或 service 绑定')
      if (a.service && a.params !== undefined) add('仲裁引用继承服务参数，请将 params 放在服务定义中')
      if (a.model && (a.params?.model || a.params?.profile)) add('仲裁模型配置重复，请仅保留 params.model')
      if (a.params?.model && a.params?.profile) add('model 与兼容 profile 不能同时配置')
      if (a.service && !services[a.service]) add(`仲裁服务不存在：${a.service}`)
      for (const id of a.event_sources || []) if (!{...sources,...a.data_sources}[id]) add(`仲裁触发数据源不存在：${id}`)
      if (!arbitrationSources070(task,scope).length) add('仲裁未订阅输入事件；只会收到活动生命周期事件',undefined,'warning')
    }
  }
  out.push({severity:'info',message:'0.7.0 离线结构检查；设备授权、原语部署和运行时契约需由 Daemon 校验。'})
  return out
}

export function label070(step: Dict): string {
  return step.name || step.step_id || title(step.action || step.service)
}

export function diagram070(task: Dict, scope: Scope, positions: Record<string,Position>, selected: string | null, showData: boolean): {nodes: Node[]; edges: Edge[]} {
  const steps: Dict[] = scope.value.steps || [], ids = new Set(steps.map(s => s.step_id)), edges: Edge[] = [], ranks = new Map<string,number>()
  const rank = (id: string, seen = new Set<string>()): number => {
    if (ranks.has(id)) return ranks.get(id)!
    if (seen.has(id)) return 0
    seen.add(id)
    const parents = scopeDependencies(task,scope,steps.find(s => s.step_id === id) || {}).filter(x => ids.has(x))
    const n = Math.min(12,parents.length ? Math.max(...parents.map(x => rank(x,new Set(seen))))+1 : 0)
    ranks.set(id,n);return n
  }
  const groups = steps.some(s => isIntent070(s)), rows = new Map<number,number>(), rankY = new Map<number,number>()
  const services = inherited(task,scope,'services')
  const nodes: Node[] = steps.map((s,i) => {
    const r = groups ? i % 3 : rank(s.step_id), row = groups ? Math.floor(i/3) : rows.get(r)||0
    rows.set(r,row+1)
    const kind = isIntent070(s) ? 'intent' : s.steps ? 'group' : s.service ? 'call' : 'action'
    const label = label070(s)
    const refs = stepReferences(s).map(r => ({name:r.path.slice(0,-1).join('.'),value:r.value}))
    const key = `${scope.key}/${s.step_id}`, y = groups ? row*430 : rankY.get(r)||0
    const height = (s.steps ? 380 : 220)+refs.length*28+resultChannels(task,scope,s).length*26
    rankY.set(r,y+height+70)
    return {id:s.step_id,type:'step070',position:positions[key] || {x:55+r*380,y:((scope.value.arbitration||scope.value.arbitrators)?230:65)+y},selected:selected===s.step_id,
      data:{kind,label,step:s,scope:scope.key,path:[...scope.path,'steps',i],index:i+1,refs,channels:resultChannels(task,scope,s),selected:selected===s.step_id}}
  })
  if (scope.value.arbitration) nodes.unshift({id:'@arbitration',type:'step070',position:positions[`${scope.key}/@arbitration`]||{x:395,y:15},data:{kind:'arbitration',label:'意图仲裁',step:scope.value.arbitration,path:[...scope.path,'arbitration'],selected:selected==='@arbitration',sources:arbitrationSources070(task,scope)}})
  for (const [id,binding] of Object.entries(scope.value.arbitrators || {}) as [string,Dict][]) {
    const nodeId='@arbiter:'+id, path=[...scope.path,'arbitrators',id]
    nodes.unshift({id:nodeId,type:'step070',position:positions[`${scope.key}/${nodeId}`]||{x:55+nodes.filter(n=>n.data.kind==='arbitration').length*380,y:15},
      data:{kind:'arbitration',label:binding.name||id,step:binding,path,sources:arbitrationSources070(task,scopes(task).find(scope=>pathKey(scope.path)===pathKey(path))!),selected:selected===nodeId}})
    for(const step of steps)if(isIntent070(step) && step.arbiter===id)edges.push({id:`intent:${id}:${step.step_id}`,source:nodeId,target:step.step_id,sourceHandle:'intent',targetHandle:'in',label:intentNames070(step).join(' / '),type:'smoothstep',data:{kind:'intent'},markerEnd:MarkerType.ArrowClosed})
  }
  for (const s of steps) {
    if (scope.value.arbitration && isIntent070(s)) edges.push({id:`intent:${s.step_id}`,source:'@arbitration',target:s.step_id,sourceHandle:'intent',targetHandle:'in',label:intentNames070(s).join(' / '),type:'smoothstep',style:{stroke:'#bfa1ec',strokeDasharray:'5 5'},data:{kind:'intent'},markerEnd:MarkerType.ArrowClosed})
    for (const dep of scopeDependencies(task,scope,s).filter(d => ids.has(d))) {
      const refs = stepReferences(s).filter(r => r.value.startsWith(`steps.${dep}.`))
      const barrier = !dependencies(s).includes(dep)
      if (barrier) {
        const reaches = (id: string, seen=new Set<string>()): boolean => {
          if(id===dep)return true
          if(seen.has(id))return false
          seen.add(id)
          return scopeDependencies(task,scope,steps.find(x=>x.step_id===id)||{}).some(p=>reaches(p,seen))
        }
        if(scopeDependencies(task,scope,s).some(p=>p!==dep&&reaches(p)))continue
      }
      const branchSignal = deps(s.waits?.start).find(d=>d.startsWith(dep+'.') && d.slice(dep.length+1) in (steps.find(x=>x.step_id===dep)?.branches?.cases||{}))
      const explicit = [...deps(s.depends_on).map(x=>x.split('.')[0]!),...deps(s.waits?.start).map(x => x.split('.')[0]!)].includes(dep)
      if (explicit || barrier || !refs.length) edges.push({id:`dep:${dep}:${s.step_id}`,source:dep,target:s.step_id,sourceHandle:branchSignal?'branch:'+branchSignal.slice(dep.length+1):'out',targetHandle:'in',label:barrier?'完成后开始':branchSignal?'信号：'+branchSignal:'完成后开始',type:'smoothstep',markerEnd:MarkerType.ArrowClosed,style:{stroke:'#9eb1c9',strokeWidth:1.8,strokeDasharray:'5 4'},data:{kind:barrier?'boundary':'dependency',flow:'control'}})
      if (showData) for (const [i,ref] of refs.entries()) {
        const channel = ref.value.split('.')[3], targetField=referenceField070(ref).slice(1).join('.')
        const named = channel && resultChannels(task,scope,steps.find(x=>x.step_id===dep)!).includes(channel)
        edges.push({id:`ref:${dep}:${s.step_id}:${i}`,source:dep,target:s.step_id,sourceHandle:named?'result:'+channel:'out',targetHandle:'input:'+referenceField070(ref).join('.'),label:(channel||'result')+(targetField?' → '+targetField:''),type:'smoothstep',markerEnd:MarkerType.ArrowClosed,style:{stroke:'#69dbbd',strokeWidth:1.8},data:{kind:'reference',flow:'data',field:targetField,channel}})
      }
    }
  }
  return {nodes,edges}
}

/** Rename a service/source declaration and its semantic references, respecting local shadowing. */
export function renameComponent070(parsed: Parsed, index: number, declaration: Path, next: string): string {
  const task=parsed.tasks[index]!, old=String(declaration.at(-1)), kind=String(declaration.at(-2))
  if (!['services','data_sources','event_sources','arbitrators'].includes(kind)) throw new Error('只重命名服务、数据源或仲裁器声明')
  if (!validId(next) || (['data_sources','event_sources'].includes(kind) && next.length>48)) throw new Error('请输入有效的英文 ID；数据源最多 48 字符')
  if (next!==old && at(task,[...declaration.slice(0,-1),next])!==undefined) throw new Error('此作用域已有同名组件')
  if (kind === 'arbitrators') return editDocument(parsed,doc => {
    const base=parsed.paths[index]!, owner=declaration.slice(0,-2)
    for (const [i,step] of (at(task,owner).steps || []).entries())
      if (isIntent070(step) && step.arbiter===old) doc.setIn([...base,...owner,'steps',i,'arbiter'],next)
    for(const [name,source] of Object.entries(task.data_sources||{}))if((source as Dict).target===`arbitrators.${old}`)doc.setIn([...base,'data_sources',name,'target'],`arbitrators.${next}`)
    const node=doc.getIn([...base,...declaration],true)
    doc.setIn([...base,...declaration.slice(0,-1),next],node)
    if(next!==old)doc.deleteIn([...base,...declaration])
  })
  const all=scopes(task), isService=kind==='services', edits:{path:Path;value:unknown}[]=[]
  const resolves=(scope:Scope,id:string) => {
    const candidates=all.filter(s=>s.path.length<=scope.path.length&&s.path.every((p,i)=>p===scope.path[i]))
    for (const owner of candidates.reverse()) for(const field of isService?['services']:['data_sources','event_sources'])
      if (isObject(owner.value[field]) && id in owner.value[field]) return pathKey([...owner.path,field,id])===pathKey(declaration)
    return false
  }
  for(const scope of all) {
    if(!resolves(scope,old))continue
    if(isService) {
      for(const [i,step] of (scope.value.steps||[]).entries()) if(step.service===old)edits.push({path:[...scope.path,'steps',i,'service'],value:next})
      if(scope.kind==='arbitration' && scope.value.service===old)edits.push({path:[...scope.path,'service'],value:next})
      if(scope.value.arbitration?.service===old)edits.push({path:[...scope.path,'arbitration','service'],value:next})
      for(const field of ['data_sources','event_sources']) if(isObject(scope.value[field]))for(const [id,source] of Object.entries(scope.value[field]))if(source.producer?.service===old)edits.push({path:[...scope.path,field,id,'producer','service'],value:next})
    } else {
      const sourceDef=at(task,declaration), autoBinding=sourceDef.kind==='stream' && !sourceDef.binding
      if(autoBinding)for(const [i,step] of (scope.value.steps||[]).entries())for(const direction of ['inputs','outputs'])if(isObject(step[direction]))for(const [port,value] of Object.entries(step[direction]))if(value===old)edits.push({path:[...scope.path,'steps',i,direction,port],value:next})
      if(autoBinding)for(const [name,service] of Object.entries(scope.value.services||{}))for(const direction of ['inputs','outputs'])if(isObject(service) && isObject(service[direction]))for(const [port,value] of Object.entries(service[direction]))if(value===old)edits.push({path:[...scope.path,'services',name,direction,port],value:next})
      for(const [i,step] of (scope.value.steps||[]).entries())for(const field of ['params','request','inputs','observe','interrupt'])for(const ref of references(step[field]))if(new RegExp(`^(sources|data_sources)\\.${old}(\\.|$)`).test(ref.value))edits.push({path:[...scope.path,'steps',i,field,...ref.path],value:referenceValue070(ref,ref.value.replace(new RegExp(`^(sources|data_sources)\\.${old}(?=\\.|$)`),`$1.${next}`))})
      for(const [id,service] of Object.entries(scope.value.services||{})) if(isObject(service)&&!service.steps) {
        for(const field of ['params','on_event'])for(const ref of references(service[field]))if(new RegExp(`^(sources|data_sources)\\.${old}(\\.|$)`).test(ref.value))edits.push({path:[...scope.path,'services',id,field,...ref.path],value:referenceValue070(ref,ref.value.replace(new RegExp(`^(sources|data_sources)\\.${old}(?=\\.|$)`),`$1.${next}`))})
        if(service.on_event?.trigger!==undefined)edits.push({path:[...scope.path,'services',id,'on_event','trigger'],value:renamedEventTrigger070(service.on_event.trigger,old,next)})
        if(service.publish?.source===old)edits.push({path:[...scope.path,'services',id,'publish','source'],value:next})
      }
      for(const field of ['result','inputs','params','repeat','on_event'])for(const ref of references(scope.value[field]))if(new RegExp(`^(sources|data_sources)\\.${old}(\\.|$)`).test(ref.value))edits.push({path:[...scope.path,field,...ref.path],value:referenceValue070(ref,ref.value.replace(new RegExp(`^(sources|data_sources)\\.${old}(?=\\.|$)`),`$1.${next}`))})
      if(scope.value.repeat?.wait_for===old)edits.push({path:[...scope.path,'repeat','wait_for'],value:next})
      if(Array.isArray(scope.value.event_sources) && scope.value.event_sources.includes(old))edits.push({path:[...scope.path,'event_sources'],value:scope.value.event_sources.map((id:string)=>id===old?next:id)})
      if(scope.value.on_event?.trigger!==undefined)edits.push({path:[...scope.path,'on_event','trigger'],value:renamedEventTrigger070(scope.value.on_event.trigger,old,next)})
      if(scope.value.publish?.source===old)edits.push({path:[...scope.path,'publish','source'],value:next})
    }
  }
  return editDocument(parsed,doc=>{
    const base=parsed.paths[index]!
    for(const edit of edits)doc.setIn([...base,...edit.path],edit.value)
    const node=doc.getIn([...base,...declaration],true) as any
    doc.setIn([...base,...declaration.slice(0,-1),next],node)
    if(next!==old)doc.deleteIn([...base,...declaration])
  })
}

/** Store a single publication binding while preserving unrelated YAML/comments. */
export function publishService070(parsed: Parsed, index: number, servicePath: Path, source: string, clearTrigger=false): string {
  const task=parsed.tasks[index]!,service=at(task,servicePath),id=String(servicePath.at(-1))
  if(!service || servicePath.at(-2)!=='services')throw new Error('请选择服务定义')
  return editDocument(parsed,doc=>{
    const root=parsed.paths[index]!
    for(const scope of scopes(task))for(const field of ['data_sources','event_sources'])
      for(const [name,value] of Object.entries(scope.value[field]||{}) as [string,Dict][])
        if(value.producer?.service===id && inherited(task,scope,'services')[id]===service)
          doc.deleteIn([...root,...scope.path,field,name,'producer'])
    doc.deleteIn([...root,...servicePath,'publish'])
    if(source)doc.setIn([...root,...servicePath,'publish'],{source})
    if(clearTrigger)doc.deleteIn([...root,...servicePath,'on_event'])
  })
}

/** Editing from the data-source side clears the equivalent service-side binding. */
export function sourceProducer070(parsed: Parsed,index:number,sourcePath:Path,serviceId:string):string {
 const task=parsed.tasks[index]!,source=at(task,sourcePath),name=String(sourcePath.at(-1))
 if(!source || !['data_sources','event_sources'].includes(String(sourcePath.at(-2))))throw new Error('请选择数据源')
 return editDocument(parsed,doc=>{
  const root=parsed.paths[index]!
  for(const owner of scopes(task))for(const [id,service] of Object.entries(owner.value.services||{}) as [string,Dict][]) {
   const serviceScope={...owner,path:[...owner.path,'services',id],value:service}
   if(service.publish?.source===name && sourcesFor(task,serviceScope)[name]===source)
    doc.deleteIn([...root,...owner.path,'services',id,'publish'])
  }
  if(serviceId)doc.setIn([...root,...sourcePath,'producer'],{service:serviceId})
  else doc.deleteIn([...root,...sourcePath,'producer'])
 })
}

export function bindScopeInput070(parsed:Parsed,index:number,scope:Scope,path:string,target:string,field:string):string {
 const task=parsed.tasks[index]!,steps:Dict[]=scope.value.steps||[],step=steps.find(s=>s.step_id===target)
 if(!step||isIntent070(step)||!referenceOptions(task,scope,target).includes(path)||!/^(request|context|event|input)(\.|$)/.test(path))throw new Error('请选择当前层的输入字段和目标步骤')
 if(!/^[A-Za-z_][A-Za-z0-9_]*$/.test(field)||['__proto__','constructor','prototype'].includes(field))throw new Error('请选择有效的目标输入字段')
 const key=step.steps?'context':step.service!==undefined?'request':'params'
 if(referencePath070(step[key]))throw new Error('目标使用整体引用，请先切换为逐字段输入')
 return patch070(parsed,index,[...scope.path,'steps',steps.indexOf(step),key,field],'${'+path+'}')
}
