<script setup lang="ts">
import { computed, ref, watch } from 'vue'
import { stringify } from 'yaml'
import { Plus, X } from 'lucide-vue-next'
import ReferencePicker070 from './ReferencePicker070.vue'
import ParameterValue070 from './ParameterValue070.vue'
import { parseSection } from '../domain/document'
import { parameterError070 } from '../domain/parameters070'
import type { Arg, Dict } from '../domain/types'
const props=defineProps<{value?:Dict;fields?:Arg[]}>(),emit=defineEmits<{change:[value:Dict];remove:[];error:[message:string]}>()
const field=ref(''),rows=ref<{name:string;value:string}[]>([])
const definition=computed(()=>props.fields?.find(p=>p.name===field.value))
watch(()=>props.value,value=>{field.value=value?.field||'';rows.value=Object.entries(value?.cases||{}).map(([name,value])=>({name,value:stringify(value).trimEnd()}))},{immediate:true,deep:true})
function literal(text:string){return parseSection('value:\n'+text.split('\n').map(s=>'  '+s).join('\n'),'object').value}
function parsed(text:string){try{return literal(text)}catch{return undefined}}
function apply(){try{if(!field.value.trim())throw new Error('请选择要判断的结果字段');if(rows.value.length<2||rows.value.length>32)throw new Error('分支数量为 2–32 个');const cases:Dict={};for(const row of rows.value){if(!/^[A-Za-z_][A-Za-z0-9_-]{0,63}$/.test(row.name)||row.name in cases)throw new Error('分支名需要有效且唯一的英文标识');const value=literal(row.value),error=parameterError070(value,definition.value,field.value);if(error)throw new Error(error);cases[row.name]=value}emit('change',{...props.value,field:field.value.trim(),cases})}catch(e){emit('error',e instanceof Error?e.message:String(e))}}
</script>
<template><section class="branches070"><p class="hint070">选择结果字段，为不同取值命名输出分支，再将分支端口连接到后级步骤。</p><label class="property070">结果字段<ReferencePicker070 v-model="field" :options="fields?.map(p=>p.name)||[]" :labels="{}" kind="identifier" label="分支结果字段" :allow-manual="!fields?.length" manual-label="补充未声明的结果字段"/></label><div v-for="(row,i) in rows" :key="i" class="branch070-row"><input v-model="row.name" aria-label="分支名称" placeholder="为分支命名"/><ParameterValue070 v-if="definition" :schema="definition" :model-value="parsed(row.value)" label="分支匹配值" @update:model-value="row.value=stringify($event).trimEnd()" @error="emit('error',$event)"/><input v-else v-model="row.value" aria-label="分支匹配值" placeholder="填写结果取值"/><button class="icon-button" aria-label="删除分支" @click="rows.splice(i,1)"><X :size="13"/></button></div><button class="text-button" @click="rows.push({name:'',value:''})"><Plus :size="12"/>添加分支</button><div class="inline070"><button class="button secondary" @click="apply">应用结果分支</button><button v-if="value" class="text-button" @click="emit('remove')">移除分支定义</button></div></section></template>
