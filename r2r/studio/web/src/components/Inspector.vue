<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { stringify } from 'yaml'
import { ScanEye, Settings2, FileCode2, ExternalLink, Copy, Trash2, Unplug, Info, ChevronDown, LockKeyhole } from 'lucide-vue-next'
import { catalog, title } from '../domain/catalog'
import type { Dict } from '../domain/types'
import { deps, parseSection } from '../domain/document'
import SignalExpression070 from './SignalExpression070.vue'
import { identityLabel } from '../domain/identity'
import { joinMode } from '../domain/presentation'
const props=defineProps<{step?:Dict;edge?:Dict|null;locked:string|null;text:string;task?:Dict}>()
const emit=defineEmits<{field:[path:string[],value:unknown];remove:[path:string[]];rename:[id:string];duplicate:[];delete:[];disconnect:[];dependencies:[];source:[action:string];error:[message:string]}>()
const name=ref(''),params=ref(''),milestone=ref(''),dependency=ref(''),dependencyValue=ref<any>('')
const predecessors=computed(()=>deps(props.step?.waits?.start).map(id=>({id,node:props.task?.steps.find((s:Dict)=>s.step_id===id)})))
const operationChains=computed(()=>(props.task?.steps || []).filter((s:Dict)=>s.action==='R2R.Core.OperationPipeline').flatMap((s:Dict)=>{
  if(!Array.isArray(s.params?.steps))return []
  const ids=s.params.steps.flatMap((ref:any)=>typeof ref==='string'?[ref]:[ref?.step_id,ref?.milestone].filter(Boolean))
  return ids.includes(props.step?.step_id)?[{coordinator:s.step_id,ids}]:[]
}))
const successors=computed(()=>props.task?.steps.filter((s:Dict)=>deps(s.waits?.start).includes(props.step?.step_id)).map((s:Dict)=>s.step_id)||[])
const signalLabels=computed(()=>Object.fromEntries((props.task?.steps||[]).map((s:Dict)=>['steps.'+s.step_id,identityLabel(s.name,s.step_id)])))
const signalOptions=computed(()=>(props.task?.steps||[]).filter((s:Dict)=>s.step_id!==props.step?.step_id).flatMap((s:Dict)=>[s.step_id,...['__success__','__failure__','__settled__',...(catalog.get(s.action)?.emits||[]).map(p=>p.name)].map(port=>s.step_id+'.'+port)]))
const spec=computed(()=>catalog.get(props.step?.action||''))
watch(()=>[props.step?.step_id,props.text],()=>{
 name.value=props.step?.step_id||'';params.value=stringify(props.step?.params||{})
 milestone.value=stringify(props.step?.milestone||{})
 dependencyValue.value=props.step?.waits?.start===undefined?'':JSON.parse(JSON.stringify(props.step.waits.start))
 dependency.value=props.step?.waits?.start===undefined?'':stringify({start:props.step.waits.start})
},{immediate:true})
function saveSection(kind:'params'|'milestone'){
 try{emit('field',[kind],parseSection(kind==='params'?params.value:milestone.value,'object'))}catch(e){emit('error',String(e))}
}
function saveDependency(){
 try{
  if(!dependency.value.trim()){emit('remove',['waits','start']);return}
  const value=parseSection(dependency.value,'object')
  if(Object.keys(value).length!==1||!('start'in value))throw new Error('只允许 start 字段')
  emit('field',['waits','start'],value.start)
 }catch(e){emit('error',String(e))}
}
function changeBackground(event:Event){
 const enabled=(event.target as HTMLInputElement).checked
 if(enabled && props.step?.milestone?.enabled!==false && props.step?.milestone){emit('error','有限 Milestone 不兼容 background；请先停用校验或改用常驻验证服务。');(event.target as HTMLInputElement).checked=false;return}
 if(enabled)emit('field',['background'],true);else emit('remove',['background'])
}
function toggleMilestone(event:Event){
 const enabled=(event.target as HTMLInputElement).checked
 if(props.step?.milestone){emit('field',['milestone','enabled'],enabled);return}
 emit('field',['milestone'],{enabled:true,inputs:{},criteria:[{id:'goal_satisfied',description:'请填写可以从图像观察的目标条件'}],on_fail:'fail',on_uncertain:'fail',on_error:'fail'})
}
function typedChange(name:string,type:string|undefined,event:Event){
 const element=event.target as HTMLInputElement
 const value=['int','integer','float','double','number'].includes(type||'')?Number(element.value):element.value
 if(typeof value==='number'&&(!Number.isFinite(value)||!element.value.trim())){emit('error','请输入有效数字');return}
 emit('field',['params',name],value)
}
</script>
<template>
  <aside class="inspector">
    <header class="panel-heading"><Settings2 :size="15"/><span>节点属性</span><span class="muted small">INSPECTOR</span></header>
    <div v-if="edge" class="inspector-scroll">
      <div class="selected-type">CONNECTION</div><h2>连接详情</h2>
      <dl class="edge-details"><dt>源节点</dt><dd>{{ edge.source }}</dd><dt>目标节点</dt><dd>{{ edge.target }}</dd><dt>语义</dt><dd>{{ edge.data?.kind==='data'?'数据隧道':edge.data?.kind==='operation'?'常驻操作顺序':'启动 / 成功依赖' }}</dd><dt>隧道 / 条件</dt><dd>{{ edge.label }}</dd></dl>
      <p class="hint">断开数据线只移除该消费者的输入，生产者输出与其他消费者保持不变。</p>
      <button class="button danger-outline full" :disabled="!!locked || edge.data?.kind==='operation'" @click="emit('disconnect')"><Unplug :size="14"/>断开连接</button>
      <p v-if="edge.data?.kind==='operation'" class="hint">操作链请在 coordinator 的参数中编辑。</p>
    </div>
    <div v-else-if="step" class="inspector-scroll">
      <div class="selected-type">{{ step.foreach?'EXPERIMENTAL GROUP':'PRIMITIVE' }}</div>
      <h2>{{ step.name||(step.foreach?'有界 foreach':title(step.action||'未知')) }}</h2>
      <p class="action-label">{{ step.action || 'foreach' }}</p>
      <button v-if="step.action" class="button secondary full" @click="emit('source',step.action)"><FileCode2 :size="14"/>查看 Python 源码</button>
      <p v-if="locked" class="notice"><LockKeyhole :size="14"/>{{ locked }}</p>
      <section class="property-section">
        <label class="property070">显示名称<input :value="step.name||''" :disabled="!!locked" @change="emit('field',['name'],($event.target as HTMLInputElement).value.trim())"/></label><details><summary>内部标识（自动生成）</summary><label for="step-id">步骤 ID</label>
        <div class="inline-input"><input id="step-id" v-model="name" :disabled="!!locked" @keydown.enter="emit('rename',name)"/><button :disabled="!!locked || name===step.step_id" @click="emit('rename',name)">更新标识</button></div></details>
        <label class="check-row"><input type="checkbox" :checked="step.background===true" :disabled="!!locked" @change="changeBackground"/><span>后台常驻 <small>不等同于 READY</small></span></label>
        <div class="source-badge"><Info :size="13"/>{{ spec?.declared?'本地源码 spec 快照 · 不代表在线可用':'未解析 spec · 不猜测接口' }}</div>
      </section>
      <section class="property-section">
        <h3>参数 <span>{{ spec?.args.length || 0 }}</span></h3>
        <template v-for="arg in spec?.args || []" :key="arg.name">
          <div v-if="!['object','array'].includes(arg.type || '')" class="param-field">
            <label :for="'arg-'+arg.name">{{ arg.name }}<span v-if="arg.required" class="required"> *</span><small>{{ arg.type }}</small></label>
            <select v-if="arg.enum" :id="'arg-'+arg.name" :disabled="!!locked" :value="JSON.stringify(step.params?.[arg.name] ?? arg.default)" @change="emit('field',['params',arg.name],JSON.parse(($event.target as HTMLSelectElement).value))">
              <option disabled value="">未设置</option><option v-for="value in arg.enum" :key="JSON.stringify(value)" :value="JSON.stringify(value)">{{ value }}</option>
            </select>
            <select v-else-if="['bool','boolean'].includes(arg.type||'')" :id="'arg-'+arg.name" :disabled="!!locked" :value="String(step.params?.[arg.name] ?? arg.default ?? '')" @change="emit('field',['params',arg.name],($event.target as HTMLSelectElement).value==='true')"><option disabled value="">未设置</option><option value="true">true</option><option value="false">false</option></select>
            <input v-else :type="['int','integer','float','double','number'].includes(arg.type||'')?'number':'text'" :step="['int','integer'].includes(arg.type||'')?1:'any'" :id="'arg-'+arg.name" :disabled="!!locked" :value="step.params?.[arg.name] ?? ''" :placeholder="arg.default!==undefined?'默认 '+String(arg.default):'未设置'" @change="typedChange(arg.name,arg.type,$event)"/>
          </div>
        </template>
        <details :open="step.action==='R2R.Core.OperationPipeline'"><summary><FileCode2 :size="13"/>完整 params · YAML<ChevronDown :size="13"/></summary><textarea v-model="params" :disabled="!!locked" spellcheck="false" aria-label="完整参数 YAML" rows="9"/><button class="button small-button" :disabled="!!locked" @click="saveSection('params')">应用参数</button><p class="hint">对象/数组用 YAML 编辑；不会自动解释业务目标。</p></details>
      </section>
      <section class="property-section">
        <h3>任务内步骤依赖<button class="text-button" @click="emit('dependencies')">查看依赖图</button></h3>
        <div v-for="chain in operationChains" :key="chain.coordinator" class="operation-dependency-note"><strong>常驻操作次序 · {{ chain.coordinator }}</strong><p>{{ chain.ids.join(' → ') }}</p><small>由关联操作结果推进，不是 waits.start 启动关系。</small></div>
        <div class="dependency-summary">
          <strong>{{ joinMode(step.waits?.start) || (predecessors.length?'单一前置':'无前置条件') }}</strong>
          <div v-for="pre in predecessors" :key="pre.id"><code>{{ pre.id }}</code><small>{{ !pre.node?'未解析':pre.node.background?'等待启动，不是 READY':pre.node.milestone?.enabled!==false&&pre.node.milestone?'等待校验后完成':'等待成功' }}</small></div>
          <p>后续步骤：{{ successors.join('、') || '无显式下游' }}</p>
        </div>
        <fieldset class="legacy-signal-editor070" :disabled="!!locked"><SignalExpression070 v-model="dependencyValue" :options="signalOptions" :labels="signalLabels"/><button class="button small-button" @click="dependencyValue?emit('field',['waits','start'],dependencyValue):emit('remove',['waits','start'])">应用依赖</button></fieldset>
        <details><summary>高级依赖 YAML</summary><textarea v-model="dependency" :disabled="!!locked" spellcheck="false" aria-label="启动依赖 YAML" rows="3" placeholder="start: upstream_step"/><button class="button small-button" :disabled="!!locked" @click="saveDependency">应用依赖 YAML</button></details><p class="hint">多个前置条件需显式 AND / OR。常驻上游仅表示已启动。</p>
      </section>
      <section class="property-section milestone-properties">
        <h3><ScanEye :size="16"/> Milestone</h3>
        <label class="check-row"><input type="checkbox" :checked="!!step.milestone && step.milestone.enabled!==false" :disabled="!!locked || step.background===true" @change="toggleMilestone"/><span>启用有限步骤校验</span></label>
        <p v-if="step.background" class="hint">常驻原语使用独立的 ResidentMilestone 和操作序列，不支持直接附加此字段。</p>
        <template v-if="step.milestone">
          <div class="milestone-summary"><b>{{ step.milestone.criteria?.length || 0 }}</b> 条判据 <span>{{ step.milestone.inputs?.image || '图像未连接' }}</span></div>
          <textarea v-model="milestone" :disabled="!!locked" spellcheck="false" aria-label="Milestone YAML" rows="12"/>
          <button class="button small-button" :disabled="!!locked" @click="saveSection('milestone')">应用校验配置</button>
          <button class="text-button danger-text" :disabled="!!locked" @click="emit('remove',['milestone'])">移除附件</button>
        </template>
        <p class="hint">API / Key 继承执行节点全局配置。属性编辑不读取密钥。</p>
      </section>
      <section class="property-section node-actions"><button class="button" :disabled="!!locked || !!step.foreach" @click="emit('duplicate')"><Copy :size="14"/>复制</button><button class="button danger-outline" :disabled="!!locked" @click="emit('delete')"><Trash2 :size="14"/>删除</button></section>
      <p class="source-path" v-if="spec">{{ spec.source }}<br/>接口哈希 {{ spec.sourceHash.slice(0,12) }}</p>
    </div>
    <div v-else class="inspector-empty"><div class="empty-icon"><Settings2 :size="28"/></div><h3>选择一个节点</h3><p>在画布中选择原语，编辑参数、端口和校验条件。</p><div class="inspector-help"><span>01</span> 添加原语<br/><span>02</span> 连接输入与输出<br/><span>03</span> 校验并导出 YAML</div><p class="hint">编辑不会触发动作；执行请使用运行面板。</p></div>
  </aside>
</template>
