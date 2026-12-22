import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { parse } from 'yaml'
import { addStep, connectSteps, deleteStep, disconnect, duplicateStep, removeField, renameStep, setField } from '../src/domain/commands'
import { bindings, deps, hasCycle, localIssues, parseSection, parseTask, taskLock } from '../src/domain/document'
import { buildGraph } from '../src/domain/graph'
import { emptyLayout, parseLayout } from '../src/domain/layout'
const example=(name='fulfillment')=>readFileSync(new URL(`../public/examples/${name}.yaml`,import.meta.url),'utf8')
const sample=()=>parseTask(`# preserve this comment\ntasks:\n  - id: demo\n    extension: future\n    steps:\n      - step_id: source\n        action: R2R.Test.CameraStream\n        background: true\n        params:\n          evidence_dir: /tmp/test\n        outputs:\n          frames: video\n      - step_id: action\n        action: R2R.Test.StreamAction\n        params:\n          evidence_dir: /tmp/test\n          label: "false" # keep string\n        inputs:\n          image: video\n      - step_id: next\n        action: R2R.Test.StreamAction\n        params:\n          evidence_dir: /tmp/test\n`)

describe('safe YAML model and existing fixtures',()=>{
 it('opens all actual examples and retains exact source without an edit',()=>{
  for(const name of ['fulfillment','resident','foreach']){const text=example(name),p=parseTask(text);expect(p.locked).toBeNull();expect(p.text).toBe(text);expect(p.tasks.length).toBe(1)}
 })
 it('projects real camera outputs, action inputs and attached milestone',()=>{
  const p=parseTask(example());expect(localIssues(p,0).filter(i=>i.severity==='error')).toEqual([])
  const graph=buildGraph(p.tasks[0],'resources',emptyLayout(),false,null)
  expect(graph.nodes.length).toBe(10)
  expect(graph.edges.some(e=>e.source==='cameras'&&e.target==='grasp'&&e.targetHandle==='milestone:image')).toBe(true)
  expect(graph.edges.filter(e=>e.source==='cameras'&&e.target==='grasp').length).toBe(4)
 })
 it('keeps foreach read-only, resident chain distinct from DAG',()=>{
  expect(taskLock(parseTask(example('foreach')).tasks[0])).toContain('只读')
  const p=parseTask(example('resident')),g=buildGraph(p.tasks[0],'execution',emptyLayout(),false,null)
  expect(g.edges.map(e=>[e.source,e.target])).toEqual([['pick','verify'],['verify','pack']])
  expect(g.edges.every(e=>e.data.kind==='operation')).toBe(true)
 })
 it('retains comments, field order, quoted strings and unknown fields after local edit',()=>{
  const p=sample();const text=setField(p,0,'action',['params','evidence_dir'],'/tmp/new')
  expect(text).toContain('# preserve this comment');expect(text).toContain('# keep string')
  expect(parse(text).tasks[0].steps[1].params.label).toBe('false')
  expect(parse(text).tasks[0].extension).toBe('future')
  expect(text.indexOf('extension:')).toBeLessThan(text.indexOf('steps:'))
 })
 it('rejects duplicate keys/IDs, aliases, tags, multidoc, deep and oversized inputs without conversion',()=>{
  for(const text of ['tasks: []\ntasks: []','x: &x [1]\ntasks: *x','!!js/function foo','---\ntasks: []\n---\ntasks: []', 'x'.repeat(1024*1024+1)]){
    const p=parseTask(text);expect(p.locked).toBeTruthy();expect(p.text).toBe(text)
  }
  const duplicate=sample().text.replace('step_id: next','step_id: action')
  expect(parseTask(duplicate).locked).toContain('重复步骤')
 })
 it('malformed action remains visible without crashing projection and unsafe IDs are blocked',()=>{
  const p=sample();p.tasks[0].steps[1].action={bad:true}
  expect(()=>buildGraph(p.tasks[0],'resources',emptyLayout(),false,null)).not.toThrow()
  expect(localIssues(p,0).some(i=>i.field==='action'&&i.severity==='error')).toBe(true)
  expect(parseTask(sample().text.replace('id: demo','id: __proto__')).locked).toBeTruthy()
  expect(parseTask(sample().text.replace('step_id: action','step_id: constructor')).locked).toBeTruthy()
 })
 it('parse fields explicitly and reject unsafe/incorrect shapes',()=>{
  expect(parseSection('x: false\nn: 2','object')).toEqual({x:false,n:2})
  for(const text of ['x: 1\nx: 2','x: &x [1]\ny: *x','- no mapping'])expect(()=>parseSection(text,'object')).toThrow()
 })
})

describe('semantic editing',()=>{
 it('adds data consumers by sharing existing tunnel without modifying others',()=>{
  const p=sample();const text=connectSteps(p,0,{source:'source',sourceHandle:'out:frames',target:'next',targetHandle:'in:image'})
  const s=parseTask(text).tasks[0].steps
  expect(s[0].outputs.frames).toBe('video');expect(s[1].inputs.image).toBe('video');expect(s[2].inputs.image).toBe('video')
  expect(s[2].waits).toBeUndefined()
 })
 it('disconnects one input but retains producer/other consumers',()=>{
  const text=disconnect(sample(),0,{kind:'data',target:'action',path:['inputs','image']})
  expect(parseTask(text).tasks[0].steps[0].outputs.frames).toBe('video')
  expect(parseTask(text).tasks[0].steps[1].inputs.image).toBeUndefined()
 })
 it('blocks occupied, method-mismatched and mixed-mode handles',()=>{
  expect(()=>connectSteps(sample(),0,{source:'source',sourceHandle:'out:frames',target:'action',targetHandle:'in:image'})).toThrow('已连接')
  expect(()=>connectSteps(sample(),0,{source:'source',sourceHandle:'exec:out',target:'next',targetHandle:'in:image'})).toThrow()
  const p=sample();p.tasks[0].steps[0].action='R2R.Test.ImageObservation'
  expect(()=>connectSteps(p,0,{source:'source',sourceHandle:'out:frame',target:'next',targetHandle:'in:image'})).toThrow('不能相连')
 })
 it('connects explicit dependencies but blocks cycles and ambiguous multi-predecessor edits',()=>{
  let p=parseTask(connectSteps(sample(),0,{source:'action',sourceHandle:'exec:out',target:'next',targetHandle:'exec:in'}))
  expect(()=>connectSteps(p,0,{source:'next',sourceHandle:'exec:out',target:'action',targetHandle:'exec:in'})).toThrow('执行环')
  expect(()=>connectSteps(p,0,{source:'source',sourceHandle:'exec:out',target:'next',targetHandle:'exec:in'})).toThrow('前置条件')
 })
 it('renames exact dependency and operation refs, never arbitrary parameter strings',()=>{
  const p=parseTask(setField(sample(),0,'next',['waits','start'],'action'))
  const next=parseTask(renameStep(p,0,'action','renamed')).tasks[0].steps
  expect(next[2].waits.start).toBe('renamed');expect(next[1].params.label).toBe('false')
  const r=parseTask(example('resident'));const changed=parseTask(renameStep(r,0,'verify','quality')).tasks[0].steps
  expect(changed.find((s:any)=>s.step_id==='coordinator').params.steps[0].milestone).toBe('quality')
 })
 it('protects references during delete and does not duplicate outputs/dependencies',()=>{
  expect(()=>deleteStep(sample(),0,'source')).toThrow('数据输入')
  const dup=duplicateStep(sample(),0,'source'),steps=parseTask(dup.text).tasks[0].steps
  expect(steps.at(-1).outputs).toBeUndefined();expect(steps.at(-1).waits).toBeUndefined()
  expect(dup.id).toMatch(/^step_[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/)
  const added=addStep(sample(),0,'R2R.FC.Joint.Read');expect(parseTask(added.text).tasks[0].steps.at(-1).params.rate_hz).toBe(50)
 })
 it('unsupported control structures cannot be edited by graph commands',()=>{
  const p=parseTask(example('foreach'));expect(()=>addStep(p,0,'R2R.FC.Joint.Read')).toThrow('只读')
 })
 it('checks data and lifecycle compatibility rather than faking a runnable task',()=>{
  const p=parseTask(example());p.tasks[0].steps.find((s:any)=>s.step_id==='grasp').background=true
  expect(localIssues(p,0).some(i=>i.severity==='error'&&i.field==='milestone')).toBe(true)
 })
})

describe('separate layout persistence',()=>{
 it('accepts positions, rejects unsupported keys and nonfinite/extreme coordinates',()=>{
  const good='version: 1\ntasks:\n  demo:\n    resources:\n      source: {x: 1, y: 2}\n'
  expect(parseLayout(good).tasks.demo.resources.source).toEqual({x:1,y:2})
  for(const bad of [good.replace('x: 1','x: .nan'),good.replace('x: 1','x: 99999999'),good.replace('demo:', '__proto__:'),good.replace('version: 1','version: 99')])expect(()=>parseLayout(bad)).toThrow()
 })
})

it('VLA live command feedback cycle is data flow, with Milestone still owned by VLA',()=>{
 const p=parseTask(example()),t=p.tasks[0]
 const g=buildGraph(t,'resources',emptyLayout(),false,null)
 expect(g.edges.some(e=>e.source==='grasp'&&e.target==='joint_controller'&&e.sourceHandle==='out:commands')).toBe(true)
 expect(g.edges.some(e=>e.source==='pack'&&e.target==='joint_controller'&&e.sourceHandle==='out:commands')).toBe(true)
 expect(g.edges.some(e=>e.source==='joint_controller'&&e.target==='grasp'&&e.targetHandle==='in:feedback')).toBe(true)
 expect(t.steps.find((s:any)=>s.step_id==='grasp').milestone).toBeTruthy()
 expect(t.steps.find((s:any)=>s.step_id==='joint_controller').milestone).toBeUndefined()
 expect(hasCycle(t.steps)).toBe(false)
 expect(localIssues(p,0).filter(i=>i.severity==='error')).toEqual([])
})

it('renaming command controller updates explicit VLA controller_id without rewriting payloads',()=>{
 const p=parseTask(example());const result=parseTask(renameStep(p,0,'joint_controller','motor_service'))
 for(const id of ['grasp','pack'])expect(result.tasks[0].steps.find((s:any)=>s.step_id===id).params.controller_id).toBe('motor_service')
 expect(result.tasks[0].steps.find((s:any)=>s.step_id==='grasp').milestone).toBeTruthy()
})

it('automatic goal task does not require author channel or control-stream configuration',()=>{
 const p=parseTask(readFileSync(new URL('../public/examples/simple.yaml',import.meta.url),'utf8'))
 expect(taskLock(p.tasks[0])).toContain('内置目标')
 expect(localIssues(p,0).filter(i=>i.severity==='error')).toEqual([])
 expect(p.tasks[0].steps.some((s:any)=>s.action==='R2R.Core.OperationPipeline')).toBe(false)
})
