<script setup lang="ts">
import { Handle, Position } from '@vue-flow/core'
import { CirclePlay, Database, Maximize2, Server, FileOutput, Code2 } from 'lucide-vue-next'
import MiniGraph070 from './MiniGraph070.vue'
import type { Dict } from '../domain/types'
defineProps<{id:string;data:Dict}>()
const emit=defineEmits<{expand:[]}>()
const icons:Dict={service:Server,source:Database,entry:CirclePlay,result:FileOutput,implementation:Code2}
const delivery:Dict={event:'事件 · 逐条消费',latest:'最新值 · 复用读取',snapshot:'快照 · 按需采集'}
</script>
<template>
 <article :class="['component-node070',data.kind,{chosen:data.selected}]" :data-component-id="data.label" :data-node-id="id">
  <Handle id="in" type="target" :position="Position.Left" :connectable="false"/>
  <header><component :is="icons[data.kind]" :size="17"/><strong>{{ data.label }}</strong><span>{{ ({service:'服务',source:'数据源',entry:'入口',result:'通道',implementation:'原语'})[data.kind as string] }}</span></header>
  <template v-if="data.kind==='source'"><code>{{ data.step.type }}</code><p>{{ delivery[data.step.delivery||'event'] }}</p><div class="component-node070-channels"><span v-for="(_,name) in data.step.schema?.properties||{}" :key="name">{{ name }}</span></div><footer>{{ data.step.producer?.service?'生产者：'+data.step.producer.service:'外部输入' }}<span v-if="data.step.capacity">容量 {{ data.step.capacity }}</span></footer></template>
  <template v-else-if="data.kind==='service'"><code>{{ data.step.primitive||'组合服务 · '+data.step.steps.length+' 个步骤' }}</code><MiniGraph070 v-if="data.preview?.nodes.length" :graph="data.preview"/><p v-else>初始化一次，多处调用</p><footer><span>{{ data.step.on_event?'事件触发':'按需请求' }}</span><button class="nodrag nopan" :aria-label="'展开服务 '+data.label" @click.stop="emit('expand')"><Maximize2 :size="12"/>展开服务</button></footer></template>
  <template v-else-if="data.kind==='implementation'"><p>{{ data.method }}</p><div class="component-node070-channels"><span v-for="channel in data.channels" :key="channel">{{ channel }}</span></div></template>
  <template v-else-if="data.kind==='result'"><div class="component-node070-channels"><span v-for="(_,channel) in data.step" :key="channel">{{ channel }}</span></div></template>
  <template v-else><p>当前调用提供的输入数据</p><div v-if="data.availableInputs?.length" class="component-node070-inputs"><span>已连接的输入字段</span><small v-for="input in data.availableInputs" :key="input">{{ input }}</small></div></template>
  <div v-if="data.kind==='entry'" class="entry-ports070"><div v-for="path in data.inputPaths" :key="path"><code>{{ path }}</code><Handle :id="'reference:'+path" type="source" :position="Position.Right" :connectable="data.showData!==false"/></div></div>
  <Handle v-if="data.kind==='source'" id="data-out" type="source" :position="Position.Bottom" :connectable="false"/>
  <Handle v-if="data.kind!=='entry'" id="out" type="source" :position="Position.Right" :connectable="false"/>
 </article>
</template>
