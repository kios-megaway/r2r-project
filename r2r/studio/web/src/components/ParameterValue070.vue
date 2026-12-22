<script setup lang="ts">
import { computed, ref } from 'vue'
import { stringify } from 'yaml'
import { Plus, X } from 'lucide-vue-next'
import { parseSection } from '../domain/document'
import { parameterType070 } from '../domain/parameters070'
import type { Dict } from '../domain/types'
const props=defineProps<{modelValue:any;schema?:Dict;label:string}>()
const emit=defineEmits<{'update:modelValue':[value:any];error:[message:string]}>()
const type=computed(()=>parameterType070(props.schema?.type)),advanced=ref(false),draft=ref('')
const structured=computed(()=>!props.schema?.oneOf&&!props.schema?.anyOf&&!props.schema?.allOf&&(type.value==='object'&&Object.keys(props.schema?.properties||{}).length>0||type.value==='array'&&!!props.schema?.items))
const objectValue=computed<Dict>(()=>props.modelValue&&typeof props.modelValue==='object'&&!Array.isArray(props.modelValue)?props.modelValue:{})
const hasBinding=computed(()=>props.modelValue&&typeof props.modelValue==='object'&&(typeof props.modelValue.from==='string'||typeof props.modelValue.$ref==='string'))
const compatible=computed(()=>props.modelValue===undefined||props.modelValue===null||type.value==='any'||type.value==='boolean'&&typeof props.modelValue==='boolean'||type.value==='string'&&typeof props.modelValue==='string'||['integer','number'].includes(type.value)&&typeof props.modelValue==='number'||type.value==='object'&&typeof props.modelValue==='object'&&!Array.isArray(props.modelValue)||type.value==='array'&&Array.isArray(props.modelValue))
function number(event:Event){const text=(event.target as HTMLInputElement).value;emit('update:modelValue',text===''?undefined:Number(text))}
function openYaml(){draft.value=stringify(props.modelValue??null).trimEnd();advanced.value=!advanced.value}
function applyYaml(){try{emit('update:modelValue',parseSection('value:\n'+draft.value.split('\n').map(s=>'  '+s).join('\n'),'object').value);advanced.value=false}catch(e){emit('error',e instanceof Error?e.message:String(e))}}
function setField(key:string,value:any){emit('update:modelValue',{...objectValue.value,[key]:value})}
function removeField(key:string){const next={...objectValue.value};delete next[key];emit('update:modelValue',next)}
function item(index:number,value:any){const next=[...(Array.isArray(props.modelValue)?props.modelValue:[])];next[index]=value;emit('update:modelValue',next)}
</script>
<template>
 <div class="parameter-value070">
  <template v-if="!advanced&&!hasBinding&&compatible">
   <select v-if="schema?.enum" :value="JSON.stringify(modelValue)??''" :aria-label="label" @change="emit('update:modelValue',JSON.parse(($event.target as HTMLSelectElement).value))"><option value="" disabled>请选择</option><option v-for="value in schema.enum" :key="JSON.stringify(value)" :value="JSON.stringify(value)">{{ typeof value==='string'?value:JSON.stringify(value) }}</option><option v-if="modelValue!==undefined&&!schema.enum.some((v:any)=>JSON.stringify(v)===JSON.stringify(modelValue))" :value="JSON.stringify(modelValue)">当前值：{{ modelValue }}（未在选项中）</option></select>
   <select v-else-if="type==='boolean'" :value="typeof modelValue==='boolean'?String(modelValue):''" :aria-label="label" @change="emit('update:modelValue',($event.target as HTMLSelectElement).value==='true')"><option value="" disabled>请选择</option><option value="true">是</option><option value="false">否</option></select>
   <input v-else-if="type==='string'" :value="modelValue??''" :aria-label="label" @input="emit('update:modelValue',($event.target as HTMLInputElement).value)"/>
   <input v-else-if="['integer','number'].includes(type)" type="number" :step="type==='integer'?1:'any'" :min="schema?.minimum" :max="schema?.maximum" :value="modelValue" :aria-label="label" @input="number"/>
   <div v-else-if="structured&&type==='object'" class="parameter-object070"><div v-for="(field,key) in schema?.properties||{}" :key="key"><label>{{ key }}{{ schema?.required?.includes(key)?' *':'' }}<small>{{ field.description||field.type }}</small></label><ParameterValue070 :model-value="objectValue[key]" :schema="field" :label="label+'.'+key" @update:model-value="setField(String(key),$event)" @error="emit('error',$event)"/><button v-if="Object.hasOwn(objectValue,key)" type="button" class="text-button" :aria-label="'清除 '+label+'.'+key" @click="removeField(String(key))">清除</button></div><p v-if="Object.keys(objectValue).some(key=>!Object.hasOwn(schema?.properties||{},key))" class="hint070">已保留额外字段，可展开 YAML 查看。</p></div>
   <div v-else-if="structured&&type==='array'" class="parameter-array070"><div v-for="(value,i) in Array.isArray(modelValue)?modelValue:[]" :key="i"><ParameterValue070 :model-value="value" :schema="schema?.items" :label="label+'['+i+']'" @update:model-value="item(i,$event)" @error="emit('error',$event)"/><button type="button" class="icon-button" :aria-label="'删除 '+label+'['+i+']'" @click="emit('update:modelValue',modelValue.filter((_:any,j:number)=>j!==i))"><X :size="12"/></button></div><button type="button" class="text-button" @click="emit('update:modelValue',[...(Array.isArray(modelValue)?modelValue:[]),schema?.items?.default??(parameterType070(schema?.items?.type)==='string'?'':parameterType070(schema?.items?.type)==='object'?{}:null)])"><Plus :size="12"/>添加{{ label }}项</button></div>
   <textarea v-else :value="stringify(modelValue??null).trimEnd()" :aria-label="label+' YAML'" rows="2" @change="draft=($event.target as HTMLTextAreaElement).value;applyYaml()"/>
  </template>
  <template v-if="advanced"><textarea v-model="draft" :aria-label="label+' YAML'" rows="3" spellcheck="false"/><button type="button" class="button secondary" @click="applyYaml">应用{{ label }}</button></template>
  <button v-if="structured||hasBinding||!compatible||advanced" type="button" class="text-button" @click="openYaml">{{ advanced?'收起 YAML':'展开 YAML' }}</button>
  <p v-if="hasBinding||!compatible" class="hint070">保留了现有绑定或扩展值，可展开 YAML 查看。</p>
 </div>
</template>
