<script setup lang="ts">
import { computed, ref } from 'vue'
import { Plus, X } from 'lucide-vue-next'
import ReferencePicker070 from './ReferencePicker070.vue'
const props=withDefaults(defineProps<{modelValue?:string[];options:string[];label:string;labels?:Record<string,string>;allowCustom?:boolean;numeric?:boolean;customLabel?:string;guide?:string;pattern?:string}>(),{allowCustom:true})
const emit=defineEmits<{'update:modelValue':[value:string[]];error:[message:string]}>()
const custom=ref(false),draft=ref('')
const available=computed(()=>props.options.filter(option=>!props.modelValue?.includes(option)))
function add(value:string){value=String(value).trim();if(!value)return;if(props.pattern&&!new RegExp(props.pattern).test(value)){emit('error',props.label+'格式不正确，请使用允许的字母、数字、下划线或连字符');return}if(props.numeric&&(!/^\d+$/.test(value)||!Number.isSafeInteger(Number(value)))){emit('error','CPU 编号需要是非负整数');return}emit('update:modelValue',[...new Set([...(props.modelValue||[]),props.numeric?String(Number(value)):value])]);draft.value='';custom.value=false}
</script>
<template>
 <section class="choice-list070" :aria-label="label">
  <strong>{{ label }}</strong><p v-if="guide" class="hint070">{{ guide }}</p>
  <div class="choice-list070-selected"><span v-for="item in modelValue||[]" :key="item">{{ labels?.[item]||item }}<button type="button" class="icon-button" :aria-label="'移除 '+label+' '+item" @click="emit('update:modelValue',(modelValue||[]).filter(value=>value!==item))"><X :size="12"/></button></span><small v-if="!modelValue?.length">尚未选择</small></div>
  <ReferencePicker070 v-if="available.length" model-value="" :options="available" :labels="labels||{}" kind="identifier" :label="'选择'+label" :allow-manual="false" @update:model-value="add"/>
  <p v-else class="hint070">{{ options.length?'已选完当前候选项。':'当前文档没有可复用的候选项。' }}</p>
  <button v-if="allowCustom&&!custom" type="button" class="text-button" @click="custom=true"><Plus :size="12"/>{{ customLabel||'添加新值' }}</button>
  <div v-if="allowCustom&&custom" class="inline070"><input v-model="draft" :type="numeric?'number':'text'" :min="numeric?0:undefined" :step="numeric?1:undefined" :aria-label="'新增'+label" @keydown.enter.prevent="add(draft)"/><button type="button" class="button secondary" @click="add(draft)">添加</button><button type="button" class="icon-button" :aria-label="'取消新增'+label" @click="custom=false"><X :size="13"/></button></div>
 </section>
</template>
