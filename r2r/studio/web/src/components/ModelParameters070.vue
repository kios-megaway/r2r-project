<script setup lang="ts">
import { ref, watch } from 'vue'
import type { Dict } from '../domain/types'
const props=defineProps<{value?:Dict}>()
const emit=defineEmits<{change:[value:Dict];error:[message:string]}>()
const endpoint=ref(''),model=ref(''),apiKeyEnv=ref(''),stream=ref(false)
watch(()=>props.value,value=>{endpoint.value=value?.endpoint||'';model.value=value?.model||'';apiKeyEnv.value=value?.api_key_env||'';stream.value=value?.stream??false},{immediate:true,deep:true})
function apply(){
 try{
  const url=new URL(endpoint.value.trim())
  if(!['http:','https:'].includes(url.protocol)||url.username||url.password||url.search||url.hash)throw new Error('模型地址需为不含凭据、查询参数或片段的 HTTP(S) 接口地址')
  if(!model.value.trim())throw new Error('请填写模型名称')
  if(apiKeyEnv.value&&!/^[A-Za-z_][A-Za-z0-9_]*$/.test(apiKeyEnv.value))throw new Error('凭据环境变量名称格式不正确')
  const next:Dict={...props.value,endpoint:endpoint.value.trim(),model:model.value.trim(),stream:stream.value}
  if(apiKeyEnv.value)next.api_key_env=apiKeyEnv.value;else delete next.api_key_env
  emit('change',next)
 }catch(error){emit('error',error instanceof Error?error.message:String(error))}
}
</script>
<template>
 <section aria-label="仲裁原语模型参数">
  <strong>模型初始化参数</strong>
  <p class="hint070">保存到实例的 params.model。凭据填写 Worker 环境变量名，任务不保存密钥。</p>
  <label class="property070">接口地址<input v-model="endpoint" aria-label="模型接口地址" type="url" placeholder="https://host/v1/chat/completions"/></label>
  <label class="property070">模型名称<input v-model="model" aria-label="仲裁模型名称" placeholder="部署提供的模型名称"/></label>
  <label class="property070">凭据环境变量<input v-model="apiKeyEnv" aria-label="模型凭据环境变量" placeholder="ROBOT_MODEL_API_KEY" autocomplete="off"/></label>
  <label class="property070 inline070"><input v-model="stream" type="checkbox" aria-label="流式文本输出"/>流式文本输出</label>
  <button type="button" class="button secondary" @click="apply">应用模型参数</button>
 </section>
</template>
