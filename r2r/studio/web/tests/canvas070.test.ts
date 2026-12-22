import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { parseTask } from '../src/domain/document'
import { canvas070, canvasScopes, miniature070 } from '../src/domain/canvas070'
import { scopes } from '../src/domain/task070'
const reception=()=>parseTask(readFileSync('public/examples/reception.yaml','utf8')).tasks[0]!
const graph=(task:any,key='task',labels=true)=>canvas070(task,canvasScopes(task).find(s=>s.key===key)!,{},[],labels)
function connected(g:ReturnType<typeof graph>){
 const ids=new Set(g.nodes.map(n=>n.id))
 for(const edge of g.edges){expect(ids.has(edge.source)).toBe(true);expect(ids.has(edge.target)).toBe(true)}
 for(const node of g.nodes)if(node.data.kind!=='service')expect(g.edges.some(e=>e.source===node.id||e.target===node.id),node.id).toBe(true)
}
describe('connected composition canvas',()=>{
 it('shows the real audio -> ASR -> speech -> arbiter -> intent path by default',()=>{
  const g=graph(reception());connected(g)
  for(const [source,target] of [['@source:audio_segments','@service:asr'],['@service:asr','@source:visitor_speech'],['@source:visitor_speech','@arbitration'],['@source:visitor_presence','@arbitration'],['@arbitration','welcome'],['@arbitration','drink'],['@arbitration','company_intro'],['@arbitration','tour'],['@arbitration','goodbye']])expect(g.edges.some(e=>e.source===source&&e.target===target),`${source} -> ${target}`).toBe(true)
  expect(g.nodes.some(n=>n.id==='@entry')).toBe(false)
  expect(g.serviceShelf.map(n=>n.data.label)).toContain('robot')
  expect(g.nodes.find(n=>n.id==='drink')!.data.serviceBindings).toEqual(['dialogue','vla','robot'])
 })
 it('hides relationship captions without hiding any connections or changing task YAML',()=>{
  const task=reception(),before=JSON.stringify(task),shown=graph(task),hidden=graph(task,'task',false)
  expect(hidden.edges.map(e=>e.id)).toEqual(shown.edges.map(e=>e.id))
  expect(hidden.edges.every(e=>e.label===undefined)).toBe(true)
  expect(JSON.stringify(task)).toBe(before)
 })
 it('exposes composed and primitive service internals in the same canvas scope model',()=>{
  const task=reception(),asr=graph(task,'task/service:asr'),camera=graph(task,'task/service:speaker')
  connected(asr);connected(camera)
  expect(asr.edges.some(e=>e.source==='@entry'&&e.target==='read')).toBe(true)
  expect(asr.edges.some(e=>e.source==='recognize'&&e.target==='@result')).toBe(true)
  expect(asr.nodes.find(n=>n.id==='@result')!.data.step.text.from).toBe('steps.recognize.result.text')
  expect(camera.edges.map(e=>[e.source,e.target])).toEqual([['@entry','@implementation']])
 })
 it('puts sources in the graph at the scope that consumes them',()=>{
  const task=reception(),g=graph(task,'task/arbitration');connected(g)
  expect(g.nodes.find(n=>n.id==='@source:frame')!.data.path).toEqual(['arbitration','data_sources','frame'])
  expect(g.edges.some(e=>e.source==='@source:frame'&&e.target==='capture')).toBe(true)
  expect(g.edges.filter(e=>e.target==='@result').map(e=>e.label).sort()).toEqual(['image','text'])
 })
 it('shows simultaneous roots as an entry fork and never invents a sequential dependency',()=>{
  const task={id:'parallel',services:{},steps:[{step_id:'a',action:'P'},{step_id:'b',action:'P'},{step_id:'c',action:'P',depends_on:['a','b']}]},g=graph(task);connected(g)
  expect(g.edges.filter(e=>e.source==='@entry').map(e=>e.target)).toEqual(['a','b'])
  expect(g.edges.some(e=>e.source==='a'&&e.target==='b')).toBe(false)
  const mini=miniature070(task,scopes(task)[0]!)
  expect(mini.edges.map(e=>[e.source.id,e.target.id])).toEqual([['a','c'],['b','c']])
 })
 it('keeps incomplete intent nodes in a pending list instead of rendering detached blocks',()=>{
  const task={id:'draft',services:{},steps:[{step_id:'drink',on_intent:['drink'],steps:[{step_id:'act',action:'P'}]}]},g=graph(task)
  expect(g.nodes).toEqual([]);expect(g.edges).toEqual([]);expect(g.pendingNodes.map(n=>n.id)).toEqual(['drink'])
 })
 it('keeps all sample scope nodes connected except independent service definitions',()=>{
  const task=reception()
  for(const scope of canvasScopes(task))connected(graph(task,scope.key))
 })
})

describe('source boundaries in composed graphs',()=>{
 it('keeps a locally shadowed source inside its child graph',()=>{
  const task={id:'shadow',data_sources:{frame:{type:'outer.image'}},services:{},steps:[{step_id:'inner',data_sources:{frame:{type:'inner.image'}},steps:[{step_id:'capture',action:'P',params:{image:{from:'sources.frame.data.image'}}}]}]}
  const root=graph(task),child=graph(task,'task/step:inner')
  expect(root.nodes.some(n=>n.id==='@source:frame')).toBe(false)
  expect(child.nodes.find(n=>n.id==='@source:frame')!.data.step.type).toBe('inner.image')
  connected(root);connected(child)
 })
 it('shows a source consumed only by a named output mapping',()=>{
  const task={id:'project',services:{copy:{steps:[{step_id:'noop',action:'P'}],data_sources:{frame:{type:'image'}},result:{image:{from:'sources.frame.data.image'}}}},steps:[]}
  const g=graph(task,'task/service:copy');connected(g)
  expect(g.edges.some(e=>e.source==='@source:frame'&&e.target==='@result')).toBe(true)
 })
})

describe('arbitrator implementation view',()=>{
 it('shows the final arbitration method after preparing named context inputs',()=>{
  const g=graph(reception(),'task/arbitration');connected(g)
  expect(g.nodes.find(n=>n.id==='@implementation')!.data.method).toBe('arbitrate(event, context)')
  expect(g.edges.some(e=>e.source==='@result'&&e.target==='@implementation'&&e.label==='context.inputs')).toBe(true)
 })
 it('supports an arbitrator without any preparation steps',()=>{
  const task={id:'simple',services:{},data_sources:{speech:{type:'speech.final'}},arbitration:{primitive:'Rule.Arbiter',event_sources:['speech']},steps:[{step_id:'go',on_intent:['go'],steps:[{step_id:'act',action:'P'}]}]}
  const g=graph(task,'task/arbitration');connected(g)
  expect(g.nodes.some(n=>n.id==='@implementation')).toBe(true)
  expect(g.edges.some(e=>e.source==='@source:speech'&&e.target==='@entry')).toBe(true)
 })
})

it('keeps inherited production encapsulated when opening a consumer graph',()=>{
 const task=reception(),root=graph(task),arbiter=graph(task,'task/arbitration')
 expect(root.nodes.some(n=>n.id==='@service:asr')).toBe(true)
 expect(arbiter.nodes.some(n=>n.id==='@source:visitor_speech')).toBe(true)
 expect(arbiter.nodes.some(n=>n.id==='@service:asr')).toBe(false)
 connected(arbiter)
})

it('shows inferred compact event subscriptions without adding a preparation graph',()=>{
 const task=parseTask(readFileSync('../../examples/reception_arbitration/compact.yaml','utf8')).tasks[0]!
 const before=JSON.stringify(task),g=graph(task)
 expect(g.edges.some(e=>e.source==='@source:speech'&&e.target==='@arbiter:reception')).toBe(true)
 expect(g.edges.find(e=>e.source==='@arbiter:reception'&&e.target==='drink')?.label).toBe('drink')
 const arbitration=graph(task,'task/arbiter:reception')
 expect(arbitration.edges.some(e=>e.source==='@source:speech'&&e.target==='@entry')).toBe(true)
 expect(JSON.stringify(task)).toBe(before)
})

it('peer routes stay on one canvas without virtual workflow groups',()=>{
 const task=parseTask(readFileSync('../../examples/reception_arbitration/peers.yaml','utf8')).tasks[0]!
 const before=JSON.stringify(task),g=graph(task)
 expect(g.pendingNodes.filter(n=>n.data.unbound)).toEqual([])
 expect(g.nodes.filter(n=>n.data.kind==='arbitration')).toHaveLength(2)
 expect(canvasScopes(task).filter(s=>s.kind==='arbitration').map(s=>s.label).sort()).toEqual(['guide','reception'])
 expect(g.edges.some(e=>e.source==='@source:speech'&&e.target==='@arbiter:reception')).toBe(true)
 expect(g.edges.some(e=>e.source==='@source:guide_request'&&e.target==='@arbiter:guide')).toBe(true)
 expect(JSON.stringify(task)).toBe(before)
})

it('counts routed named-arbiter inputs without materializing subscriptions',()=>{
 const task=parseTask(readFileSync('../../examples/schema_driven_arbitration/tasks.yaml','utf8')).tasks[0]!
 const before=JSON.stringify(task),g=graph(task)
 expect(g.nodes.find(n=>n.id==='@arbiter:reception')?.data.sources).toEqual(['dialogue'])
 expect(JSON.stringify(task)).toBe(before)
})

it('connects every logical trigger source to a service entrance',()=>{
 const task={graph_version:2,data_sources:{door:{},badge:{},registration:{}},services:{greet:{primitive:'P',on_event:{trigger:{and:['door',{or:['badge','registration']}]}}}},steps:[]}
 const service=canvasScopes(task).find(s=>s.path.join('.')==='services.greet')!
 const g=canvas070(task,service,{},[])
 for(const id of ['door','badge','registration'])expect(g.edges.some(e=>e.source==='@source:'+id&&e.target==='@entry')).toBe(true)
})
