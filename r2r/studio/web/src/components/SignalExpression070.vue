<script setup lang="ts">
import { computed } from 'vue'
import { Plus, X } from 'lucide-vue-next'
import ReferencePicker070 from './ReferencePicker070.vue'
const props=defineProps<{modelValue:any;options:string[];labels?:Record<string,string>}>()
const emit=defineEmits<{'update:modelValue':[value:any]}>()
const mode=computed(()=>typeof props.modelValue==='string'?'signal':Array.isArray(props.modelValue)?'array':props.modelValue&&typeof props.modelValue==='object'?['and','or','not'].find(k=>k in props.modelValue)||('step' in props.modelValue?'delay':'custom'):'custom')
const children=computed<any[]>(()=>Array.isArray(props.modelValue)?props.modelValue:props.modelValue?.[mode.value]||[])
function changeMode(value:string){emit('update:modelValue',value==='signal'?'':value==='not'?{not:''}:value==='delay'?{step:'',delay_ms:0}:{[value]:['','']})}
function child(i:number,value:any){const copy=[...children.value];copy[i]=value;emit('update:modelValue',mode.value==='array'?copy:{...props.modelValue,[mode.value]:copy})}
function remove(i:number){emit('update:modelValue',mode.value==='array'?children.value.filter((_:any,n:number)=>n!==i):{...props.modelValue,[mode.value]:children.value.filter((_:any,n:number)=>n!==i)})}
</script>
<template>
 <div class="signal-expression070">
  <select aria-label="信号逻辑" :value="mode" @change="changeMode(($event.target as HTMLSelectElement).value)"><option value="signal">收到一个信号</option><option value="and">全部满足（AND）</option><option value="or">任一满足（OR）</option><option value="not">条件取反（NOT）</option><option value="delay">信号到达后延迟</option><option v-if="mode==='array'" value="array">全部满足（现有数组）</option><option v-if="mode==='custom'" value="custom">保留现有扩展条件</option></select>
  <ReferencePicker070 v-if="mode==='signal'" :model-value="modelValue" :options="options" :labels="labels" label="信号来源" kind="identifier" @update:model-value="emit('update:modelValue',$event)"/>
  <template v-else-if="['and','or','array'].includes(mode)"><div v-for="(value,i) in children" :key="i" class="signal-child070"><SignalExpression070 :model-value="value" :options="options" :labels="labels" @update:model-value="child(i,$event)"/><button class="icon-button" aria-label="删除信号条件" @click="remove(i)"><X :size="13"/></button></div><button class="text-button" @click="emit('update:modelValue',mode==='array'?[...children,'']:{...modelValue,[mode]:[...children,'']})"><Plus :size="12"/>添加条件</button></template>
  <SignalExpression070 v-else-if="mode==='not'" :model-value="modelValue.not" :options="options" :labels="labels" @update:model-value="emit('update:modelValue',{...modelValue,not:$event})"/>
  <template v-else-if="mode==='delay'"><ReferencePicker070 :model-value="modelValue.step" :options="options" :labels="labels" label="信号来源" kind="identifier" @update:model-value="emit('update:modelValue',{...modelValue,step:$event})"/><label class="property070">延迟（ms）<input type="number" min="0" :value="modelValue.delay_ms" @change="emit('update:modelValue',{...modelValue,delay_ms:Number(($event.target as HTMLInputElement).value)})"/></label></template>
  <p v-else class="hint070">此扩展条件原样保留。可在“完整组件配置”中编辑，或选择上面的逻辑重新配置。</p>
 </div>
</template>
