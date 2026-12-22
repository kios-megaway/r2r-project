import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { parse } from 'yaml'
import { canvasScopes } from '../src/domain/canvas070'
import { flowVisibility070, process070, resources070, arbitrationRoutes070, bindingLabel070 } from '../src/domain/workspace070'
import type { Dict } from '../src/domain/types'
const reception=()=>parse(readFileSync('public/examples/reception.yaml','utf8')).tasks[0]
const graph=(task:Dict,key='task')=>process070(task,canvasScopes(task).find(s=>s.key===key)!,{},[])
describe('workflow and resource separation',()=>{
 it('shows only six business objects and five intent links at the reception overview',()=>{
  const task=reception(),before=JSON.stringify(task),g=graph(task)
  expect(g.nodes.map(n=>n.id)).toEqual(['@arbitration','welcome','drink','company_intro','tour','goodbye'])
  expect(g.edges).toHaveLength(5)
  expect(g.edges.every(e=>e.data?.kind==='intent')).toBe(true)
  expect(g.nodes.every(n=>n.data.compact)).toBe(true)
  expect(JSON.stringify(task)).toBe(before)
 })
 it('keeps authored steps visible without rendering declarations as executable steps',()=>{
  const task=reception()
  for(const scope of canvasScopes(task)){
   const g=graph(task,scope.key),ids=new Set(g.nodes.map(n=>n.id))
   expect(g.nodes.every(n=>!['source','service'].includes(n.data.kind))).toBe(true)
   expect(g.edges.every(e=>ids.has(e.source)&&ids.has(e.target))).toBe(true)
   expect(g.edges.filter(e=>e.data?.kind==='entry').every(e=>e.target==='@implementation')).toBe(true)
  }
 })
 it('preserves independent roots and does not change event timing to simplify the graph',()=>{
  const task={id:'a',data_sources:{speech:{type:'speech'}},steps:[{step_id:'first',action:'P',params:{text:{from:'sources.speech.data.text'}}},{step_id:'second',action:'P'}]},g=graph(task)
  expect(g.nodes.filter(n=>n.type==='step070').map(n=>n.id).sort()).toEqual(['first','second'])
  expect(g.edges.filter(e=>e.source==='@entry')).toEqual([])
  expect(g.edges.some(e=>e.source==='first'&&e.target==='second')).toBe(false)
 })
 it('makes loop waiting local while preserving its exact resource consumer',()=>{
  const task=reception(),g=graph(task)
  expect(g.edges.some(e=>e.label==='等待新事件')).toBe(false)
  const speech=resources070(task).find(r=>r.id==='visitor_speech')!
  expect(speech.uses.some(u=>u.role==='触发判断'&&u.path.join('.')==='arbitration')).toBe(true)
  expect(speech.uses.some(u=>u.role==='循环等待'&&u.path.join('.')==='steps.1.steps.0')).toBe(true)
  expect(speech.uses.some(u=>u.role==='循环等待'&&u.path.join('.')==='steps.1')).toBe(false)
 })
 it('separates arbiter preparation from its decision and routing contract',()=>{
  const task=reception(),scope=canvasScopes(task).find(s=>s.kind==='arbitration')!,g=graph(task,scope.key)
  expect(g.nodes.some(n=>n.id==='@implementation')).toBe(false)
  expect(g.nodes.filter(n=>n.type==='step070').map(n=>n.id)).toEqual(['capture','filter'])
  expect(arbitrationRoutes070(task,scope).map(r=>r.step.on_intent)).toEqual([['welcome'],['drink'],['company_intro'],['tour'],['goodbye']])
 })
 it('indexes producer and consumers without lifting them into the workflow',()=>{
  const resources=resources070(reception()),speech=resources.find(r=>r.id==='visitor_speech')!,asr=resources.find(r=>r.id==='asr')!
  expect(speech.producer?.path).toEqual(['services','asr'])
  expect(asr.uses.some(u=>u.role==='发布数据'&&u.label==='visitor_speech')).toBe(true)
  expect(resources.find(r=>r.id==='audio_segments')!.uses.some(u=>u.role==='触发服务')).toBe(true)
  expect(resources.find(r=>r.id==='vla')!.uses.filter(u=>u.role==='调用').length).toBeGreaterThan(1)
 })
 it('keeps local sources and service definitions distinct when names shadow',()=>{
  const task={id:'shadow',services:{model:{primitive:'Outer'}},data_sources:{frame:{type:'outer'}},steps:[{step_id:'inner',services:{model:{primitive:'Inner'}},data_sources:{frame:{type:'inner'}},steps:[{step_id:'infer',service:'model',request:{image:{from:'sources.frame.data.image'}}}]}]}
  const resources=resources070(task)
  const frames=resources.filter(r=>r.id==='frame'),models=resources.filter(r=>r.id==='model')
  expect(frames[0]!.uses).toEqual([]);expect(frames[1]!.uses).toHaveLength(1)
  expect(models[0]!.uses).toEqual([]);expect(models[1]!.uses).toHaveLength(1)
 })
 it('keeps empty intent groups connected for top-down construction',()=>{
  const task={id:'draft',arbitration:{primitive:'Rule',event_sources:[]},steps:[{step_id:'drink',on_intent:['drink'],steps:[]}]},g=graph(task)
  expect(g.nodes.map(n=>n.id)).toEqual(['@arbitration','drink'])
  expect(g.edges).toHaveLength(1)
 })
 it('scope input wires show actual field bindings and never activate unrelated roots',()=>{
  const task=reception(),g=graph(task,'task/step:drink')
  expect(g.edges.filter(e=>e.source==='@entry').map(e=>e.target)).toEqual(['plan'])
  expect(g.edges.some(e=>e.data?.kind==='context')).toBe(false)
  expect(g.nodes.find(n=>n.id==='plan')!.data.inputBindings).toEqual([{name:'request.slots',source:'当前意图参数'}])
  expect(g.nodes.find(n=>n.id==='choose')!.data.inputBindings).toEqual([])
 })
 it('mock service graphs have distinct implementations and actual input/result dependencies',()=>{
  const task=reception()
  expect(task.services.dialogue.steps.map((s:Dict)=>s.service||s.action)).toEqual(['R2R.Mock.Reception.Dialogue','speaker'])
  expect(task.services.vla.steps.map((s:Dict)=>s.service||s.action)).toEqual(['camera','R2R.Mock.Reception.JointRead','R2R.Mock.Reception.VLA'])
  expect(task.services.robot.steps.map((s:Dict)=>s.service||s.action)).toEqual(['R2R.Mock.Reception.Command','R2R.Mock.Reception.Controller'])
  expect(task.services.navigation.steps.at(-1).devices).toEqual(['robot01.base'])
  expect(graph(task,'task/service:vla').edges.some(e=>e.source==='joints'&&e.target==='infer')).toBe(true)
  expect(task.services.asr.steps[1].action).toBe('R2R.Mock.Reception.AudioPrepare')
 })
 it('shows human input labels while preserving the actual binding',()=>{
  expect(bindingLabel070({from:'steps.capture.result.image'})).toBe('步骤 capture / image')
  expect(bindingLabel070({from:'event.data.text'})).toBe('本次事件 / text')
  expect(bindingLabel070({from:'sources.frame.data.image'})).toBe('数据通道 frame / image')
 })
})

it('VLA sensors use framework batch context and join at inference without a bookkeeping node',()=>{
 const task=reception()
 const scope=canvasScopes(task).find(s=>s.key==='task/service:vla')!,g=process070(task,scope,{},[],true)
 expect(g.nodes.some(n=>n.id==='sample')).toBe(false)
 expect(g.edges.some(e=>e.source==='capture'&&e.target==='joints')).toBe(false)
 expect(g.edges.some(e=>e.source==='joints'&&e.target==='capture')).toBe(false)
 for(const source of ['capture','joints'])expect(g.edges.some(e=>e.source===source&&e.target==='infer')).toBe(true)
 const control=flowVisibility070(g,false,true),data=flowVisibility070(g,true,false)
 expect(control.nodes.map(n=>n.id)).toEqual(g.nodes.map(n=>n.id))
 expect(control.edges.filter(e=>e.source==='@entry').map(e=>e.target)).toEqual([])
 expect(data.edges.every(e=>e.data?.kind==='reference'||e.data?.kind==='result')).toBe(true)
 expect(data.edges.filter(e=>e.source==='@entry').every(e=>e.target==='infer'&&e.data?.kind==='reference')).toBe(true)
 expect(flowVisibility070(g,false,false).edges).toEqual([])
})

it('primitive event service shows its trigger and publication in the resource view',()=>{
 const task={id:'events',data_sources:{audio:{type:'audio'},text:{type:'text'}},
  services:{asr:{primitive:'R2R.Mock.Reception.ASR',on_event:{trigger:'audio',request:{audio:{from:'sources.audio.data'}}},publish:{source:'text'}}},steps:[]}
 const resources=resources070(task)
 expect(resources.find(r=>r.id==='audio')!.uses.some(u=>u.role==='触发服务')).toBe(true)
 expect(resources.find(r=>r.id==='text')!.producer?.label).toBe('asr')
})
