import { parseDocument, isAlias, visit } from 'yaml'
import type { Dict, Layout, Position } from './types'
export const emptyLayout=():Layout=>({version:1,tasks:{}})
export function parseLayout(text:string):Layout {
  if(new TextEncoder().encode(text).length>1024*1024)throw new Error('布局文件超过 1 MiB')
  const doc=parseDocument(text,{uniqueKeys:true})
  if(doc.errors.length)throw new Error(doc.errors[0].message)
  visit(doc,(_key,node,path)=>{if(isAlias(node)||(node as any)?.anchor||(node as any)?.tag||path.length>30)throw new Error('布局不支持高级 YAML 结构')})
  const data=doc.toJS({maxAliasCount:0})
  if(data?.version!==1||!data.tasks||typeof data.tasks!=='object'||Array.isArray(data.tasks))throw new Error('不是 Studio v1 布局文件')
  const result=emptyLayout()
  for(const [task,views] of Object.entries(data.tasks)) {
    if(task==='__proto__'||task==='constructor'||task==='prototype'||!views||typeof views!=='object')throw new Error('布局任务名/视图无效')
    const validated:Record<string,Record<string,Position>>={}
    for(const [view,nodes] of Object.entries(views as Dict)) {
      if(!['resources','execution'].includes(view)||!nodes||typeof nodes!=='object'||Array.isArray(nodes))throw new Error('布局视图无效')
      const positions:Record<string,Position>={}
      for(const [id,pos] of Object.entries(nodes)) {
        if(['__proto__','constructor','prototype'].includes(id)||!pos||typeof pos!=='object')throw new Error('布局节点无效')
        const {x,y}=pos as Position
        if(!Number.isFinite(x)||!Number.isFinite(y)||Math.abs(x)>100000||Math.abs(y)>100000)throw new Error('布局坐标超出范围')
        positions[id]={x,y}
      }
      validated[view]=positions
    }
    result.tasks[task]=validated
  }
  return result
}
