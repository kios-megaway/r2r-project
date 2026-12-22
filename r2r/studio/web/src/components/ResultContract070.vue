<script setup lang="ts">
import { ref, watch } from 'vue'
import type { Dict, Port } from '../domain/types'
const props=defineProps<{value?:Port[];mapping?:Dict}>()
const emit=defineEmits<{change:[value:Port[]|undefined]}>()
const fields=ref<Port[]>([])
const types=['any','string','integer','number','boolean','object','array','null']
watch(()=>[props.value,props.mapping],()=>{
 const names=[...new Set([...Object.keys(props.mapping||{}),...(props.value||[]).map(p=>p.name)])]
 fields.value=names.map(name=>({...props.value?.find(p=>p.name===name),name,type:props.value?.find(p=>p.name===name)?.type||'any',required:props.value?.find(p=>p.name===name)?.required!==false}))
},{immediate:true,deep:true})
</script>
<template>
 <details class="advanced070 result-contract070"><summary>输出接口定义 · {{ fields.length }} 个通道</summary>
  <p class="hint070">通道名称来自返回通道映射。选择类型和必填项，运行时会校验实际返回的数据。</p>
  <p v-if="!fields.length" class="hint070">先在返回通道中选择内部输出并命名，再定义通道类型。</p>
  <div v-for="field in fields" :key="field.name" class="contract-field070">
   <label class="property070">{{ field.name }}<select v-model="field.type" :aria-label="field.name+' 通道类型'"><option v-for="type in types" :key="type" :value="type">{{ type }}</option><option v-if="!types.includes(field.type!)" :value="field.type">{{ field.type }}</option></select></label>
   <label class="inline070"><input v-model="field.required" type="checkbox" :aria-label="field.name+' 通道必填'"/>必须返回此通道</label>
   <p v-if="!Object.hasOwn(mapping||{},field.name)" class="hint070">此通道尚未配置来源，请补充返回映射或移除此声明。</p>
   <button v-if="!Object.hasOwn(mapping||{},field.name)" class="text-button" @click="fields=fields.filter(p=>p.name!==field.name)">移除 {{ field.name }} 声明</button>
  </div>
  <div class="inline070"><button class="button secondary" @click="emit('change',fields.map(p=>({...p})))">应用输出接口</button><button v-if="value" class="text-button" @click="emit('change',undefined)">移除输出接口定义</button></div>
 </details>
</template>
