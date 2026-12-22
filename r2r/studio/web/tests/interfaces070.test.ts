import { describe, expect, it } from 'vitest'
import { scopeInterface070 } from '../src/domain/interfaces070'
import { canvasScopes } from '../src/domain/canvas070'
import { catalog } from '../src/domain/catalog'

describe('recursive scope interface docks',()=>{
 it('keeps declared unused inputs and outputs without creating bindings or exporting internals',()=>{
  const task={id:'demo',services:{s:{request_schema:{properties:{goal:{type:'string'}}},steps:[{step_id:'inner',result:{temporary:42}}],result:{done:true}}},steps:[]}
  const scope=canvasScopes(task).find(s=>s.kind==='service')!,before=JSON.stringify(task)
  const result=scopeInterface070(task,scope)
  expect(result.inputs).toEqual([{name:'goal',path:'request.goal',declared:true}])
  expect(result.outputs.map(p=>p.name)).toEqual(['done'])
  expect(result.candidates.map(p=>p.path)).toContain('steps.inner.result.temporary')
  expect(JSON.stringify(task)).toBe(before)
 })
 it('discovers this level of input bindings and passthrough outputs while respecting nested scope namespaces',()=>{
  const task={id:'demo',graph_version:2,steps:[{step_id:'outer',context:{text:'hello'},steps:[{step_id:'nested',context:{source:{from:'context.new_field'}},steps:[{step_id:'reader',params:{text:{from:'context.private_field'}}}]}],result:{text:{from:'context.text'}}}]}
  const scope=canvasScopes(task).find(s=>s.key==='task/step:outer')!
  expect(scopeInterface070(task,scope).inputs).toEqual([{name:'text',path:'context.text',declared:true},{name:'new_field',path:'context.new_field',declared:false}])
  expect(scopeInterface070(task,scope).outputs.map(p=>p.name)).toEqual(['text'])
 })
 it('uses only the selected scopes output contract and keeps same-named internal candidates distinguishable',()=>{
  const task={id:'demo',steps:[{step_id:'outer',steps:[{step_id:'a',name:'第一步',result:{text:'a'}},{step_id:'b',name:'第二步',result:{text:'b'}}],result:{final:{from:'steps.a.result.text'}}}]}
  const scope=canvasScopes(task).find(s=>s.kind==='group')!,result=scopeInterface070(task,scope)
  expect(result.outputs.map(p=>p.name)).toEqual(['final'])
  expect(result.candidates.map(p=>p.label)).toEqual(['第一步（a） · text','第二步（b） · text'])
 })
 it('exposes arbiter prepared inputs and event references without exporting its internal intermediate channels',()=>{
  const task={id:'demo',arbitration:{primitive:'Rule',steps:[{step_id:'prepare',params:{text:{from:'event.data.text'}}}],inputs:{speech:{from:'steps.prepare.result.text'}}},steps:[]}
  const result=scopeInterface070(task,canvasScopes(task).find(s=>s.kind==='arbitration')!)
  expect(result.inputs.map(p=>p.path)).toEqual(['event.data.text'])
  expect(result.outputs.map(p=>p.name)).toEqual(['speech'])
 })
 it('reads primitive service inputs and outputs from their existing contract',()=>{
  const spec=[...catalog.values()].find(s=>s.requestSchema&&s.resultChannels?.length)!
  const task={id:'demo',services:{s:{primitive:spec.id}},steps:[]},scope=canvasScopes(task).find(s=>s.kind==='service')!
  expect(scopeInterface070(task,scope).outputs.map(p=>p.name)).toEqual(spec.resultChannels!.map(p=>p.name))
  expect(scopeInterface070(task,scope).inputs.map(p=>p.path)).toEqual(Object.keys(spec.requestSchema!.properties).map(key=>'request.'+key))
 })
})

describe('formal contracts survive recursive encapsulation',()=>{
 it('keeps unused default inputs and declared output types on a group',async()=>{
  const {requestHints070,requestSchema070,referenceOptions}=await import('../src/domain/task070')
  const {resultHints070}=await import('../src/domain/parameters070')
  const group={step_id:'wrap',context:{},request_schema:{type:'object',properties:{language:{type:'string',default:'zh'},ready:{type:'boolean'}},required:['ready']},result_channels:[{name:'done',type:'boolean'}],steps:[{step_id:'work',result:{temporary:42}}],result:{done:{from:'steps.work.result.temporary'}}}
  const task={id:'demo',graph_version:2,steps:[group]},all=canvasScopes(task),scope=all.find(s=>s.kind==='group')!,root=all.find(s=>s.kind==='task')!
  expect(scopeInterface070(task,scope).inputs.map(p=>p.path)).toEqual(['context.language','context.ready'])
  expect(requestHints070(task,root,group)).toEqual([{name:'language',type:'string',required:false,default:'zh',summary:''},{name:'ready',type:'boolean',required:true,summary:''}])
  expect(requestSchema070(task,root,group)).toBe(group.request_schema)
  expect(resultHints070(task,root,group)).toEqual([{name:'done',type:'boolean',summary:undefined}])
  expect(referenceOptions(task,scope)).toContain('context.language')
  expect(scopeInterface070(task,scope).outputs.map(p=>p.name)).toEqual(['done'])
 })
})
