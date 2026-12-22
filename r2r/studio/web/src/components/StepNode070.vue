<script setup lang="ts">
import { Handle, Position } from '@vue-flow/core'
import { ArrowUpRight, AudioLines, Boxes, BrainCircuit, CirclePlay, GitBranch, Repeat2, Server, ShieldCheck, Maximize2 } from 'lucide-vue-next'
import MiniGraph070 from './MiniGraph070.vue'
import { isIntent070, intentNames070, label070, type Path } from '../domain/task070'
import type { Dict } from '../domain/types'
defineProps<{id:string;data:Dict}>()
const emit=defineEmits<{expand:[];service:[path:Path]}>()
const icons:Dict={arbitration:BrainCircuit,intent:GitBranch,group:Boxes,call:Server,action:CirclePlay}
</script>
<template>
  <article :class="['step070',data.kind,{chosen:data.selected,compact:data.compact}]" :data-node-id="id">
    <header><component :is="icons[data.kind]" :size="18"/><strong>{{ data.label }}</strong><span>{{ data.kind==='arbitration'?'仲裁':data.kind==='intent'?'意图子流程':data.kind==='group'?'步骤组':data.kind==='call'?'服务调用':'普通步骤' }}</span></header>
    <div v-if="!data.compact" class="step070-id">{{ data.kind==='arbitration' ? data.step.primitive || data.step.service || (data.step.model ? 'R2R.Core.ConversationalArbiter' : '') : id }}</div>
    <template v-if="data.kind==='arbitration'">
      <Handle id="in" type="target" :position="Position.Left" :connectable="false"/>
      <Handle id="event-in" type="target" :position="Position.Top" :connectable="false"/>
      <p>输入事件 → 判断意图 → 选择处理流程</p>
      <div v-if="!data.compact" class="step070-tags"><span v-for="s in data.sources" :key="s"><AudioLines :size="11"/>{{ s }}</span></div>
      <MiniGraph070 v-if="!data.compact&&data.preview?.nodes.length" :graph="data.preview"/><footer>{{ data.triggerCount??data.sources?.length??0 }} 个触发输入 <button class="nodrag nopan" aria-label="展开仲裁" @click.stop="emit('expand')"><Maximize2 :size="12"/>放大编辑</button></footer>
      <Handle id="intent" type="source" :position="Position.Bottom" :connectable="false"/>
    </template>
    <template v-else>
      <Handle id="in" type="target" :position="Position.Left" :connectable="!isIntent070(data.step)"/>
      <Handle v-if="isIntent070(data.step)" id="intent-in" type="target" :position="Position.Top" :connectable="false"/>
      <div v-if="data.step.steps" class="step070-body">
        <div v-if="isIntent070(data.step)" class="step070-intent">intent: {{ intentNames070(data.step).join(' / ') }}</div>
        <MiniGraph070 v-if="!data.compact&&data.preview?.nodes.length" :graph="data.preview"/>
        <p class="step070-preview-label">{{ data.step.steps.slice(0,3).map((s:Dict)=>label070(s)).join(' · ') }}{{ data.step.steps.length>3?' …':'' }}</p>
      </div>
      <div v-else class="step070-body"><div><Server v-if="data.step.service" :size="12"/><span class="step070-primitive">{{ data.step.service || data.step.action }}</span></div><div v-for="ref in (data.inputBindings||[])" :key="ref.name" :title="ref.source" class="step070-input"><Handle :id="'input:'+ref.name" type="target" :position="Position.Left" :connectable="data.showData!==false" :class="{'flow-hidden070':data.showData===false}"/><span class="channel-label">{{ ref.name.replace(/^(request|params)\./,'') }}</span><code>← {{ ref.source }}</code></div></div>
      <div v-if="data.step.steps&&!isIntent070(data.step)" v-for="ref in (data.inputBindings||[])" :key="ref.name" :title="ref.source" class="step070-input"><Handle :id="'input:'+ref.name" type="target" :position="Position.Left" :connectable="data.showData!==false" :class="{'flow-hidden070':data.showData===false}"/><span class="channel-label">{{ ref.name.replace(/^context\./,'') }}</span><code>← {{ ref.source }}</code></div>
      <p v-if="data.unbound" class="warning-text">尚未绑定仲裁，请在此作用域配置仲裁。</p>
      <div v-if="!data.compact&&data.serviceBindings?.length" class="step070-services"><Server :size="11"/>{{ data.serviceBindings.join(' · ') }}</div>
      <div class="step070-tags"><span v-if="data.step.repeat"><Repeat2 :size="11"/>{{ typeof data.step.repeat==='number' ? data.step.repeat+' 次' : '重复至条件满足' }}</span><span v-if="!data.compact&&data.step.resume?.mode==='checkpoint'">断点恢复</span><span v-if="data.step.repeat?.wait_for">未满足时等待 {{ data.step.repeat.wait_for }} 新事件</span><span v-if="isIntent070(data.step)">{{ data.step.transition?.mode==='replace'?'替换当前流程':data.step.transition?.mode==='enqueue'?'排队执行':'完成后恢复' }}</span><span v-for="device in data.compact?[]:data.step.devices||[]" :key="device"><ShieldCheck :size="11"/>{{ device }}</span></div>
      <div v-if="data.step.branches?.cases" class="step070-branches"><div v-for="(value,branch) in data.step.branches.cases" :key="branch"><span>{{ branch }}</span><code>{{ value }}</code><Handle :id="'branch:'+branch" type="source" :position="Position.Right"/></div></div>
      <div v-if="!isIntent070(data.step)&&data.channels.length" class="step070-outputs" :class="{'flow-hidden070':data.showData===false}"><div v-for="channel in data.channels" :key="channel"><span>{{ channel }}</span><Handle :id="'result:'+channel" type="source" :position="Position.Right" :connectable="true"/></div></div>
      <footer><span>{{ data.step.steps ? data.step.steps.length+' 个内部步骤' : data.channels.length ? data.channels.join(' · ') : '独立调用' }}</span><button v-if="data.servicePath" class="nodrag nopan" :aria-label="'查看调用服务 '+data.step.service" @click.stop="emit('service',data.servicePath)">查看服务 <ArrowUpRight :size="12"/></button><button v-if="data.step.steps" class="nodrag nopan" :aria-label="'展开子流程 '+data.label" @click.stop="emit('expand')"><Maximize2 :size="12"/>放大编辑</button></footer>
      <Handle id="out" type="source" :position="Position.Right" :connectable="!isIntent070(data.step)"/>
    </template>
  </article>
</template>
