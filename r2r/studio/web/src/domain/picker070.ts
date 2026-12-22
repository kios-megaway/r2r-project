export interface PickerNode070 { id:string; label:string; value?:string; children:PickerNode070[] }
export interface PickerRow070 { node:PickerNode070; depth:number }
const roots:Record<string,string>={steps:'步骤输出',sources:'数据源',data_sources:'数据源',request:'本次服务请求',context:'流程输入与意图',event:'触发事件',input:'任务输入',invocation:'调用标识'}
/** One path tree keeps whole-object choices selectable alongside their children. */
export const pickerLabelsKey070='r2r-picker-labels-070'
export function pickerDisplay070(value:string,kind:'reference'|'identifier',labels:Record<string,string>={}):string {
 const parts=value.split('.')
 if(kind==='reference'&&(!['steps','sources','data_sources'].includes(parts[0]!)||parts.length<2))return value
 if(kind==='identifier'&&labels[value])return labels[value]!
 const prefix=kind==='reference'?parts.slice(0,2).join('.'):'steps.'+parts[0]
 const label=labels[prefix],suffix=parts.slice(kind==='reference'?2:1)
 return label?label+(suffix.length?'.'+suffix.join('.'):''):value
}
export function pickerTree070(options:string[],kind:'reference'|'identifier'='reference',labels:Record<string,string>={}):PickerNode070[]{
 const tree:PickerNode070[]=[]
 for(const value of new Set(options)){
  const parts=value.split('.'),root=parts[0]!
  const segments=kind==='reference'?[roots[root]||'其他来源',...(roots[root]?parts.slice(1):parts)]:parts
  let siblings=tree
  const path:string[]=[]
  for(const [index,rawLabel] of segments.entries()){
   const prefix=kind==='reference'?(index===1&&['steps','sources','data_sources'].includes(root)?parts.slice(0,2).join('.'):''):index===0?(labels[root]?root:'steps.'+root):''
   const label=labels[prefix]||rawLabel
   path.push(rawLabel)
   const id=JSON.stringify(path)
   let node=siblings.find(item=>item.id===id)
   if(!node){node={id,label,children:[]};siblings.push(node)}
   if(index===segments.length-1)node.value=value
   siblings=node.children
  }
 }
 return tree
}
/** Search retains ancestors; matching an ancestor includes its complete subtree. */
export function filterPickerTree070(tree:PickerNode070[],query:string):PickerNode070[]{
 const text=query.trim().toLowerCase()
 if(!text)return tree
 return tree.flatMap(node=>{
  if((node.label+' '+(node.value||'')).toLowerCase().includes(text))return [node]
  const children=filterPickerTree070(node.children,text)
  return children.length?[{...node,children}]:[]
 })
}
export function pickerRows070(tree:PickerNode070[],expanded:Set<string>,all=false,depth=1):PickerRow070[]{
 return tree.flatMap(node=>[{node,depth},...((all||expanded.has(node.id))?pickerRows070(node.children,expanded,all,depth+1):[])])
}
export function pickerAncestors070(tree:PickerNode070[],value:string):string[]{
 for(const node of tree){if(node.value===value)return [node.id];const found=pickerAncestors070(node.children,value);if(found.length)return [node.id,...found]}
 return []
}
