import { MarkerType, type Edge, type Node } from '@vue-flow/core'
import { bindings, deps } from './document'
import { joinMode } from './presentation'
import { catalog, category, title } from './catalog'
import type { Dict, Layout, Port, View } from './types'

export function knownPorts(step: Dict, direction: 'inputs' | 'outputs'): Port[] {
  const spec=catalog.get(step.action)
  const ports=[...(spec?.declared?spec[direction]:[])]
  for(const b of bindings(step[direction])) if(!ports.some(p=>p.name===b.port))ports.push({name:b.port,type:'未知',method:'unknown'})
  return ports
}
export function buildGraph(task: Dict | undefined, view: View, layout: Layout, locked: boolean, selected: string | null): { nodes: Node[]; edges: Edge[] } {
  if(!task)return {nodes:[],edges:[]}
  const steps:Dict[]=task.steps;const ids=new Set(steps.map(s=>s.step_id))
  const positions=layout.tasks[task.id]?.[view]||{}
  const ranks=new Map<string,number>();const visiting=new Set<string>()
  const rank=(s:Dict):number=>{
    if(ranks.has(s.step_id))return ranks.get(s.step_id)!
    if(visiting.has(s.step_id))return 0
    visiting.add(s.step_id)
    const parents=deps(s.waits?.start).map(id=>steps.find(s=>s.step_id===id)).filter(Boolean) as Dict[]
    const r=parents.length?Math.min(12,Math.max(...parents.map(rank))+1):0
    visiting.delete(s.step_id);ranks.set(s.step_id,r);return r
  }
  for(const s of steps)rank(s)
  const coordinators=steps.filter(s=>s.action==='R2R.Core.OperationPipeline')
  if (Array.isArray(task.operations?.steps)) coordinators.push({step_id:'r2r_task_service',params:{steps:task.operations.steps}})
  const operationEdges:Edge[]=[]
  const sequenceRanks=new Map<string,number>()
  for(const c of coordinators) {
    let previous:string|undefined
    for(const entry of Array.isArray(c.params?.steps)?c.params.steps:[]) {
      const id=typeof entry==='string'?entry:entry?.step_id
      const verifier=typeof entry==='object'?entry?.milestone:undefined
      for(const next of [id,verifier].filter(x=>typeof x==='string'&&ids.has(x))) {
        sequenceRanks.set(next,sequenceRanks.size)
        if(previous) operationEdges.push({id:`op:${c.step_id}:${previous}:${next}`,source:previous,target:next,
          sourceHandle:'op:out',targetHandle:'op:in',label:next===verifier?'操作完成 → 校验':catalog.get(steps.find(s=>s.step_id===previous)?.action)?.id==='R2R.VLM.ResidentMilestone'?'PASS':'结果通过',
          type:'smoothstep',style:{stroke:'#dcb5ff',strokeWidth:2},markerEnd:MarkerType.ArrowClosed,
          data:{kind:'operation',target:next,coordinator:c.step_id}})
        previous=next
      }
    }
  }
  const rows=new Map<number,number>()
  const nodes:Node[]=steps.map((s,index)=>{
    const spec=catalog.get(s.action)
    let r=ranks.get(s.step_id)||0
    if(view==='execution'&&coordinators.length)r=sequenceRanks.has(s.step_id)?sequenceRanks.get(s.step_id)!+1:0
    const row=rows.get(r)||0;rows.set(r,row+1)
    return {id:s.step_id,type:'primitive',selected:selected===s.step_id,draggable:true,
      position:positions[s.step_id]||{x:60+r*340,y:65+row*420},
      data:{step:s,spec,title:s.name|| (s.foreach?'有界循环 collect':s.action==='R2R.FC.Joint.Control'&&s.params?.control_mode==='stream'?'关节命令执行':title(s.action||'未知原语')),category:s.foreach?'编排':category(s.action||''),
        inputs:knownPorts(s,'inputs'),outputs:knownPorts(s,'outputs'),view,locked,
        operationView:view==='execution'&&coordinators.length>0,
        autoResident:Array.isArray(task.operations?.steps)&&sequenceRanks.has(s.step_id),
        joinMode:joinMode(s.waits?.start),index:index+1,selected:selected===s.step_id}}
  })
  const edges:Edge[]=[]
  const output=new Map<string,{id:string;port:Port}[]>()
  for(const s of steps)for(const b of bindings(s.outputs))output.set(b.tunnel,[...(output.get(b.tunnel)||[]),{id:s.step_id,port:knownPorts(s,'outputs').find(p=>p.name===b.port)!}])
  const connectData=(s:Dict,port:string,tunnel:string,path:string[],targetHandle:string)=>{
    for(const src of output.get(tunnel)||[]) {
      const rpc=src.port?.method==='rpc'
      const color=src.port.name==='commands'?'#edb56c':src.port.name==='feedback'?'#83b8eb':targetHandle.startsWith('milestone')?'#b299ed':rpc?'#e8b269':port==='goal'||port==='requests'?'#ba9fe4':'#5ac9bd'
      edges.push({id:`data:${src.id}:${src.port.name}:${s.step_id}:${targetHandle}`,source:src.id,target:s.step_id,
        sourceHandle:'out:'+src.port.name,targetHandle,label:tunnel,type:'default',
        style:{stroke:color,strokeWidth:1.6,strokeDasharray:rpc?'5 4':undefined},markerEnd:MarkerType.ArrowClosed,
        data:{kind:'data',target:s.step_id,path,tunnel}})
    }
  }
  if(view==='resources') {
    for(const s of steps) {
      for(const b of bindings(s.inputs))connectData(s,b.port,b.tunnel,['inputs',b.port],'in:'+b.port)
      if(s.milestone?.enabled!==false) {
        if(s.milestone?.inputs?.image)connectData(s,'image',s.milestone.inputs.image,['milestone','inputs','image'],'milestone:image')
        if(s.milestone?.context_inputs?.goal)connectData(s,'goal',s.milestone.context_inputs.goal,['milestone','context_inputs','goal'],'milestone:goal')
      }
    }
  } else if(coordinators.length) edges.push(...operationEdges)
  else {
    for(const s of steps)for(const dep of deps(s.waits?.start))if(ids.has(dep)) {
      const parent=steps.find(s=>s.step_id===dep)
      edges.push({id:`dep:${dep}:${s.step_id}`,source:dep,target:s.step_id,sourceHandle:'exec:out',targetHandle:'exec:in',
        label:(joinMode(s.waits?.start)?joinMode(s.waits.start)+' · ':'')+(parent?.background?'等待启动':parent?.milestone?.enabled!==false&&parent?.milestone?'校验后完成':'成功'),type:'smoothstep',
        style:{stroke:parent?.background?'#e8b269':'#bccbdd',strokeWidth:2},markerEnd:MarkerType.ArrowClosed,
        data:{kind:'dependency',target:s.step_id,source:dep}})
    }
  }
  return {nodes,edges}
}
