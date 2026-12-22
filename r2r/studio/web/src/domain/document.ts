import { isAlias, isMap, isSeq, parseAllDocuments, parseDocument, visit, type Document } from 'yaml'
import { catalog } from './catalog'
import { is070, issues070, scopes } from './task070'
import type { Binding, Dict, Issue } from './types'

export const MAX_FILE_BYTES = 1024 * 1024
export const MAX_STEPS = 250
export const clone = <T>(x: T): T => JSON.parse(JSON.stringify(x))
const object = (x: unknown): x is Dict => !!x && typeof x === 'object' && !Array.isArray(x)
export interface Parsed {
  text: string; doc: Document | null; tasks: Dict[]; paths: (string | number)[][];
  issues: Issue[]; locked: string | null
}

export function parseTask(text: string): Parsed {
  const base: Parsed = { text, doc: null, tasks: [], paths: [], issues: [], locked: null }
  const fail = (message: string) => ({ ...base, locked: message, issues: [{ severity: 'error', message } as Issue] })
  if (new TextEncoder().encode(text).length > MAX_FILE_BYTES) return fail('文件超过 1 MiB 上限，未解析。')
  try {
    const docs = parseAllDocuments(text, { uniqueKeys: true, strict: true })
    if (docs.length !== 1) return fail('暂不支持多文档 YAML；保留源码，不进行画布修改。')
    const doc = docs[0]; base.doc = doc
    if (doc.errors.length) return fail(doc.errors.map(e => e.message).join('\n'))
    let advanced = false; let count = 0
    visit(doc, (_key, node, path) => {
      if (++count > 30000 || path.length > 80) throw new Error('文档过深或节点过多。')
      if (isAlias(node) || (node as any)?.anchor || (node as any)?.tag) advanced = true
      if (isMap(node)) for (const pair of node.items) {
        if (typeof (pair.key as any)?.value !== 'string' || (pair.key as any)?.value === '<<') advanced = true
      }
    })
    // Never expand aliases or custom tags into JS. Unsupported sources remain byte-for-byte intact.
    if (advanced) return fail('包含 anchor、alias、merge、标签或非字符串键，当前仅提供源码视图，禁止自动展开。')
    const root = doc.toJS({ maxAliasCount: 0 })
    if (!object(root)) return fail('任务 YAML 根节点必须是对象。')
    if (Array.isArray(root.tasks)) {
      base.tasks = root.tasks; base.paths = root.tasks.map((_: unknown, i: number) => ['tasks', i])
    } else if (Array.isArray(root.steps)) {
      base.tasks = [root]; base.paths = [[]]
    } else return fail('未找到 tasks 数组或单个任务的 steps 数组。')
    if (!base.tasks.length || base.tasks.length > 50) return fail('需要 1–50 个任务。')
    const ids = new Set<string>()
    for (const task of base.tasks) {
      if (!object(task) || typeof task.id !== 'string' || !task.id || !Array.isArray(task.steps)) return fail('每个任务需要字符串 id 与 steps 数组。')
      if (['__proto__','constructor','prototype'].includes(task.id)) return fail('任务 ID 使用了保留名称。')
      if (ids.has(task.id)) return fail(`重复任务 ID：${task.id}`)
      ids.add(task.id)
      if (task.steps.length > MAX_STEPS) return fail(`单任务最多 ${MAX_STEPS} 个步骤。`)
      const stepIds = new Set<string>()
      for (const step of task.steps) {
        if (!object(step) || typeof step.step_id !== 'string' || !step.step_id) return fail('每个步骤需要明确的字符串 step_id。')
        if (['__proto__','constructor','prototype'].includes(step.step_id)) return fail('步骤 ID 使用了保留名称。')
        if (stepIds.has(step.step_id)) return fail(`重复步骤 ID：${step.step_id}`)
        stepIds.add(step.step_id)
      }
    }
    for (const task of base.tasks) {
      let total = 0
      for (const scope of scopes(task)) {
        const nestedIds = new Set<string>()
        for (const step of scope.value.steps || []) {
          if (!object(step) || typeof step.step_id !== 'string' || !step.step_id || ['__proto__','constructor','prototype'].includes(step.step_id)) return fail('步骤需要有效的字符串 step_id。')
          if (nestedIds.has(step.step_id)) return fail(`同一作用域内重复步骤 ID：${step.step_id}`)
          nestedIds.add(step.step_id); total++
        }
      }
      if (total > MAX_STEPS) return fail(`单任务含内部步骤最多 ${MAX_STEPS} 个步骤。`)
    }
    if (doc.warnings.length) base.issues.push(...doc.warnings.map(w => ({ severity: 'warning' as const, message: w.message })))
    return base
  } catch (error) { return fail(error instanceof Error ? error.message : '无法解析 YAML。') }
}

export function bindings(io: unknown): Binding[] {
  if (!object(io)) return []
  return Object.entries(io).flatMap(([port, tunnel]) => typeof tunnel === 'string' ? [{ port, tunnel }] : [])
}
export function deps(node: unknown): string[] {
  if (typeof node === 'string') return [node]
  if (Array.isArray(node)) return node.flatMap(deps)
  if (object(node)) return Object.values(node).flatMap(deps)
  return []
}
export function editableDependency(node: unknown): boolean {
  if (node === undefined || typeof node === 'string') return true
  if (Array.isArray(node)) return node.every(n => typeof n === 'string')
  return object(node) && Object.keys(node).length === 1 && (Array.isArray(node.and) || Array.isArray(node.or)) &&
    (node.and || node.or).every((n: unknown) => typeof n === 'string')
}
export function taskLock(task: Dict | undefined): string | null {
  if (!task) return '没有可编辑的任务。'
  if (is070(task) && task.operations === undefined) return null
  if (task.operations !== undefined) return '内置目标任务：展示操作顺序，控制通道由运行时生成；当前请在 YAML 编辑 operations。'
  if (task.steps.some((s: Dict) => s.foreach)) return '实验性 foreach：画布只读。可折叠查看；请在 YAML 中修改。'
  if (task.steps.some((s: Dict) => (s.params !== undefined && !object(s.params)) || s.role || s.loop !== undefined || s.race !== undefined || s.streams || s.depends_on ||
      s.signals || s.emits || (s.waits !== undefined && (!object(s.waits) || Object.keys(s.waits).some(k => k !== 'start'))) ||
      !editableDependency(s.waits?.start) || deps(s.waits?.start).some(d=>d.includes('.')) ||
      ['inputs', 'outputs'].some(k => s[k] !== undefined && (!object(s[k]) || Object.values(s[k]).some(v => typeof v !== 'string')))))
    return '包含高级依赖、角色或端口语法：保留配置，画布只读；请在 YAML 视图编辑。'
  return null
}
export function hasCycle(steps: Dict[]): boolean {
  const ids = new Set(steps.map(s => s.step_id)); const graph = new Map(steps.map(s => [s.step_id, deps(s.waits?.start).filter(d => ids.has(d))]))
  const seen = new Set<string>(), active = new Set<string>()
  const visit = (id: string): boolean => {
    if (active.has(id)) return true
    if (seen.has(id)) return false
    active.add(id)
    if (graph.get(id)?.some(visit)) return true
    active.delete(id); seen.add(id); return false
  }
  return [...ids].some(visit)
}
export function localIssues(parsed: Parsed, index: number): Issue[] {
  const out = [...parsed.issues]; const task = parsed.tasks[index]
  if (!task) return out
  if (is070(task) && !task.operations) return [...out, ...issues070(task)]
  const steps: Dict[] = task.steps, ids = new Set(steps.map(s => s.step_id))
  const autoActors = new Set<string>()
  if (task.operations !== undefined) {
    const chain = task.operations?.steps
    if (!Array.isArray(chain) || !chain.length) out.push({severity:'error',message:'operations.steps 需要非空操作序列'})
    else for (const entry of chain) {
      const refs = [typeof entry === 'string' ? entry : entry?.step_id, typeof entry === 'object' ? entry?.milestone : null].filter(Boolean)
      for (const ref of refs) {
        const actor = steps.find(s => s.step_id === ref)
        if (!actor || autoActors.has(ref)) out.push({severity:'error',message:`操作服务缺失或重复：${ref}`})
        else {
          if (actor.params?.channel !== undefined || actor.background === false || actor.waits || actor.milestone)
            out.push({severity:'error',step:ref,message:'操作服务由运行时设置常驻/channel；不要混用 DAG waits 或 step.milestone'})
          if (catalog.get(actor.action)?.operationProtocol !== 'r2r.operation.v1')
            out.push({severity:'warning',step:ref,message:'操作协议尚未声明或离线未知，需 daemon 校验'})
        }
        autoActors.add(ref)
      }
    }
    out.push({severity:'info',message:'目标由内置任务接口提交，无需入口原语或 requests/results Stream'})
  }
  if (!steps.length) out.push({ severity: 'error', message: '任务至少需要一个步骤。' })
  const producers = new Map<string, { step: Dict; port: string }[]>()
  for (const s of steps) for (const b of bindings(s.outputs)) producers.set(b.tunnel, [...(producers.get(b.tunnel) || []), { step: s, port: b.port }])
  if (hasCycle(steps)) out.push({ severity: 'error', message: '执行依赖存在环；Stream 反馈不作为执行环处理。' })
  for (const s of steps) {
    const add = (severity: Issue['severity'], message: string, field?: string) => out.push({ severity, step: s.step_id, field, message })
    if (s.foreach) { add('info', 'foreach 仅展示；不在浏览器验证其运行时展开。'); continue }
    if (typeof s.action !== 'string') { add('error', '缺少 action', 'action'); continue }
    const spec = catalog.get(s.action)
    if (!spec?.declared) add('warning', '离线目录中没有完整 spec；保留该原语，不猜测端口或运行能力。')
    if (s.background !== undefined && typeof s.background !== 'boolean') add('error', 'background 必须是布尔值', 'background')
    for (const dependency of deps(s.waits?.start)) if (!ids.has(dependency)) add('error', `依赖未解析：${dependency}`, 'waits.start')
    if (spec?.declared) {
      for (const arg of spec.args) {
        if (arg.name === 'channel' && autoActors.has(s.step_id)) continue
        const value = s.params?.[arg.name]
        if (arg.required && value === undefined && arg.default === undefined) add('error', `必填参数：${arg.name}`, `params.${arg.name}`)
        if (value !== undefined) {
          const kind = arg.type || 'any'
          const valid = kind === 'string' ? typeof value === 'string' : ['bool', 'boolean'].includes(kind) ? typeof value === 'boolean' :
            ['int','integer'].includes(kind) ? Number.isInteger(value) : ['float','number','double'].includes(kind) ? typeof value === 'number' && Number.isFinite(value) :
            kind === 'object' ? object(value) : kind === 'array' ? Array.isArray(value) : true
          if (!valid) add('error', `参数 ${arg.name} 需要 ${kind}`, `params.${arg.name}`)
          if (arg.enum && !arg.enum.some(v => JSON.stringify(v) === JSON.stringify(value))) add('error', `参数 ${arg.name} 不在允许值中`, `params.${arg.name}`)
        }
      }
      for (const key of ['inputs','outputs'] as const) for (const binding of bindings(s[key])) if (!spec[key].some(p => p.name === binding.port)) add('error', `未知 ${key} 端口：${binding.port}`, `${key}.${binding.port}`)
      for (const p of spec.inputs) if (p.required !== false && !s.inputs?.[p.name]) add('error', `输入端口未连接：${p.name}`, `inputs.${p.name}`)
    }
    const checkInput = (port: string, tunnel: string, method?: string, type?: string) => {
      const sources = producers.get(tunnel) || []
      if (!sources.length) { add('error', `隧道 ${tunnel} 没有生产者`, port); return }
      if (sources.length > 1) add('warning', `隧道 ${tunnel} 有多个生产者；请在线验证语义`, port)
      for (const source of sources) {
        const sourcePort = catalog.get(source.step.action)?.outputs.find(p => p.name === source.port)
        if (method && sourcePort && (sourcePort.method || 'stream') !== method) add('error', `隧道 ${tunnel} 的通信方式不匹配`, port)
        if (type && sourcePort?.type && !['any','bytes','JSON',''].includes(type) && sourcePort.type !== type) add('warning', `隧道 ${tunnel} 内容类型不同，需核对协议`, port)
      }
    }
    for (const b of bindings(s.inputs)) { const p = spec?.inputs.find(p => p.name === b.port); checkInput(`inputs.${b.port}`, b.tunnel, spec?.declared && p ? p.method || 'stream' : undefined, p?.type) }
    if (['R2R.FC.VLA.Grasp','R2R.FC.VLA.Pack'].includes(s.action) && s.params?.execution_mode!=='legacy_direct') {
      if(!s.outputs?.commands || !s.inputs?.feedback) add('error','VLA 需要 commands 输出和 feedback 输入；预测不代表执行完成','inputs.feedback')
      const controller=steps.find(c=>c.step_id===(s.params?.controller_id||'joint_controller'))
      if(!controller || controller.action!=='R2R.FC.Joint.Control' || controller.params?.control_mode!=='stream' || controller.background!==true)
        add('error','VLA 必须连接已配置的常驻关节控制器','params.controller_id')
      else if(s.inputs?.feedback!==controller.outputs?.feedback || s.outputs?.commands!==controller.inputs?.[(s.action.endsWith('Grasp')?'grasp':'pack')+'_commands'])
        add('error','命令/反馈隧道与所选关节控制器不匹配','outputs.commands')
    }
    const m = s.milestone
    if (m !== undefined) {
      if (!object(m)) { add('error', 'milestone 必须是对象', 'milestone'); continue }
      if (m.enabled !== undefined && typeof m.enabled !== 'boolean') add('error','milestone.enabled 必须为布尔值','milestone.enabled')
      if (m.enabled !== false) {
        if (s.background !== undefined || ['role','loop','race','emits','signals','retry'].some(k => k in s)) add('error', '有限 Milestone 不支持此 background/高级字段组合；常驻模式请使用验证服务。', 'milestone')
        for(const output of bindings(s.outputs)) {
          const port=spec?.outputs.find(p=>p.name===output.port)
          if(!port || (port.method||'stream')!=='stream')add('error','带 Milestone 的输出仅支持已声明 Stream，不支持 Blob 转发','outputs')
          const consumers=steps.filter(other=>bindings(other.inputs).some(b=>b.tunnel===output.tunnel))
          if(consumers.some(c=>c.background!==true||c.waits||c.depends_on))add('error','VLA 实时输出的消费者需独立启动且常驻，不能等待 VLA 结束','outputs')
        }
        if (!m.inputs?.image) add('error', 'Milestone 缺少 image Stream', 'milestone.inputs.image')
        else {
          checkInput('milestone.inputs.image', m.inputs.image, 'stream')
          const sources = producers.get(m.inputs.image) || []
          if (sources.some(p => p.step.background !== true) || sources.length !== 1) add('error','Milestone 需要唯一的常驻图像生产者','milestone.inputs.image')
        }
        if (!Array.isArray(m.criteria) || !m.criteria.length) add('error', 'Milestone 至少需要一条判据', 'milestone.criteria')
        else if (m.criteria.some((c: Dict) => !object(c) || typeof c.id !== 'string' || !/^[A-Za-z0-9_-]{1,64}$/.test(c.id) || typeof c.description !== 'string' || !c.description.trim()) || new Set(m.criteria.map((c: Dict) => c.id)).size !== m.criteria.length) add('error','判据需要唯一 id 和非空 description','milestone.criteria')
        for (const key of ['on_fail','on_uncertain','on_error']) if (m[key] !== undefined && !['fail','continue'].includes(m[key])) add('error', `${key} 当前只支持 fail / continue`, `milestone.${key}`)
        if (m.context_inputs?.goal) {
          checkInput('milestone.context_inputs.goal',m.context_inputs.goal,'stream')
          if (m.context_inputs.goal !== s.inputs?.goal) add('error','动作与校验必须引用同一个目标流','milestone.context_inputs.goal')
        }
      }
    }
    if (s.action === 'R2R.Core.OperationPipeline') {
      const chain = s.params?.steps
      if (!Array.isArray(chain) || !chain.length) add('error', '操作序列不能为空', 'params.steps')
      else {
        const used = new Set<string>()
        for (const ref of chain) {
          const id = typeof ref === 'string' ? ref : ref?.step_id
          if (!id || used.has(id)) add('error','操作序列的步骤 ID 缺失或重复','params.steps')
          used.add(id)
          for (const target of [id, typeof ref === 'object' ? ref?.milestone : null].filter(Boolean)) {
            const actor = steps.find(x => x.step_id === target)
            if (!actor || actor.background !== true || actor.params?.channel !== s.params?.channel) add('error', `操作引用 ${target} 缺失、非驻留或 channel 不一致`, 'params.steps')
          }
        }
        add('info','常驻操作协议兼容性需运行时确认；同名端口不代表实现了 OperationService。')
      }
    }
  }
  out.push({ severity: 'info', message: '仅离线检查；未连接 daemon。类型相同不代表图像/业务内容协议一致。' })
  return out
}

export function editDocument(parsed: Parsed, callback: (doc: Document) => void): string {
  if (!parsed.doc || parsed.locked) throw new Error(parsed.locked || '文档不可编辑')
  const doc = parsed.doc.clone(); callback(doc)
  const text = doc.toString({ lineWidth: 110 })
  if (text === parsed.doc.toString({ lineWidth: 110 })) return parsed.text
  const next = parseTask(text)
  if (next.locked) throw new Error(next.locked)
  return text
}
export function parseSection(text: string, kind: 'object' | 'array'): any {
  if (new TextEncoder().encode(text).length > 65536) throw new Error('字段内容超过 64 KiB')
  const doc = parseDocument(text, { uniqueKeys: true })
  if (doc.errors.length || doc.warnings.length) throw new Error([...doc.errors, ...doc.warnings].map(e => e.message).join('\n'))
  visit(doc, (_key, node, path) => { if (isAlias(node) || (node as any)?.anchor || (node as any)?.tag || path.length > 40) throw new Error('字段不支持 alias、anchor、标签或过深结构') })
  const value = doc.toJS({ maxAliasCount: 0 })
  if ((kind === 'array' && !Array.isArray(value)) || (kind === 'object' && !object(value))) throw new Error(kind === 'array' ? '需要 YAML 数组' : '需要 YAML 对象')
  return value
}
export function renameDependency(value: any, from: string, to: string): any {
  if (typeof value === 'string') return value === from ? to : value
  if (Array.isArray(value)) return value.map(v => renameDependency(v, from, to))
  if (object(value)) return Object.fromEntries(Object.entries(value).map(([k,v]) => [k,renameDependency(v, from, to)]))
  return value
}
