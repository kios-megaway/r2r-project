import { newId } from './identity'
import type { Connection } from '@vue-flow/core'
import { catalog } from './catalog'
import { bindings, clone, deps, editDocument, hasCycle, renameDependency, taskLock, type Parsed } from './document'
import type { Dict } from './types'

export function stepPath(parsed: Parsed, task: number, id: string): (string | number)[] {
  const index = parsed.tasks[task]?.steps.findIndex((s: Dict) => s.step_id === id)
  if (index === undefined || index < 0) throw new Error('未找到步骤')
  return [...parsed.paths[task], 'steps', index]
}
export function assertEditable(parsed: Parsed, task: number) {
  const reason = parsed.locked || taskLock(parsed.tasks[task]); if (reason) throw new Error(reason)
}
export function setField(parsed: Parsed, task: number, id: string, path: string[], value: unknown): string {
  assertEditable(parsed,task)
  return editDocument(parsed, doc => doc.setIn([...stepPath(parsed,task,id), ...path], value))
}
export function removeField(parsed: Parsed, task: number, id: string, path: string[]): string {
  assertEditable(parsed,task)
  return editDocument(parsed, doc => { doc.deleteIn([...stepPath(parsed,task,id), ...path]) })
}
export function renameStep(parsed: Parsed, task: number, from: string, to: string): string {
  assertEditable(parsed,task)
  if (!/^[A-Za-z][A-Za-z0-9_-]{0,63}$/.test(to) || to.startsWith('fe_') || ['__proto__','constructor','prototype'].includes(to)) throw new Error('ID 使用字母开头的字母、数字、下划线或短横线；不要使用内部前缀。')
  if (from === to) return parsed.text
  const steps: Dict[] = parsed.tasks[task].steps
  if (steps.some(s => s.step_id === to)) throw new Error('步骤 ID 已存在')
  return editDocument(parsed,doc => {
    doc.setIn([...stepPath(parsed,task,from),'step_id'],to)
    for (const s of steps) {
      const path = stepPath(parsed,task,s.step_id)
      if (deps(s.waits?.start).includes(from)) doc.setIn([...path,'waits','start'],renameDependency(s.waits.start,from,to))
      if (['R2R.FC.VLA.Grasp','R2R.FC.VLA.Pack'].includes(s.action) && s.params?.controller_id === from)
        doc.setIn([...path,'params','controller_id'],to)
      if (s.action === 'R2R.Core.OperationPipeline' && Array.isArray(s.params?.steps)) {
        s.params.steps.forEach((ref: any,i: number) => {
          const base = [...path,'params','steps',i]
          if (ref === from) doc.setIn(base,to)
          if (ref && typeof ref === 'object') for (const field of ['step_id','milestone']) if (ref[field] === from) doc.setIn([...base,field],to)
        })
      }
    }
  })
}
export function addStep(parsed: Parsed, task: number, action: string): { text: string; id: string } {
  assertEditable(parsed,task)
  const spec=catalog.get(action); if (!spec?.declared) throw new Error('未解析接口的原语只能通过 YAML 显式添加。')
  const existing=new Set<string>(parsed.tasks[task].steps.map((s: Dict) => s.step_id))
  if (existing.size>=250) throw new Error('当前最多 250 个步骤')
  const id=newId('step',existing)
  const step: Dict={step_id:id,name:spec.summary||action,action}
  const params=Object.fromEntries(spec.args.filter(a=>a.default!==undefined).map(a=>[a.name,clone(a.default)]))
  if (Object.keys(params).length) step.params=params
  // Don't silently run a primitive forever merely because its title mentions a camera.
  const text=editDocument(parsed,doc=>doc.addIn([...parsed.paths[task],'steps'],step))
  return {text,id}
}
export function duplicateStep(parsed: Parsed, task: number, id: string): { text: string; id: string } {
  assertEditable(parsed,task)
  const steps: Dict[]=parsed.tasks[task].steps
  const source=steps.find(s=>s.step_id===id)
  if (!source) throw new Error('未找到步骤')
  if (source.action==='R2R.Core.OperationPipeline') throw new Error('不自动复制控制器，以免重复派发；请在 YAML 明确配置新的 channel。')
  if (steps.length>=250) throw new Error('最多250个步骤')
  const next=newId('step',steps.map(s=>s.step_id))
  const step=clone(source);step.step_id=next;step.name=(source.name||catalog.get(source.action)?.summary||id)+' 副本';delete step.waits;delete step.outputs
  return {id:next,text:editDocument(parsed,doc=>doc.addIn([...parsed.paths[task],'steps'],step))}
}
export function deleteStep(parsed: Parsed, task: number, id: string): string {
  assertEditable(parsed,task)
  const steps: Dict[]=parsed.tasks[task].steps,source=steps.find(s=>s.step_id===id)
  const tunnels=new Set(bindings(source?.outputs).map(b=>b.tunnel))
  for(const s of steps.filter(s=>s.step_id!==id)) {
    if(deps(s.waits?.start).includes(id))throw new Error(`请先移除 ${s.step_id} 对此步骤的依赖`)
    if([...bindings(s.inputs),...bindings(s.milestone?.inputs),...bindings(s.milestone?.context_inputs)].some(b=>tunnels.has(b.tunnel))) throw new Error(`请先断开 ${s.step_id} 的数据输入`)
    if(s.action==='R2R.Core.OperationPipeline' && s.params?.steps?.some((v:any)=>v===id||v?.step_id===id||v?.milestone===id))throw new Error('请先从常驻操作序列中移除此引用')
  }
  return editDocument(parsed,doc=>{doc.deleteIn(stepPath(parsed,task,id))})
}
export function connectSteps(parsed: Parsed, task: number, c: Connection): string {
  assertEditable(parsed,task)
  const steps: Dict[]=parsed.tasks[task].steps
  const source=steps.find(s=>s.step_id===c.source),target=steps.find(s=>s.step_id===c.target)
  if(!source||!target||!c.sourceHandle||!c.targetHandle)throw new Error('请连接明确的输出端口与输入端口')
  if(c.source===c.target)throw new Error('MVP 不支持步骤自身连线；请在 YAML 中明确反馈语义。')
  if(c.sourceHandle==='exec:out'&&c.targetHandle==='exec:in') {
    const existing=deps(target.waits?.start)
    if(existing.includes(source.step_id))throw new Error('此执行依赖已存在')
    if(target.waits?.start!==undefined)throw new Error('此步骤已有前置条件。请在属性中明确编辑 AND/OR，避免自动改变逻辑。')
    const tentative=clone(steps);tentative.find(s=>s.step_id===target.step_id)!.waits={start:source.step_id}
    if(hasCycle(tentative))throw new Error('此连接会形成执行环')
    return setField(parsed,task,target.step_id,['waits','start'],source.step_id)
  }
  if(!c.sourceHandle.startsWith('out:'))throw new Error('只能从数据输出端口连接')
  const outName=c.sourceHandle.slice(4)
  const sourceSpec=catalog.get(source.action)
  const out=sourceSpec?.outputs.find(p=>p.name===outName)
  const mode=c.targetHandle.startsWith('in:')?'input':c.targetHandle==='milestone:image'?'image':c.targetHandle==='milestone:goal'?'goal':null
  if(!mode)throw new Error('执行引脚与数据引脚不能混接')
  const portName=mode==='input'?c.targetHandle.slice(3):mode
  const targetSpec=catalog.get(target.action)
  const input=mode==='input'?targetSpec?.inputs.find(p=>p.name===portName):{name:portName,method:'stream'}
  if(!sourceSpec?.declared||!out||!input||!targetSpec?.declared)throw new Error('端口 spec 未解析，不能猜测兼容性')
  if((out.method||'stream')!==(input.method||'stream'))throw new Error('Stream 与 RPC/Blob 端口不能相连')
  if(mode==='image'&&source.background!==true)throw new Error('Milestone 图像需来自常驻生产者')
  const path=mode==='input'?['inputs',portName]:mode==='image'?['milestone','inputs','image']:['milestone','context_inputs','goal']
  let old:any=target;for(const k of path)old=old?.[k]
  if(old!==undefined)throw new Error('输入已连接；请先选中原连线并断开')
  let tunnel=source.outputs?.[outName]
  if(!tunnel) {
    const used=new Set(steps.flatMap(s=>bindings(s.outputs).map(b=>b.tunnel)))
    tunnel=newId('tunnel',used)
  }
  return editDocument(parsed,doc=>{
    doc.setIn([...stepPath(parsed,task,source.step_id),'outputs',outName],tunnel)
    doc.setIn([...stepPath(parsed,task,target.step_id),...path],tunnel)
  })
}
export function disconnect(parsed: Parsed, task: number, edge: Dict): string {
  assertEditable(parsed,task)
  if(edge.kind==='operation')throw new Error('操作顺序需在 coordinator 的序列字段中编辑，不是普通依赖线')
  if(edge.kind==='dependency') {
    const s=parsed.tasks[task].steps.find((s:Dict)=>s.step_id===edge.target)
    if(typeof s?.waits?.start!=='string')throw new Error('组合条件请在属性中显式编辑，不自动简化 AND/OR')
    return removeField(parsed,task,edge.target,['waits','start'])
  }
  return removeField(parsed,task,edge.target,edge.path)
}
