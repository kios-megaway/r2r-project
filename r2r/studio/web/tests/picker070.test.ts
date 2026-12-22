import { expect, it } from 'vitest'
import { pickerDisplay070, pickerTree070, pickerRows070, pickerAncestors070, filterPickerTree070 } from '../src/domain/picker070'
import { bindScopeInput070, referenceLabels070, referenceOptions, scopes } from '../src/domain/task070'
import { parseTask } from '../src/domain/document'
import { stringify, parse } from 'yaml'
it('builds a path tree with selectable objects, distinct owners and deduplicated leaves',()=>{
 const tree=pickerTree070(['steps.capture.result','steps.capture.result.image','steps.other.result.image','sources.frame.data.image','context.intent.slots','request','request.goal','steps.capture.result.image'])
 expect(tree.map(node=>node.label)).toEqual(['步骤输出','数据源','流程输入与意图','本次服务请求'])
 const capture=tree[0]!.children[0]!
 expect(capture.label).toBe('capture')
 expect(capture.children[0]!.label).toBe('result')
 expect(capture.children[0]!.value).toBe('steps.capture.result')
 expect(capture.children[0]!.children).toHaveLength(1)
 expect(capture.children[0]!.children[0]!.value).toBe('steps.capture.result.image')
 expect(tree[0]!.children[1]!.children[0]!.children[0]!.value).toBe('steps.other.result.image')
 expect(tree[3]!.value).toBe('request')
 expect(tree[3]!.children[0]!.value).toBe('request.goal')
})
it('groups primitive namespaces and signal emitters in the same tree model',()=>{
 const tree=pickerTree070(['R2R.Mock.Camera','R2R.Mock.VLA','capture.__success__','infer.__success__'],'identifier')
 expect(tree.map(node=>node.label)).toEqual(['R2R','capture','infer'])
 expect(tree[0]!.children[0]!.children.map(node=>node.label)).toEqual(['Camera','VLA'])
 expect(tree[1]!.children[0]!.value).toBe('capture.__success__')
})
it('search preserves path ancestors and visible keyboard order follows expanded nodes',()=>{
 const tree=pickerTree070(['steps.ask.result','steps.ask.result.ready','steps.ask.result.value','steps.other.result.ready'])
 const ancestors=pickerAncestors070(tree,'steps.ask.result.ready')
 expect(ancestors).toHaveLength(4)
 expect(pickerRows070(tree,new Set()).map(row=>row.node.label)).toEqual(['步骤输出'])
 const rows=pickerRows070(tree,new Set(ancestors))
 expect(rows.map(row=>row.node.label)).toEqual(['步骤输出','ask','result','ready','value','other'])
 expect(rows[3]!.depth).toBe(4)
 const filtered=filterPickerTree070(tree,'ask.result.ready')
 expect(pickerRows070(filtered,new Set(),true).map(row=>row.node.label)).toEqual(['步骤输出','ask','result','ready'])
 expect(filterPickerTree070(tree,'missing')).toEqual([])
 expect(filterPickerTree070(tree,'步骤输出')).toEqual(tree)
 expect(pickerAncestors070(tree,'unknown')).toEqual([])
})
it('scope inputs can be wired to nested groups and leaves without a control dependency',()=>{
 const task={id:'nested',graph_version:2,context:{goal:'hello'},services:{s:{request_schema:{type:'object',properties:{audio:{type:'object'}}},steps:[{step_id:'listen',action:'P'}],result:{}}},steps:[{step_id:'inner',steps:[{step_id:'work',action:'P'}]},{step_id:'leaf',service:'s',request:{}}]}
 const parsed=parseTask(stringify({tasks:[task]})),scope=scopes(task)[0]!
 expect(referenceOptions(task,scope)).toContain('context.goal')
 const next=parse(bindScopeInput070(parsed,0,scope,'context.goal','inner','goal')).tasks[0]
 expect(next.steps[0].context).toEqual({goal:'${context.goal}'})
 expect(next.steps[0].depends_on).toBeUndefined()
 expect(referenceOptions(task,scopes(task).find(s=>s.kind==='service')!)).toContain('request.audio')
 expect(()=>bindScopeInput070(parsed,0,scope,'steps.inner.result','leaf','goal')).toThrow()
})

it('labels owners by name and id while keeping stored paths and tree identity stable',()=>{
 const options=['steps.ask.result.ready','steps.other.result.ready','sources.speech.data.text']
 const labels={'steps.ask':'询问饮品（ask）','steps.other':'询问饮品（other）','sources.speech':'访客语音（speech）'}
 const tree=pickerTree070(options,'reference',labels)
 expect(tree[0]!.children.map(n=>n.label)).toEqual(['询问饮品（ask）','询问饮品（other）'])
 expect(pickerAncestors070(tree,options[0]!)).toEqual(pickerAncestors070(pickerTree070(options),options[0]!))
 expect(pickerDisplay070(options[0]!,'reference',labels)).toBe('询问饮品（ask）.result.ready')
 expect(pickerDisplay070('ask','identifier',labels)).toBe('询问饮品（ask）')
 expect(pickerDisplay070('ask.__success__','identifier',labels)).toBe('询问饮品（ask）.__success__')
 expect(pickerTree070(['ask','ask.__success__'],'identifier',labels)[0]!.label).toBe('询问饮品（ask）')
 expect(filterPickerTree070(tree,'询问饮品')).toHaveLength(1)
 expect(filterPickerTree070(tree,'ask.result.ready')).toHaveLength(1)
 expect(pickerTree070(['asr'],'identifier',{asr:'语音识别（asr）'})[0]!.label).toBe('语音识别（asr）')
})

it('resolves labels in the reference owner scope including shadowed service and source names',()=>{
 const task={id:'task',services:{s:{name:'顶层服务',primitive:'P'}},data_sources:{speech:{name:'顶层话语'}},steps:[{step_id:'capture',name:'顶层采集',action:'P'},{step_id:'group',services:{s:{name:'内部服务',primitive:'P'}},data_sources:{speech:{name:'内部话语'}},steps:[{step_id:'capture',name:'内部采集',action:'P'}]}]}
 const all=scopes(task),parent=referenceLabels070(task,all[0]!),child=referenceLabels070(task,all.find(s=>s.kind==='group')!)
 expect(parent['steps.capture']).toBe('顶层采集（capture）')
 expect(child['steps.capture']).toBe('内部采集（capture）')
 expect(parent.s).toBe('顶层服务（s）');expect(child.s).toBe('内部服务（s）')
 expect(parent['sources.speech']).toBe('顶层话语（speech）');expect(child['sources.speech']).toBe('内部话语（speech）')
})

it('does not confuse a service ID with a reference namespace',()=>{
 const labels={steps:'步骤服务（steps）',request:'请求服务（request）','steps.ask':'询问（ask）'}
 expect(pickerTree070(['steps.ask.result','request'],'reference',labels).map(n=>n.label)).toEqual(['步骤输出','本次服务请求'])
 expect(pickerDisplay070('request','reference',labels)).toBe('request')
 expect(pickerDisplay070('request','identifier',labels)).toBe('请求服务（request）')
})


it('canonical data source payloads have the same named picker group as legacy sources',()=>{
 const labels={'data_sources.camera':'相机（camera）'}
 expect(pickerDisplay070('data_sources.camera.image','reference',labels)).toBe('相机（camera）.image')
 const tree=pickerTree070(['data_sources.camera','data_sources.camera.image'],'reference',labels)
 expect(tree[0]!.label).toBe('数据源')
 expect(tree[0]!.children[0]!.value).toBe('data_sources.camera')
 expect(tree[0]!.children[0]!.label).toBe('相机（camera）')
})
