<script setup lang="ts">
import { Handle, Position, useVueFlow } from '@vue-flow/core'
import { ArrowRightToLine, ArrowLeftFromLine, Plus, Settings2 } from 'lucide-vue-next'
import type { Dict } from '../domain/types'
const props=defineProps<{id:string;data:Dict}>()
const flow=useVueFlow({id:'task070-detail'})
function scrolled(){flow.updateNodeInternals([props.id])}
const emit=defineEmits<{configure:[]}>()
</script>
<template>
 <section :class="['scope-dock070',data.side,'nodrag','nopan',{chosen:data.selected}]" :style="{width:data.width+'px',height:data.height+'px',transform:`scale(${data.scale})`}" :aria-label="data.side==='input'?'输入 Dock':'输出 Dock'" :data-dock-side="data.side">
  <button class="scope-dock070-heading" :aria-label="'配置'+data.label" @click.stop="emit('configure')"><component :is="data.side==='input'?ArrowLeftFromLine:ArrowRightToLine" :size="16"/><strong>{{ data.label }}</strong><Settings2 :size="13"/></button>
  <p>{{ data.side==='input'?'本层接收的数据':'提供给调用者的数据' }}</p>
  <div class="scope-dock070-ports nowheel" @scroll="scrolled">
   <div v-for="port in data.ports" :key="port.path" class="scope-dock070-port">
    <button :title="port.path" :aria-label="'配置'+(data.side==='input'?'输入 ':'输出 ')+port.name" @click.stop="emit('configure')"><span>{{ port.name }}</span><small>{{ data.side==='input'?port.path.split('.')[0]:port.path }}</small></button>
    <Handle :id="data.side==='input'?'reference:'+port.path:'output:'+port.name" :type="data.side==='input'?'source':'target'" :position="data.side==='input'?Position.Right:Position.Left" :connectable="data.showData!==false&&!data.readonly"/>
   </div>
   <p v-if="!data.ports.length" class="scope-dock070-empty">{{ data.side==='input'?'尚未定义输入':'尚未定义输出' }}</p>
  </div>
  <button v-if="!data.readonly" class="scope-dock070-add" @click.stop="emit('configure')"><Plus :size="13"/>{{ data.side==='input'?'配置输入':'添加输出' }}</button>
  <p v-if="data.side==='input'" class="scope-dock070-help">内部引用会自动显示在这里</p>
 </section>
</template>
