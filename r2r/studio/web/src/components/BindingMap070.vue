<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { stringify } from 'yaml'
import { Plus, X } from 'lucide-vue-next'
import ReferencePicker070 from './ReferencePicker070.vue'
import ParameterValue070 from './ParameterValue070.vue'
import { referencePath070 } from '../domain/task070'
import { parameterSchema070, parameterError070 } from '../domain/parameters070'
import { parseSection } from '../domain/document'
import type { Arg, Dict } from '../domain/types'
const props=defineProps<{value?:Dict|string;options:string[];labels?:Record<string,string>;label:string;hints?:Arg[];guide?:string;schema?:Dict;output?:boolean;fieldsOnly?:boolean}>()
const emit=defineEmits<{change:[value:Dict|string];error:[message:string]}>()
interface Row {key:string;mode:'value'|'from';text:string;fallback:string;original?:Dict;custom?:boolean;useDefault?:boolean}
const rows=ref<Row[]>([]),whole=ref(false),wholeFrom=ref(''),wholeDefault=ref(''),wholeUseDefault=ref(false)
const fields=computed(()=>parameterSchema070(props.schema,props.hints).properties as Dict)
const selectable=computed(()=>!props.output&&Object.keys(fields.value).length>0)
const allowCustom=computed(()=>props.schema?.additionalProperties!==false)
function setKey(row:Row,value:string){row.custom=value==='@custom';row.key=row.custom?'':value}
function readValue(row:Row){try{return literal(row.text)}catch{return undefined}}
function setValue(row:Row,value:any){row.text=value===undefined?'':stringify(value).trimEnd()}
watch(()=>props.value,value=>{
 whole.value=!!referencePath070(value)
 wholeFrom.value=referencePath070(value)||''
 wholeUseDefault.value=!!(value&&typeof value==='object'&&'default' in value)
 wholeDefault.value=value&&typeof value==='object'&&'default' in value?stringify(value.default).trimEnd():''
 rows.value=Object.entries(value&&typeof value==='object'?value:{}).map(([key,v])=>({key,mode:referencePath070(v)?'from':'value',text:referencePath070(v)||stringify(v).trimEnd(),fallback:v&&typeof v==='object'&&'default' in v?stringify(v.default).trimEnd():'',useDefault:!!(v&&typeof v==='object'&&'default' in v),original:v&&typeof v==='object'&&('from' in v||'$ref' in v)?v:undefined}))
},{immediate:true,deep:true})
function addHint(hint:Arg){
 if(whole.value || rows.value.some(row=>row.key===hint.name))return
 rows.value.push({key:hint.name,mode:'value',text:hint.default===undefined?'':stringify(hint.default).trimEnd(),fallback:''})
}
function literal(text:string){return parseSection('value:\n'+text.split('\n').map(line=>'  '+line).join('\n'),'object').value}
function readDefault(text:string){try{return literal(text)}catch{return undefined}}
function field(key:string):Dict|undefined{return fields.value[key]}
function apply(){try{
 if(whole.value){
  if(props.fieldsOnly)throw new Error('此处请逐项配置参数')
  if(!wholeFrom.value.trim())throw new Error(props.output?'请选择整体输出的来源':'请选择整体输入的来源')
  const next:Dict={...(props.value&&typeof props.value==='object'&&referencePath070(props.value)?props.value:{}),from:wholeFrom.value.trim()}
  delete next.$ref;delete next.default
  if(wholeUseDefault.value&&wholeDefault.value.trim()){const value=literal(wholeDefault.value),error=parameterError070(value,props.schema,'整体引用默认值');if(error)throw new Error(error);next.default=value}
  emit('change',Object.keys(next).length===1?'${'+next.from+'}':next);return
 }
 const result:Dict={}
 for(const row of rows.value){if(!row.key.trim()||['__proto__','constructor','prototype'].includes(row.key))throw new Error(props.output?'输出通道名不能为空或使用保留名称':'输入字段名不能为空或使用保留名称');if(row.key in result)throw new Error(props.output?'输出通道名不能重复':'输入字段名不能重复');if(row.mode==='from'&&!row.text.trim())throw new Error('引用来源不能为空');if(row.mode==='from'&&row.useDefault&&row.fallback.trim()){const error=parameterError070(literal(row.fallback),field(row.key),row.key+' 默认值');if(error)throw new Error(error)}if(row.mode==='value'){const error=parameterError070(literal(row.text),field(row.key),row.key);if(error)throw new Error(error)}result[row.key]=row.mode==='from'?{...row.original,from:row.text.trim(),...(row.useDefault&&row.fallback.trim()?{default:literal(row.fallback)}:{})}:literal(row.text);if(row.mode==='from'){delete result[row.key].$ref;if(!row.useDefault||!row.fallback.trim())delete result[row.key].default;if(Object.keys(result[row.key]).length===1)result[row.key]='${'+result[row.key].from+'}'}}
 if(props.schema?.additionalProperties===false)for(const key of Object.keys(result))if(!Object.hasOwn(fields.value,key))throw new Error('接口未声明字段：'+key)
 for(const name of props.schema?.required||[])if(!(name in result)&&field(name)?.default===undefined)throw new Error('请填写必填输入：'+name)
 emit('change',result)
}catch(e){emit('error',String(e instanceof Error?e.message:e))}}
</script>
<template>
 <section class="binding070"><div class="binding070-heading"><strong>{{ label }}</strong><label v-if="!fieldsOnly"><input v-model="whole" type="checkbox"/>整体引用</label></div>
 <p class="hint070">{{ guide || (schema?'按接口填写输入，或选择上游输出作为来源。星号表示必填。':'接口描述不完整，以下为兼容编辑。字段可参考提示，复杂固定值使用 YAML。') }}</p>
 <div v-if="hints?.length" class="binding070-hints"><span>{{ schema?'接口参数 · 点击添加':'请求参数提示 · 点击添加' }}</span><button v-for="hint in hints" :key="hint.name" class="text-button" :title="[hint.type,hint.summary].filter(Boolean).join(' · ')" :disabled="whole||rows.some(row=>row.key===hint.name)" @click="addHint(hint)">{{ hint.name }}{{ hint.type?' · '+hint.type:'' }}{{ hint.required?' *':'' }}</button><p v-for="hint in hints.filter(h=>!rows.some(row=>row.key===h.name))" :key="'help-'+hint.name" class="hint070 field-help070"><strong>{{ hint.name }}</strong> · {{ hint.summary || '未提供参数说明，请查看服务内部的引用位置。' }}</p></div>

 <template v-if="whole"><strong>{{ output?'输出来源':'输入来源' }}</strong><ReferencePicker070 v-model="wholeFrom" :options="options" :labels="labels" :label="output?'输出来源':'输入来源'"/><label class="property070 inline070"><input v-model="wholeUseDefault" type="checkbox"/>缺少来源时使用默认值</label><ParameterValue070 v-if="wholeUseDefault&&schema" :model-value="readDefault(wholeDefault)" :schema="{type:'object',...parameterSchema070(schema,hints)}" label="整体引用默认值" @update:model-value="wholeDefault=stringify($event).trimEnd()" @error="emit('error',$event)"/><textarea v-else-if="wholeUseDefault" v-model="wholeDefault" aria-label="整体引用默认值 YAML" rows="2"/></template>
 <template v-else><div v-for="(row,i) in rows" :key="i" class="binding070-row">
   <div><select v-if="selectable&&!row.custom" :value="row.key" aria-label="输入字段名" @change="setKey(row,($event.target as HTMLSelectElement).value)"><option value="" disabled>选择参数</option><option v-for="(definition,key) in fields" :key="key" :value="key" :disabled="rows.some(other=>other!==row&&other.key===key)">{{ key }}{{ definition.type?' · '+definition.type:'' }}{{ schema?.required?.includes(key)?' *':'' }}</option><option v-if="row.key&&!Object.hasOwn(fields,row.key)" :value="row.key">{{ row.key }}（现有字段）</option><option v-if="allowCustom" value="@custom">定义新字段…</option></select><input v-else v-model="row.key" :aria-label="output?'输出通道名':'输入字段名'" :placeholder="output?'为对外通道命名':'输入新字段名'"/><select v-model="row.mode" :aria-label="output?'输出方式':'输入方式'"><option value="value">固定值</option><option value="from">来源引用</option></select><button class="icon-button" :aria-label="output?'移除此输出':'移除此输入'" @click="rows.splice(i,1)"><X :size="13"/></button></div>
   <ReferencePicker070 v-if="row.mode==='from'" v-model="row.text" :options="options" :labels="labels" label="引用路径"/>
   <ParameterValue070 v-else-if="field(row.key)" :model-value="readValue(row)" :schema="field(row.key)" :label="row.key+' 固定值'" @update:model-value="setValue(row,$event)" @error="emit('error',$event)"/>
   <textarea v-else v-model="row.text" aria-label="固定值 YAML" rows="2" spellcheck="false"/>
   <p v-if="field(row.key)" class="hint070">{{ (schema?.required||[]).includes(row.key)?'必填 · ':'' }}{{ field(row.key)?.description||field(row.key)?.title||field(row.key)?.type }}</p>
   <details v-if="row.mode==='from'"><summary>默认值</summary><label class="property070 inline070"><input v-model="row.useDefault" type="checkbox"/>缺少来源时使用默认值</label><ParameterValue070 v-if="row.useDefault&&field(row.key)" :model-value="readDefault(row.fallback)" :schema="field(row.key)" label="引用默认值" @update:model-value="row.fallback=stringify($event).trimEnd()" @error="emit('error',$event)"/><input v-else-if="row.useDefault" v-model="row.fallback" aria-label="引用默认值" placeholder="可选 YAML 值"/></details>
 </div><button v-if="output||allowCustom||Object.keys(fields).some(key=>!rows.some(row=>row.key===key))" class="text-button" @click="rows.push({key:'',mode:'value',text:'',fallback:''})"><Plus :size="12"/>{{ output?'添加输出通道':'添加输入字段' }}</button></template>
 <button class="button secondary binding070-apply" @click="apply">应用{{ label }}</button>
 </section>
</template>
