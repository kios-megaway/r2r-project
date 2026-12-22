import { catalog } from './catalog'
import { referencePath070, inherited, intentNames070, scopes, type Scope } from './task070'
import type { Arg, Dict } from './types'

export function parameterType070(type?:string):string {
 return ({bool:'boolean',int:'integer',float:'number',double:'number',str:'string',dict:'object',list:'array'} as Record<string,string>)[type||'']||type||'any'
}
export function parameterSchema070(schema:Dict|undefined,hints:Arg[]=[]):Dict {
 const properties:Dict={}
 for(const hint of hints)properties[hint.name]={...hint,type:parameterType070(hint.type),description:hint.summary}
 return {...schema,properties:{...properties,...schema?.properties}}
}
/** Validate simple declared types without evaluating references or dropping extension schemas. */
export function parameterError070(value:any,schema:Dict|undefined,path:string):string|undefined {
 if(!schema || referencePath070(value))return
 if(value&&typeof value==='object'&&(typeof value.from==='string'||typeof value.$ref==='string'))return
 const type=parameterType070(schema.type)
 if(schema.enum&&!schema.enum.some((v:any)=>JSON.stringify(v)===JSON.stringify(value)))return path+'：请选择列出的选项'
 if(type==='boolean'&&typeof value!=='boolean'||type==='string'&&typeof value!=='string'||type==='number'&&(typeof value!=='number'||!Number.isFinite(value))||type==='integer'&&!Number.isSafeInteger(value)||type==='object'&&(!value||typeof value!=='object'||Array.isArray(value))||type==='array'&&!Array.isArray(value))return path+'：值与声明类型 '+type+' 不一致'
 if(type==='object'){
  for(const key of schema.required||[])if(!Object.hasOwn(value,key)&&schema.properties?.[key]?.default===undefined)return path+'：请填写必填字段 '+key
  for(const [key,v] of Object.entries(value)){if(schema.additionalProperties===false&&!Object.hasOwn(schema.properties||{},key))return path+'：接口未声明字段 '+key;const error=parameterError070(v,schema.properties?.[key],path+'.'+key);if(error)return error}
 }
 if(type==='array'&&schema.items)for(const [i,v] of value.entries()){const error=parameterError070(v,schema.items,path+'['+i+']');if(error)return error}
}
/** Candidates come only from the opened document; they do not claim online availability. */
export function documentChoices070(tasks:Dict[]) {
 const devices=new Set<string>(),types=new Set<string>(),cores=new Set<number>(),requirements:Record<string,string[]>={}
 for(const task of tasks)for(const scope of scopes(task)){
  for(const source of Object.values({...scope.value.data_sources,...scope.value.event_sources}) as Dict[])if(typeof source.type==='string')types.add(source.type)
  for(const value of [scope.value,...(scope.value.steps||[]),...Object.values(scope.value.services||{})] as Dict[]){
   for(const device of value.devices||[])if(typeof device==='string')devices.add(device)
   for(const core of [...(value.cpu_cores||[]),...(value.cpu_exclude||[])])if(Number.isSafeInteger(core)&&core>=0)cores.add(core)
   for(const [key,v] of Object.entries(value.requirements||{})){requirements[key]||=[];if(typeof v==='string')requirements[key]=[...new Set([...requirements[key]!,v])]}
  }
 }
 return {devices:[...devices].sort(),types:[...types].sort(),cores:[...cores].sort((a,b)=>a-b),requirements}
}
export function intentChoices070(scope:Scope):string[] {
 return [...new Set<string>((scope.value.steps||[]).flatMap((s:Dict)=>intentNames070(s)).concat(scope.value.finish_when?.intent||[]))]
}
/** Infer a group's public channel from its mapping, never expose private grandchildren. */
export function resultHints070(task:Dict,scope:Scope,step:Dict,depth=0):Arg[] {
 if(depth>12)return []
 const service=inherited(task,scope,'services')[step.service],spec=catalog.get(step.action||step.primitive||service?.primitive)
 const result=step.result||service?.result,body=step.steps?step:service?.steps?service:undefined
 const hints:Arg[]=(step.result_channels||service?.result_channels||spec?.resultChannels||[]).map((p:Arg)=>({...p,summary:p.summary}))
 for(const [name,value] of Object.entries(result||{})){
  if(hints.some(h=>h.name===name))continue
  let definition:Partial<Arg>={type:'any'}
  const ref=referencePath070(value),match=typeof ref==='string'?/^steps\.([^.]+)\.result\.([^.]+)$/.exec(ref):undefined
  if(match&&body){const child=(body.steps||[]).find((s:Dict)=>s.step_id===match[1]);if(child)definition=resultHints070(task,scopes(task).find(s=>s.value===body)||{...scope,value:body},child,depth+1).find(h=>h.name===match[2])||{type:'any'}}
  else if(!ref)definition={type:Array.isArray(value)?'array':value===null?'any':typeof value==='object'?'object':typeof value}
  hints.push({...definition,name})
 }
 return hints
}
