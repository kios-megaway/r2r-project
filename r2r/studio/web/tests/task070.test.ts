import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { stringify } from 'yaml'
import { editDocument, localIssues, parseTask, taskLock } from '../src/domain/document'
import { serviceEventSources070, eventTriggerSources070, eventTriggerLabel070, inferredRequestSchema070, arbiterModelOwner070, setArbiterModel070, addArbitrator070, at, bindResult070, connect070, delete070, diagram070, is070, label070, patch070, referenceOptions, migrateGraph070, migrateTaskGraph070, scopeDependencies, requestHints070, rename070, renameComponent070, resultChannels, scopes } from '../src/domain/task070'
import { catalog } from '../src/domain/catalog'
const example=(id:string)=>parseTask(readFileSync(`public/examples/${id}.yaml`,'utf8'))
const model=(task:any)=>parseTask(stringify({tasks:[{id:'test',...task}]}))

describe('0.7.0 real task graphs',()=>{
 it('opens both receptions and both VLA modes without false missing-action errors',()=>{
  for(const name of ['reception','reception-composed','vla']){
   const parsed=example(name);expect(parsed.locked).toBeNull()
   for(const [i,task] of parsed.tasks.entries()){
    expect(is070(task)).toBe(true);expect(taskLock(task)).toBeNull()
    expect(localIssues(parsed,i).filter(x=>x.severity==='error')).toEqual([])
   }
  }
 })
 it('uses explicit display names and falls back to IDs without reception-specific labels',()=>{
  expect(label070({step_id:'drink',on_intent:['drink'],steps:[]})).toBe('drink')
  expect(label070({step_id:'ask',service:'dialogue'})).toBe('ask')
  const p=model({steps:[{step_id:'beverage',name:'饮品服务',on_intent:['order_drink'],steps:[]}]})
  const updated=parseTask(patch070(p,0,['steps',0,'name'],'访客饮品'))
  expect(updated.tasks[0]!.steps[0]).toEqual({step_id:'beverage',name:'访客饮品',on_intent:['order_drink'],steps:[]})
  expect(label070(updated.tasks[0]!.steps[0])).toBe('访客饮品')
  expect(scopes(updated.tasks[0]!)[1]!.label).toBe('访客饮品')
  for(const name of ['reception','reception-composed']){
   const task=example(name).tasks[0]!
   expect(task.steps.find((step:any)=>step.step_id==='drink').name).toBe('饮品服务')
  }
 })
 it('keeps comments, unknown fields and source AST when editing nested request data',()=>{
  const p=parseTask('# task comment\ntasks:\n- id: demo\n  future: {keep: true}\n  services: {s: {primitive: Vendor.Camera}}\n  steps:\n  - step_id: phase\n    steps:\n    - step_id: capture # keep me\n      service: s\n      request: {camera: front}\n')
  const text=patch070(p,0,['steps',0,'steps',0,'request','camera'],'wrist')
  expect(text).toContain('# task comment');expect(text).toContain('# keep me')
  expect(parseTask(text).tasks[0]!.future).toEqual({keep:true})
  expect(at(parseTask(text).tasks[0],['steps',0,'steps',0,'request','camera'])).toBe('wrist')
 })
 it('preserves no-op input byte for byte and distinguishes source declarations from trigger subscriptions',()=>{
  const p=example('reception'),task=p.tasks[0]!,all=scopes(task)
  expect(editDocument(p,()=>{})).toBe(p.text)
  expect(task.data_sources.audio_segments).toBeTruthy()
  expect(task.arbitration.event_sources).toEqual(['visitor_speech','visitor_presence'])
  expect(task.arbitration.data_sources.frame.delivery).toBe('snapshot')
  expect(all.find(x=>x.kind==='arbitration')!.value.steps).toHaveLength(2)
 })
 it('represents arbitration associations and prep/composition steps at distinct scopes',()=>{
  const task=example('reception').tasks[0]!,all=scopes(task)
  const root=diagram070(task,all[0]!,{},null,true)
  expect(root.nodes).toHaveLength(6);expect(root.edges.filter(e=>e.data?.kind==='intent')).toHaveLength(5)
  expect(root.nodes.map(n=>n.id)).not.toContain('recognize')
  const asr=all.find(s=>s.key==='task/service:asr')!,graph=diagram070(task,asr,{},null,true)
  expect(graph.nodes.map(n=>n.id)).toEqual(['read','preprocess','recognize'])
  expect(graph.edges.map(e=>[e.source,e.target])).toEqual([['read','preprocess'],['preprocess','recognize']])
  expect(referenceOptions(task,asr,'recognize')).toContain('steps.preprocess.result.audio')
  expect(root.nodes.some(n=>n.id==='audio_segments')).toBe(false)
 })
 it('infers service support and result channels without importing primitives',()=>{
  expect(catalog.get('R2R.Example.ReceptionArbiter')!.supportsArbitration).toBe(true)
  expect(catalog.get('R2R.Example.ReceptionData')!.supportsService).toBe(true)
  const task=example('vla').tasks[1]!,scope=scopes(task).find(s=>s.kind==='group')!
  expect(resultChannels(task,scope,scope.value.steps[0])).toContain('front_image')
  expect(referenceOptions(task,scope,'infer')).toContain('steps.capture.result.joints')
 })
})

describe('scoped graph mutations',()=>{
 it('renames local step refs, output projection and signals without crossing a nested namespace',()=>{
  const p=model({services:{s:{steps:[{step_id:'capture',action:'Vendor.P'},{step_id:'next',action:'Vendor.P',params:{image:{from:'steps.capture.result.image'}},waits:{start:'capture.ready'}},{step_id:'inner',steps:[{step_id:'capture',action:'Vendor.P'},{step_id:'next',action:'Vendor.P',params:{image:{from:'steps.capture.result.image'}}}]}],result:{image:{from:'steps.capture.result.image'}}}},steps:[]})
  const scope=scopes(p.tasks[0]!).find(s=>s.kind==='service')!
  const next=parseTask(rename070(p,0,scope,'capture','sample')).tasks[0]!.services.s
  expect(next.steps[1].params.image.from).toBe('steps.sample.result.image')
  expect(next.steps[1].waits.start).toBe('sample.ready')
  expect(next.result.image.from).toBe('steps.sample.result.image')
  expect(next.steps[2].steps[1].params.image.from).toBe('steps.capture.result.image')
 })
 it('rejects cycles including implicit result dependencies and connects branch ports to signal waits',()=>{
  const p=model({steps:[{step_id:'a',action:'P',branches:{field:'ready',cases:{yes:true,no:false}}},{step_id:'b',action:'P',params:{value:{from:'steps.a.result'}}}]})
  const scope=scopes(p.tasks[0]!)[0]!
  expect(()=>connect070(p,0,scope,'b','a')).toThrow('执行环')
  const next=parseTask(connect070(p,0,scope,'a','b','branch:yes')).tasks[0]!
  expect(next.steps[1].waits.start).toBe('a.yes')
  expect(diagram070(next,scopes(next)[0]!,{},null,true).edges[0]!.sourceHandle).toBe('branch:yes')
  expect(()=>connect070(p,0,scope,'a','b','branch:missing')).toThrow('分支已不存在')
 })
 it('blocks deletion of consumed step/service/source instead of leaving broken graphs',()=>{
  const p=example('reception'),root=scopes(p.tasks[0]!)[0]!,asr=scopes(p.tasks[0]!).find(s=>s.key==='task/service:asr')!
  expect(()=>delete070(p,0,asr,[...asr.path,'steps',0])).toThrow('引用')
  expect(()=>delete070(p,0,root,['services','asr'])).toThrow('引用')
  expect(()=>delete070(p,0,root,['data_sources','visitor_speech'])).toThrow('订阅')
 })
 it('renames shared service consumers and source subscriptions without rewriting literal business text',()=>{
  const p=example('reception')
  const text=renameComponent070(p,0,['services','asr'],'transcription'),task=parseTask(text).tasks[0]!
  expect(task.services.asr).toBeUndefined();expect(task.services.transcription.steps).toHaveLength(3)
  expect(task.data_sources.visitor_speech.producer.service).toBe('transcription')
  const next=parseTask(renameComponent070(parseTask(text),0,['data_sources','visitor_speech'],'utterances')).tasks[0]!
  expect(next.arbitration.event_sources).toEqual(['utterances','visitor_presence'])
  expect(next.steps[1].steps[0].repeat.wait_for).toBe('utterances')
 })
 it('renames source refs while leaving shadowed local sources untouched',()=>{
  const p=model({data_sources:{frame:{type:'image'}},steps:[{step_id:'outer',action:'P',params:{image:{from:'sources.frame.data.image'},literal:'sources.frame.data.image'}},{step_id:'inner',data_sources:{frame:{type:'image'}},steps:[{step_id:'local',action:'P',params:{image:{from:'sources.frame.data.image'}}}]}]})
  const task=parseTask(renameComponent070(p,0,['data_sources','frame'],'camera')).tasks[0]!
  expect(task.steps[0].params.image.from).toBe('sources.camera.data.image')
  expect(task.steps[0].params.literal).toBe('sources.frame.data.image')
  expect(task.steps[1].steps[0].params.image.from).toBe('sources.frame.data.image')
 })
 it('uses distinct layout keys for same IDs in different groups',()=>{
  const task=model({steps:[{step_id:'one',steps:[{step_id:'capture',action:'P'}]},{step_id:'two',steps:[{step_id:'capture',action:'P'}]}]}).tasks[0]!,all=scopes(task)
  const positions={'task/step:one/capture':{x:10,y:20},'task/step:two/capture':{x:80,y:90}}
  expect(diagram070(task,all[1]!,positions,null,true).nodes[0]!.position).toEqual({x:10,y:20})
  expect(diagram070(task,all[2]!,positions,null,true).nodes[0]!.position).toEqual({x:80,y:90})
 })
})

describe('arbitration child-group boundaries',()=>{
 it('retains legacy implicit barrier projection for unmigrated documents',()=>{
  const task=example('reception').tasks[0]!,scope=scopes(task).find(s=>s.key==='task/step:drink')!
  task.graph_version=1
  delete scope.value.steps[1].depends_on
  delete scope.value.steps[2].depends_on
  const graph=diagram070(task,scope,{},null,true)
  expect(graph.edges.map(e=>[e.source,e.target,e.data?.kind])).toEqual([['choose','plan','boundary'],['plan','deliver','reference']])
 })

 it('shows migrated explicit dependencies together with result data without mutating YAML',()=>{
  const task=example('reception').tasks[0]!,scope=scopes(task).find(s=>s.key==='task/step:drink')!
  const graph=diagram070(task,scope,{},null,true)
  expect(graph.edges.map(e=>[e.source,e.target,e.data?.kind])).toEqual([['choose','plan','dependency'],['choose','deliver','dependency'],['plan','deliver','reference']])
  expect(scope.value.steps[1].depends_on).toEqual(['choose.__settled__'])
 })
})


describe('uniform data connections and request hints',()=>{
 it('binds named outputs without adding redundant execution dependencies and rejects cycles',()=>{
  const p=example('reception'),task=p.tasks[0]!,scope=scopes(task).find(s=>s.key==='task/service:vla')!
  const bound=parseTask(bindResult070(p,0,scope,'capture','sample_id','infer','sample_id')).tasks[0]!
  expect(bound.services.vla.steps[2].params.sample_id).toEqual('${steps.capture.result.sample_id}')
  expect(bound.services.vla.steps[2].depends_on).toBeUndefined()
  expect(()=>bindResult070(p,0,scope,'infer','command','capture','command')).toThrow('执行环')
  expect(()=>bindResult070(p,0,scope,'capture','missing','infer','image')).toThrow('输出通道')
  expect(()=>bindResult070(p,0,scope,'capture','sample_id','joints','__proto__')).toThrow('输入字段')
 })
 it('derives composite request fields separately from primitive initialization parameters',()=>{
  const p=example('reception'),task=p.tasks[0]!,scope=scopes(task)[0]!
  expect(requestHints070(task,scope,{service:'dialogue'}).map(h=>h.name)).toEqual(['goal','slots','turn_id'])
  const publicTask={...task,services:{...task.services,model:{primitive:'R2R.Mock.Reception.Dialogue'}}}
  expect(requestHints070(publicTask,scope,{service:'model'}).some(h=>h.name==='goal')).toBe(true)
  expect(requestHints070(publicTask,scope,{service:'model'}).some(h=>h.name==='report_path')).toBe(false)
  expect(catalog.get('R2R.Mock.Reception.Dialogue')?.args.some(h=>h.name==='report_path')).toBe(true)
  const camera=scopes(task).find(s=>s.key==='task/service:camera')!
  expect(referenceOptions(task,camera)).toContain('request.image')
  expect(referenceOptions(task,camera)).not.toContain('request.audio')
 })
})

it('preserves both control and data relations between the same steps',()=>{
 const p=model({steps:[{step_id:'a',action:'P'},{step_id:'b',action:'P',params:{value:{from:'steps.a.result.value'}}}]})
 const scope=scopes(p.tasks[0]!)[0]!,next=parseTask(connect070(p,0,scope,'a','b'))
 expect(next.tasks[0]!.steps[1].depends_on).toEqual(['a'])
 const edges=diagram070(next.tasks[0]!,scopes(next.tasks[0]!)[0]!,{},null,true).edges
 expect(edges.map(e=>e.data?.flow).sort()).toEqual(['control','data'])
})

it('formal request contracts replace AST guesses in ordinary and service steps',()=>{
 const task={id:'contract',services:{recognizer:{primitive:'R2R.Mock.Reception.ASR'},wrapper:{request_schema:{type:'object',required:['text'],properties:{text:{type:'string',description:'访客话语'},language:{type:'string',enum:['zh','en'],default:'zh'}}},steps:[{step_id:'internal',action:'R2R.Mock.Reception.ASR'}],result:{}}},steps:[]}
 const scope=scopes(task)[0]!
 const call=requestHints070(task,scope,{service:'recognizer'})
 expect(call.find(h=>h.name==='audio')).toMatchObject({type:'object',required:true})
 expect(call.find(h=>h.name==='delay_ms')).toMatchObject({type:'integer',default:0})
 expect(call.some(h=>h.name==='report_path')).toBe(false)
 expect(requestHints070(task,scope,{action:'R2R.Mock.Reception.ASR'}).some(h=>h.name==='report_path')).toBe(true)
 expect(requestHints070(task,scope,{service:'wrapper'})).toEqual([
  {name:'text',type:'string',required:true,summary:'访客话语'},
  {name:'language',type:'string',required:false,summary:'',enum:['zh','en'],default:'zh'},
 ])
})

it('migration agrees with the shared native/Python corpus and preserves source comments',()=>{
 const cases=JSON.parse(readFileSync('../../r2r_core/tests/fixtures/graph-migration.json','utf8'))
 for(const item of cases){expect(migrateTaskGraph070(item.input)).toEqual(item.expected);expect(migrateTaskGraph070(item.expected)).toEqual(item.expected)}
 const p=parseTask('# retain this comment\ntasks:\n  - id: migration\n    arbitration: {primitive: R2R.Test.Rule}\n    steps:\n      - step_id: a\n        action: R2R.Mock.Reception.Text\n      - step_id: g\n        steps: [{step_id: work, action: R2R.Mock.Reception.Text}]\n')
 const text=migrateGraph070(p,0)
 expect(text).toContain('# retain this comment')
 expect(parseTask(text).tasks[0]!.steps[1].depends_on).toEqual(['a.__settled__'])
 expect(p.tasks[0]!.graph_version).toBeUndefined()
})
it('v2 groups have explicit dependencies, named outputs and context input bindings',()=>{
 const p=model({graph_version:2,arbitration:{primitive:'R2R.Example.ReceptionArbiter'},steps:[
  {step_id:'a',action:'R2R.Mock.Reception.Text',params:{text:'a'}},
  {step_id:'g',steps:[{step_id:'work',action:'R2R.Mock.Reception.Text',params:{text:{from:'context.text'}}}],result:{text:{from:'steps.work.result.text'}}},
  {step_id:'other',action:'R2R.Mock.Reception.Text',params:{text:'other'}},
 ]})
 const task=p.tasks[0]!,scope=scopes(task)[0]!
 expect(scopeDependencies(task,scope,task.steps[1])).toEqual([])
 expect(scopeDependencies(task,scope,task.steps[2])).toEqual([])
 expect(resultChannels(task,scope,task.steps[1])).toEqual(['text'])
 const connected=parseTask(bindResult070(p,0,scope,'a','text','g','text')).tasks[0]!
 expect(connected.steps[1].context.text).toEqual('${steps.a.result.text}')
 expect(scopeDependencies(connected,scopes(connected)[0]!,connected.steps[1])).toEqual(['a'])
 const renamed=parseTask(rename070(p,0,scope,'a','renamed')).tasks[0]!
 expect(renamed.steps[1].context).toBeUndefined()
 const bound=parseTask(stringify({tasks:[connected]}))
 const next=parseTask(rename070(bound,0,scopes(connected)[0]!,'a','renamed')).tasks[0]!
 expect(next.steps[1].context.text).toBe('${steps.renamed.result.text}')
})

it('service publication replaces a producer association in one undoable edit',async()=>{
 const {publishService070}=await import('../src/domain/task070')
 const p=example('reception')
 const changed=parseTask(publishService070(p,0,['services','asr'],'visitor_speech')).tasks[0]!
 expect(changed.services.asr.publish).toEqual({source:'visitor_speech'})
 expect(changed.data_sources.visitor_speech.producer).toBeUndefined()
 expect(changed.services.asr.on_event.trigger).toBe('audio_segments')
 const cleared=parseTask(publishService070(p,0,['services','asr'],'',true)).tasks[0]!
 expect(cleared.services.asr.on_event).toBeUndefined()
 expect(cleared.data_sources.visitor_speech.producer).toBeUndefined()
 expect(cleared.services.asr.publish).toBeUndefined()
 expect(p.tasks[0]!.data_sources.visitor_speech.producer.service).toBe('asr')
})

it('source renames keep primitive service triggers and publication bound',()=>{
 const p=model({id:'events',data_sources:{audio:{type:'audio'},text:{type:'text'}},services:{asr:{primitive:'R2R.Mock.Reception.ASR',on_event:{trigger:'audio',request:{audio:{from:'sources.audio.data'}}},publish:{source:'text'}}},steps:[]})
 const input=parseTask(renameComponent070(p,0,['data_sources','audio'],'sound')).tasks[0]!
 expect(input.services.asr.on_event).toEqual({trigger:'sound',request:{audio:{from:'sources.sound.data'}}})
 const output=parseTask(renameComponent070(p,0,['data_sources','text'],'speech')).tasks[0]!
 expect(output.services.asr.publish.source).toBe('speech')
})

it('changing publication from the data source removes a service-side association',async()=>{
 const {sourceProducer070}=await import('../src/domain/task070')
 const p=model({id:'events',data_sources:{audio:{type:'audio'},text:{type:'text'}},services:{asr:{primitive:'P',on_event:{trigger:'audio',request:{}},publish:{source:'text'}}},steps:[]})
 const changed=parseTask(sourceProducer070(p,0,['data_sources','text'],'asr')).tasks[0]!
 expect(changed.data_sources.text.producer).toEqual({service:'asr'})
 expect(changed.services.asr.publish).toBeUndefined()
 expect(changed.services.asr.on_event).toEqual({trigger:'audio',request:{}})
 const cleared=parseTask(sourceProducer070(p,0,['data_sources','text'],'')).tasks[0]!
 expect(cleared.services.asr.publish).toBeUndefined()
 expect(cleared.data_sources.text.producer).toBeUndefined()
})

describe('compact arbitration authoring',()=>{
 it('opens and draws the runtime compact example without changing its YAML',()=>{
  const p=parseTask(readFileSync('../../examples/reception_arbitration/compact.yaml','utf8'))
  expect(p.issues).toEqual([])
  const task=p.tasks[0]!,before=JSON.stringify(task),scope=scopes(task)[0]!
  const issues=localIssues(p,0)
  expect(issues.filter(i=>i.severity==='error')).toEqual([])
  expect(issues.some(i=>i.message.includes('未订阅'))).toBe(false)
  const graph=diagram070(task,scope,{},null,true)
  expect(graph.edges.find(e=>e.id==='intent:reception:drink')?.label).toBe('drink')
  expect(graph.nodes.find(n=>n.id==='@arbiter:reception')?.data.sources).toEqual(['speech'])
  expect(JSON.stringify(task)).toBe(before)
 })
 it('keeps empty subscriptions and multiple arbiters explicit',()=>{
  const p=model({arbitration:{model:{endpoint:'http://localhost/chat',model:'test'},event_sources:[]},
   event_sources:{speech:{}},steps:[{step_id:'drink',on_intent:true,steps:[{step_id:'act',action:'P'}]}]})
  expect(localIssues(p,0).some(i=>i.message.includes('未订阅'))).toBe(true)
  delete p.tasks[0]!.arbitration.event_sources
  p.tasks[0]!.steps[0].arbitration={model:{endpoint:'http://localhost/chat',model:'test'}}
  expect(localIssues(p,0).filter(i=>i.message.includes('未订阅'))).toHaveLength(2)
 })
})


it('preserves the public intent when renaming a shorthand group ID',()=>{
 const p=model({entry:'drink',finish_when:{intent:'drink'},steps:[{step_id:'drink',on_intent:true,steps:[{step_id:'act',action:'P'}]}]})
 const next=parseTask(rename070(p,0,scopes(p.tasks[0]!)[0]!,'drink','serve_drink')).tasks[0]!
 expect(next.steps[0].step_id).toBe('serve_drink')
 expect(next.steps[0].on_intent).toEqual(['drink'])
 expect(next.entry).toBe('drink')
 expect(next.finish_when.intent).toBe('drink')
})

describe('peer arbitration at one scope',()=>{
 it('keeps each intent connected only to its selected arbiter',()=>{
  const p=parseTask(readFileSync('../../examples/reception_arbitration/peers.yaml','utf8')),task=p.tasks[0]!
  expect(localIssues(p,0).filter(i=>i.severity==='error')).toEqual([])
  const g=diagram070(task,scopes(task)[0]!,{},null,true)
  expect(g.nodes.filter(n=>n.data.kind==='arbitration')).toHaveLength(2)
  expect(g.edges.filter(e=>e.data?.kind==='intent').map(e=>[e.source,e.target])).toEqual([['@arbiter:reception','drink'],['@arbiter:guide','introduce']])
  expect(scopes(task).filter(s=>s.kind==='arbitration').map(s=>s.path)).toEqual([['arbitrators','reception'],['arbitrators','guide']])
 })
 it('rejects missing ownership and ambiguous shared inputs',()=>{
  const p=parseTask(readFileSync('../../examples/reception_arbitration/peers.yaml','utf8')),task=p.tasks[0]!
  task.steps[0].on_intent=true
  delete task.steps[0].arbiter
  expect(localIssues(p,0).some(i=>i.message.includes('选择本层 arbiter'))).toBe(true)
  task.arbitrators.guide.event_sources=['speech']
  expect(localIssues(p,0).some(i=>i.message.includes('priority'))).toBe(true)
  task.arbitrators.guide.priority=10
  expect(localIssues(p,0).some(i=>i.message.includes('priority'))).toBe(false)
 })
})

describe('peer arbitration mutations',()=>{
 it('adds a second peer while preserving inferred subscriptions and original YAML comments',()=>{
  const p=parseTask(`# robot task
tasks:
- id: peer_creation
  graph_version: 2
  event_sources: {speech: {}}
  arbitration: # keep model policy
    model: {endpoint: 'http://localhost/chat', model: test}
  steps:
  - step_id: drink
    on_intent: true
    steps: []
`)
  const text=addArbitrator070(p,0,scopes(p.tasks[0]!)[0]!,'guide',{model:{endpoint:'http://localhost/chat',model:'guide'},event_sources:[]})
  const next=parseTask(text).tasks[0]!
  expect(text).toContain('# robot task');expect(text).toContain('# keep model policy')
  expect(next.arbitration).toBeUndefined()
  expect(next.arbitrators.main.event_sources).toEqual(['speech'])
  expect(next.arbitrators.guide.event_sources).toEqual([])
  expect(next.steps[0]).toMatchObject({step_id:'drink',on_intent:true,arbiter:'main'})
  expect(p.tasks[0]!.arbitration).toBeTruthy()
  expect(()=>addArbitrator070(parseTask(text),0,scopes(next)[0]!,'main',{})).toThrow('同名')
  const legacy=model({arbitration:{primitive:'Vendor.Arbiter'},steps:[]})
  expect(()=>addArbitrator070(legacy,0,scopes(legacy.tasks[0]!)[0]!,'guide',{})).toThrow('图版本 2')
 })
 it('renames peer ownership only in its scope and protects referenced peers from deletion',()=>{
  const p=model({graph_version:2,arbitrators:{a:{primitive:'Vendor.Arbiter',event_sources:[]},b:{primitive:'Vendor.Arbiter',event_sources:[]}},steps:[
   {step_id:'entry',on_intent:true,arbiter:'a',arbitrators:{a:{primitive:'Vendor.Arbiter',event_sources:[]}},steps:[{step_id:'inner',on_intent:true,arbiter:'a',steps:[]}]}]})
  const task=p.tasks[0]!,root=scopes(task)[0]!
  expect(()=>delete070(p,0,root,['arbitrators','a'])).toThrow('重新分配归属')
  const text=renameComponent070(p,0,['arbitrators','a'],'reception'),renamed=parseTask(text).tasks[0]!
  expect(renamed.steps[0].arbiter).toBe('reception')
  expect(renamed.steps[0].steps[0].arbiter).toBe('a')
  expect(renamed.arbitrators.reception.primitive).toBe('Vendor.Arbiter')
  expect(parseTask(delete070(p,0,root,['arbitrators','b'])).tasks[0]!.arbitrators.b).toBeUndefined()
 })
 it('renames resident service and event source references in named bindings',()=>{
  const p=model({graph_version:2,event_sources:{speech:{}},services:{brain:{primitive:'Vendor.Arbiter'}},arbitrators:{a:{service:'brain',event_sources:['speech']}},steps:[]})
  const service=parseTask(renameComponent070(p,0,['services','brain'],'mind'))
  expect(service.tasks[0]!.arbitrators.a.service).toBe('mind')
  const source=parseTask(renameComponent070(service,0,['event_sources','speech'],'audio'))
  expect(source.tasks[0]!.arbitrators.a.event_sources).toEqual(['audio'])
 })
})


describe('unified public data sources',()=>{
 it('renames arbiter targets and protects referenced declarations',()=>{
  let p=parseTask(readFileSync('../../examples/reception_arbitration/peers.yaml','utf8'))
  expect(()=>delete070(p,0,scopes(p.tasks[0]!)[0]!,['arbitrators','reception'])).toThrow('外部数据源绑定')
  p=parseTask(renameComponent070(p,0,['arbitrators','reception'],'frontdesk'))
  expect(p.tasks[0]!.data_sources.speech.target).toBe('arbitrators.frontdesk')
  expect(p.tasks[0]!.steps[0].arbiter).toBe('frontdesk')
  expect(localIssues(p,0).filter(i=>i.severity==='error')).toEqual([])
 })
 it('updates default stream bindings when renaming their source',()=>{
  const p=model({data_sources:{sample:{kind:'stream',type:'std_msgs/msg/String',external:'duplex'}},services:{io:{primitive:'Example',inputs:{input:'sample'},outputs:{output:'sample'}}},steps:[]})
  expect(()=>delete070(p,0,scopes(p.tasks[0]!)[0]!,['data_sources','sample'])).toThrow('端口连接')
  const task=parseTask(renameComponent070(p,0,['data_sources','sample'],'frames')).tasks[0]!
  expect(task.services.io.inputs.input).toBe('frames')
  expect(task.services.io.outputs.output).toBe('frames')
  expect(task.data_sources.frames.external).toBe('duplex')
 })
 it('requires priorities when one public source targets all peers',()=>{
  const p=parseTask(readFileSync('../../examples/reception_arbitration/peers.yaml','utf8')),task=p.tasks[0]!
  task.data_sources.speech.target='arbitration'
  expect(localIssues(p,0).some(i=>i.message.includes('priority'))).toBe(true)
  task.arbitrators.guide.priority=10
  expect(localIssues(p,0).some(i=>i.message.includes('priority'))).toBe(false)
  task.data_sources.speech.target='arbitrators.missing'
  expect(localIssues(p,0).some(i=>i.message.includes('仲裁目标不存在'))).toBe(true)
 })
})


it('compact references preserve rename, dependency, deletion and whole request semantics',()=>{
 const p=model({graph_version:2,data_sources:{camera:{name:'相机',delivery:'latest'}},steps:[
  {step_id:'capture',action:'P'},
  {step_id:'consume',action:'P',params:{image:'${steps.capture.result.image}',sample:'${data_sources.camera}',literal:'$${input.keep}'}}
 ]}),task=p.tasks[0]!,scope=scopes(task)[0]!
 expect(scopeDependencies(task,scope,task.steps[1])).toEqual(['capture'])
 const graph=diagram070(task,scope,{},null,true),edge=graph.edges.find(e=>e.data?.kind==='reference')!
 expect(edge.targetHandle).toBe('input:params.image')
 expect(()=>delete070(p,0,scope,['steps',0])).toThrow('引用')
 expect(()=>delete070(p,0,scope,['data_sources','camera'])).toThrow('输入绑定')
 const renamed=parseTask(rename070(p,0,scope,'capture','grab')).tasks[0]!
 expect(renamed.steps[1].params.image).toBe('${steps.grab.result.image}')
 expect(renamed.steps[1].params.literal).toBe('$${input.keep}')
 const source=parseTask(renameComponent070(p,0,['data_sources','camera'],'frames')).tasks[0]!
 expect(source.steps[1].params.sample).toBe('${data_sources.frames}')
 const whole=model({steps:[{step_id:'one',action:'P'},{step_id:'two',service:'s',request:'${steps.one.result}'}],services:{s:{primitive:'P'}}})
 const moved=parseTask(rename070(whole,0,scopes(whole.tasks[0]!)[0]!,'one','first')).tasks[0]!
 expect(moved.steps[1].request).toBe('${steps.first.result}')
})


describe('schema-driven service arbitration',()=>{
 it('resolves exact catalog versions and infers the unmodified service request schema',()=>{
  const p=example('schema-arbitration'),task=p.tasks[0]!,scope=scopes(task)[0]!,step=task.steps[0]
  const spec=catalog.get('R2R.Acme.DrinkOrder@0.1.0')!
  expect(spec.version).toBe('0.1.0')
  expect(catalog.has('R2R.Acme.DrinkOrder@9.9.9')).toBe(false)
  expect(inferredRequestSchema070(task,scope,step)).toEqual(spec.requestSchema)
  expect(requestHints070(task,scope,step)).toMatchObject([{name:'beverage',required:true},{name:'quantity',default:1}])
  expect(localIssues(p,0).filter(issue=>issue.severity==='error')).toEqual([])
  const exported=parseTask(patch070(p,0,['steps',0,'name'],'饮品登记')).tasks[0]!
  expect(exported.steps[0]).not.toHaveProperty('slots')
  expect(exported.steps[0]).not.toHaveProperty('request')
 })
 it('keeps explicit bindings, slots and legacy graph semantics opt-in',()=>{
  const p=example('schema-arbitration'),task=p.tasks[0]!,scope=scopes(task)[0]!,step=task.steps[0]
  expect(inferredRequestSchema070(task,scope,{...step,request:{}})).toBeUndefined()
  expect(inferredRequestSchema070(task,scope,{...step,slots:{}})).toBeUndefined()
  expect(inferredRequestSchema070({...task,graph_version:1},scope,step)).toBeUndefined()
  expect(inferredRequestSchema070(task,scope,{...step,steps:[]})).toBeUndefined()
 })
 it('uses a composed service public schema without inspecting its implementation',()=>{
  const schema={type:'object',properties:{value:{type:'integer'}},additionalProperties:false}
  const p=model({graph_version:2,arbitrators:{a:{primitive:'Arbiter'}},services:{composed:{request_schema:schema,steps:[]}},steps:[{step_id:'run',arbiter:'a',service:'composed'}]}),task=p.tasks[0]!
  expect(inferredRequestSchema070(task,scopes(task)[0]!,task.steps[0])).toEqual(schema)
 })
 it('saves model configuration as primitive initialization parameters',()=>{
  const p=example('schema-arbitration'),path=['arbitrators','reception'],config={endpoint:'http://127.0.0.1/chat',model:'new',stream:true}
  const updated=parseTask(setArbiterModel070(p,0,path,config)).tasks[0]!
  expect(updated.arbitrators.reception.params.model).toEqual(config)
  expect(updated.arbitrators.reception).not.toHaveProperty('model')
 })
 it('edits a referenced service owner without copying params into the binding',()=>{
  const p=model({graph_version:2,services:{brain:{primitive:'Arbiter',params:{model:{model:'old'}}}},arbitrators:{a:{service:'brain'}},steps:[]})
  const path=['arbitrators','a'],config={endpoint:'http://127.0.0.1/chat',model:'new'}
  expect(arbiterModelOwner070(p.tasks[0]!,path).path).toEqual(['services','brain'])
  const updated=parseTask(setArbiterModel070(p,0,path,config)).tasks[0]!
  expect(updated.services.brain.params.model).toEqual(config)
  expect(updated.arbitrators.a).toEqual({service:'brain'})
 })
 it('migrates legacy model shorthand only on explicit editing and rejects conflicts',()=>{
  const p=model({arbitration:{model:{endpoint:'http://127.0.0.1/chat',model:'old'}},steps:[]})
  const updated=parseTask(setArbiterModel070(p,0,['arbitration'],{endpoint:'http://127.0.0.1/chat',model:'new'})).tasks[0]!
  expect(updated.arbitration.primitive).toBe('R2R.Core.ConversationalArbiter')
  expect(updated.arbitration).not.toHaveProperty('model')
  expect(p.tasks[0]!.arbitration).toHaveProperty('model')
  p.tasks[0]!.arbitration.params={model:{model:'duplicate'}}
  expect(()=>setArbiterModel070(p,0,['arbitration'],{})).toThrow('重复')
 })
})


it('preserves a named arbiter intent when renaming its compact service step',()=>{
 const p=model({graph_version:2,arbitrators:{reception:{primitive:'Vendor.Arbiter'}},services:{drinks:{primitive:'Vendor.Drinks'}},steps:[{step_id:'order_drink',arbiter:'reception',service:'drinks'}]})
 const next=parseTask(rename070(p,0,scopes(p.tasks[0]!)[0]!,'order_drink','serve_drink')).tasks[0]!
 expect(next.steps[0]).toEqual({step_id:'serve_drink',arbiter:'reception',service:'drinks',on_intent:['order_drink']})
 expect(diagram070(next,scopes(next)[0]!,{},null,true).edges.find(e=>e.data?.kind==='intent')?.label).toBe('order_drink')
})


it('edits arbiter model parameters in a standalone task without adding a tasks wrapper',()=>{
 for(const shared of [false,true]){
  const task=JSON.parse(JSON.stringify(example('schema-arbitration').tasks[0]!))
  if(shared){task.services.brain=task.arbitrators.reception;task.arbitrators.reception={service:'brain'}}
  const p=parseTask(stringify(task)),config={endpoint:'http://127.0.0.1/chat',model:'standalone-model'}
  const next=parseTask(setArbiterModel070(p,0,['arbitrators','reception'],config))
  expect(next.paths).toEqual([[]])
  expect(next.doc!.toJS()).not.toHaveProperty('tasks')
  const owner=shared?next.tasks[0]!.services.brain:next.tasks[0]!.arbitrators.reception
  expect(owner.params.model).toEqual(config)
  if(shared)expect(next.tasks[0]!.arbitrators.reception).toEqual({service:'brain'})
 }
})


describe('generated multi-step arbitration service',()=>{
 it('uses the composite public contract and preserves compact YAML through Studio',()=>{
  const parsed=example('schema-arbitration-composed'),task=parsed.tasks[0]!,root=scopes(task)[0]!,step=task.steps[0]
  expect(localIssues(parsed,0).filter(issue=>issue.severity==='error')).toEqual([])
  expect(inferredRequestSchema070(task,root,step)).toEqual(task.services.drinks.request_schema)
  expect(task.services.drinks.steps).toHaveLength(2)
  expect(step).not.toHaveProperty('request')
  expect(step).not.toHaveProperty('slots')
  expect(task.services.drinks.steps[1].request.beverage).toBe('${steps.normalize.result.text}')
 })
})

it('validates trigger logic and refuses removed source configuration',()=>{
 const sources={door:{},badge:{},registration:{}}
 const trigger={and:['door',{or:['badge','registration']}]}
 expect(serviceEventSources070({trigger},sources)).toEqual(['door','badge','registration'])
 expect(eventTriggerLabel070(trigger)).toBe('(door 且 (badge 或 registration))')
 expect(serviceEventSources070({source:'door'},sources)).toEqual([])
 const task={data_sources:sources,services:{greet:{primitive:'R2R.Mock.Reception.ASR',on_event:{trigger}}},steps:[]}
 const p=model(task)
 expect(localIssues(p,0).filter(x=>x.message.includes('trigger')||x.message.includes('订阅'))).toEqual([])
 const old=model({...task,services:{greet:{primitive:'P',on_event:{source:'door',trigger:'door'}}}})
 expect(localIssues(old,0).some(x=>x.message.includes('on_event.source 已移除'))).toBe(true)
 for(const invalid of [{and:[]},{not:'door'},{and:['door'],or:['badge']},null])expect(()=>eventTriggerSources070(invalid)).toThrow()
 const missing=model({...task,services:{greet:{primitive:'P',on_event:{trigger:{or:['door','missing']}}}}})
 expect(localIssues(missing,0).some(x=>x.message.includes('missing 不存在'))).toBe(true)
})

it('renames all trigger leaves while retaining publication meaning',()=>{
 const p=model({data_sources:{door:{},badge:{},registration:{},out:{}},services:{greet:{primitive:'P',on_event:{trigger:{and:['door',{or:['badge','registration']}]}},publish:{source:'out'}}},steps:[]})
 const renamed=parseTask(renameComponent070(p,0,['data_sources','badge'],'identity')).tasks[0]!
 expect(renamed.services.greet.on_event.trigger).toEqual({and:['door',{or:['identity','registration']}]})
 expect(renamed.services.greet.publish).toEqual({source:'out'})
})
