<script setup lang="ts">
import { computed } from 'vue'
import { Plus } from 'lucide-vue-next'
import BindingMap070 from './BindingMap070.vue'
import RequestContract070 from './RequestContract070.vue'
import ResultContract070 from './ResultContract070.vue'
import { schemaFields070 } from '../domain/task070'
import { scopeInterface070 } from '../domain/interfaces070'
import { referenceOptions, referenceLabels070, scopes, type Scope, type Path } from '../domain/task070'
import type { Dict } from '../domain/types'
const props=defineProps<{task:Dict;scope:Scope;side:'input'|'output'}>()
const emit=defineEmits<{patch:[path:Path,value:unknown];error:[message:string]}>()
const contract=computed(()=>scopeInterface070(props.task,props.scope))
const owner=computed(()=>scopes(props.task).find(s=>s.key===props.scope.parent)||scopes(props.task)[0]!)
const outputKey=computed(()=>props.scope.kind==='arbitration'?'inputs':'result')
const hints=computed(()=>props.scope.value.request_schema?schemaFields070(props.scope.value.request_schema):contract.value.inputs.filter(p=>p.path.startsWith('context.')).map(p=>({name:p.name.split('.')[0]!,summary:'内部通过 '+p.path+' 读取'})).filter((h,i,all)=>all.findIndex(v=>v.name===h.name)===i))
function patch(key:string,value:unknown){emit('patch',[...props.scope.path,key],value)}
function exportChannel(path:string,name:string){const value={...(props.scope.value[outputKey.value]||{})};let key=name;for(let i=2;Object.hasOwn(value,key);i++)key=name+'_'+i;value[key]={from:path};patch(outputKey.value,value)}
function addUsedInputs(){const value=props.scope.value.request_schema||{},properties={...value.properties};for(const p of contract.value.inputs)if(p.path.startsWith('request.')&&!Object.hasOwn(properties,p.name.split('.')[0]!))properties[p.name.split('.')[0]!]={type:'any'};patch('request_schema',{...value,type:'object',properties})}
</script>
<template>
 <section class="scope-interface-editor070" :aria-label="side==='input'?'输入接口配置':'输出接口配置'">
  <h3>{{ side==='input'?'输入接口':scope.kind==='arbitration'?'判断输入':'输出接口' }}</h3>
  <template v-if="side==='input'">
   <p class="hint070">左侧 Dock 汇总本层接收的数据。内部步骤新增引用后，这里会同步显示。</p>
   <ul class="interface-used070"><li v-for="port in contract.inputs" :key="port.path"><code>{{ port.path }}</code><span>{{ port.declared?'已定义':'内部正在使用' }}</span></li></ul>
   <p v-if="scope.kind==='service'&&scope.value.primitive" class="hint070">输入字段由原语接口声明。每次调用的输入值在调用步骤中配置。</p>
   <template v-else-if="scope.kind==='service'">
    <RequestContract070 :value="scope.value.request_schema" @change="patch('request_schema',$event)" @error="emit('error',$event)"/>
    <button v-if="contract.inputs.some(p=>p.path.startsWith('request.')&&!p.declared)" class="text-button" @click="addUsedInputs"><Plus :size="13"/>将内部请求字段加入接口</button>
    <p class="hint070">调用步骤负责提供输入值；服务内部通过 request.字段名读取。</p>
   </template>
   <template v-else-if="scope.kind==='group'&&task.graph_version===2"><RequestContract070 namespace="context" :value="scope.value.request_schema" @change="patch('request_schema',$event)" @error="emit('error',$event)"/><BindingMap070 :schema="scope.value.request_schema" label="流程输入" :hints="hints" :value="scope.value.context" :options="referenceOptions(task,owner,scope.value.step_id).filter(path=>!scope.value.on_intent||/^(context|input|sources)\./.test(path))" :labels="referenceLabels070(task,owner)" guide="为本层输入选择外部来源。内部通过 context.字段名读取；内部使用的新字段会出现在上方，选择参数提示可补充映射。" @change="patch('context',$event)" @error="emit('error',$event)"/></template>
   <p v-else class="hint070">{{ scope.kind==='arbitration'?'本次事件由订阅的数据源提供，准备步骤可读取 event 和 context。右侧 Dock 配置交给仲裁器的判断输入。':'此流程保留旧版执行规则，请在任务设置中升级图执行规则后配置命名输入。' }}</p>
  </template>
  <template v-else>
   <template v-if="scope.kind==='service'&&scope.value.primitive"><p class="hint070">输出通道由原语声明，所有调用共享同一接口。</p><ul class="interface-used070"><li v-for="port in contract.outputs" :key="port.name"><code>{{ port.name }}</code></li></ul></template>
   <template v-else>
    <BindingMap070 :output="scope.kind!=='arbitration'" :label="scope.kind==='arbitration'?'判断输入':'返回通道'" :value="scope.value[outputKey]" :options="referenceOptions(task,scope)" :labels="referenceLabels070(task,scope)" guide="选择内部步骤的结果并命名，只有这里列出的通道会对外提供。内部新输出可通过下方按钮加入。" @change="patch(outputKey,$event)" @error="emit('error',$event)"/>
    <ResultContract070 v-if="scope.kind!=='arbitration'" :value="scope.value.result_channels" :mapping="scope.value.result" @change="patch('result_channels',$event)"/>
    <div v-if="contract.candidates.length" class="interface-candidates070"><strong>内部步骤的可用输出</strong><button v-for="candidate in contract.candidates" :key="candidate.path" class="text-button" :aria-label="'导出 '+candidate.label" :disabled="Object.values(scope.value[outputKey]||{}).some((v:any)=>v?.from===candidate.path||v?.$ref===candidate.path)" @click="exportChannel(candidate.path,candidate.name)"><Plus :size="13"/>{{ candidate.label }}</button></div>
   </template>
  </template>
 </section>
</template>
