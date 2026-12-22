import { describe, expect, it } from 'vitest'
import { documentChoices070, intentChoices070, parameterError070, parameterSchema070, parameterType070, resultHints070 } from '../src/domain/parameters070'
import { scopes, referenceOptions, schemaReferencePaths070 } from '../src/domain/task070'

describe('contract based parameter choices',()=>{
 it('normalizes the types used by primitive specs',()=>{
  expect(['bool','int','float','dict','list','string'].map(parameterType070)).toEqual(['boolean','integer','number','object','array','string'])
 })
 it('merges initialization hints with request properties and preserves enum values and nested schemas',()=>{
  const schema={additionalProperties:false,properties:{mode:{type:'string',enum:['true','false']},config:{type:'object',properties:{ready:{type:'boolean'}}}}}
  const result=parameterSchema070(schema,[{name:'report_path',type:'string'},{name:'mode',type:'string',enum:['legacy']}])
  expect(result.properties.mode.enum).toEqual(['true','false'])
  expect(result.properties.config).toEqual(schema.properties.config)
  expect(result.properties.report_path.type).toBe('string')
  expect(schema.properties).not.toHaveProperty('report_path')
 })
 it('checks literals against declared types while preserving reference bindings',()=>{
  expect(parameterError070(false,{type:'bool'},'ready')).toBeUndefined()
  expect(parameterError070('${steps.check.result.ready}',{type:'boolean'},'ready')).toBeUndefined()
  expect(parameterError070('$${steps.check.result.ready}',{type:'boolean'},'ready')).toContain('boolean')
  expect(parameterError070('false',{type:'boolean'},'ready')).toContain('boolean')
  expect(parameterError070(1.2,{type:'int'},'count')).toContain('int')
  expect(parameterError070({from:'steps.check.result.ready',default:false},{type:'bool'},'ready')).toBeUndefined()
  expect(parameterError070('true',{enum:[true,false]},'mode')).toContain('选择')
 })
 it('validates nested objects and arrays without mutating extensions or falsy values',()=>{
  const schema={type:'object',required:['ready'],additionalProperties:false,properties:{ready:{type:'boolean'},items:{type:'array',items:{type:'string',enum:['a','b']}}}}
  const value={ready:false,items:['a','b']}
  expect(parameterError070(value,schema,'config')).toBeUndefined()
  expect(parameterError070({...value,items:['z']},schema,'config')).toContain('config.items[0]')
  expect(parameterError070({items:[]},schema,'config')).toContain('ready')
  expect(parameterError070({...value,unknown:1},schema,'config')).toContain('unknown')
  expect(value).toEqual({ready:false,items:['a','b']})
 })
 it('offers only actual document device, type, node and CPU values and keeps imported identities',()=>{
  const tasks=[{id:'a',data_sources:{speech:{type:'speech.final'}},services:{s:{primitive:'P',requirements:{uuid:'worker_1',profile:'fast'},cpu_exclude:[0,2]}},steps:[{step_id:'run',devices:['robot01.arm'],requirements:{type:'Humanoid'},cpu_cores:[2,3],steps:[]}]},{id:'b',steps:[{step_id:'other',devices:['robot01.arm','robot02.base'],requirements:{type:'Humanoid'},cpu_cores:[7]}]}]
  const before=JSON.stringify(tasks),choices=documentChoices070(tasks)
  expect(choices.devices).toEqual(['robot01.arm','robot02.base'])
  expect(choices.requirements).toEqual({uuid:['worker_1'],profile:['fast'],type:['Humanoid']})
  expect(choices.cores).toEqual([0,2,3,7]);expect(choices.types).toEqual(['speech.final'])
  expect(JSON.stringify(tasks)).toBe(before)
 })
 it('keeps intent choices local to their own arbiter scope',()=>{
  const task={id:'a',finish_when:{intent:'goodbye'},steps:[{step_id:'drink',on_intent:['drink'],steps:[{step_id:'inner',on_intent:['private'],steps:[]}]}]}
  expect(intentChoices070(scopes(task)[0]!)).toEqual(['drink','goodbye'])
 })
 it('infers public result types through nested finite groups',()=>{
  const task={id:'typed',steps:[{step_id:'outer',steps:[{step_id:'inner',steps:[{step_id:'literal',result:{ready:false}}],result:{ready:{from:'steps.literal.result.ready'}}}],result:{ready:{from:'steps.inner.result.ready'}}}]}
  expect(resultHints070(task,scopes(task)[0]!,task.steps[0]!)).toEqual([{name:'ready',type:'boolean'}])
 })
 it('offers nested schema paths and whole objects in one tree',()=>{
  const schema={type:'object',properties:{config:{type:'object',properties:{language:{type:'string'}}}}}
  expect(schemaReferencePaths070(schema,'request')).toEqual(['request','request.config','request.config.language'])
  const task={id:'nested',services:{s:{request_schema:schema,steps:[]}},data_sources:{frame:{type:'frame',schema}},steps:[]}
  expect(referenceOptions(task,scopes(task).find(s=>s.kind==='service')!)).toEqual(expect.arrayContaining(['request.config.language','data_sources.frame.config.language']))
 })
 it('does not infer field names from arbitrary prompt or business strings',()=>{
  expect(documentChoices070([{id:'a',steps:[{step_id:'llm',params:{prompt:'robot99.arm'},requirements:{custom:'anything'}}]}]).devices).toEqual([])
 })
})

it('expands same-name intent shorthand only for presentation',()=>{
 const task={id:'compact',steps:[{step_id:'drink',on_intent:true,steps:[]},{step_id:'tour',on_intent:['guide','visit'],steps:[]}]}
 expect(intentChoices070(scopes(task)[0]!)).toEqual(['drink','guide','visit'])
 expect(task.steps[0]!.on_intent).toBe(true)
})
