<script setup lang="ts">
import { computed, nextTick, watch } from 'vue'
import { VueFlow, useVueFlow, getRectOfNodes, type Connection, type Node, type Edge, type NodeDragEvent } from '@vue-flow/core'
import { Background } from '@vue-flow/background'
import { Controls } from '@vue-flow/controls'
import StepNode070 from './StepNode070.vue'
import ComponentNode070 from './ComponentNode070.vue'
import ScopeDock070 from './ScopeDock070.vue'
import { scopeInterface070 } from '../domain/interfaces070'
import { references, type Scope, type Path } from '../domain/task070'
import type { Dict } from '../domain/types'
const props=defineProps<{task:Dict;scope:Scope;graph:{nodes:Node[];edges:Edge[]};blocked?:boolean}>()
const emit=defineEmits<{inspect:[path:Path];open:[path:Path];configure:[side:'input'|'output'];connect:[connection:Connection];moved:[event:NodeDragEvent];pane:[]}>()
const flow=useVueFlow({id:'task070-detail'})
const contract=computed(()=>scopeInterface070(props.task,props.scope))
const dockWidth=computed(()=>flow.dimensions.value.width<480?96:flow.dimensions.value.width<800?124:168)
const contentNodes=computed(()=>props.graph.nodes.filter(n=>!['@entry','@result'].includes(n.id)))
const nodes=computed(()=>{
 const {x,y,zoom}=flow.viewport.value,{width,height}=flow.dimensions.value,w=dockWidth.value,h=Math.max(140,height-24)
 return [...contentNodes.value,...(['input','output'] as const).map(side=>({
  id:side==='input'?'@entry':'@result',type:'scopeDock070',position:{x:((side==='input'?12:Math.max(12,width-w-12))-x)/zoom,y:(12-y)/zoom},
  draggable:false,selectable:false,focusable:false,zIndex:10,style:{width:w/zoom+'px',height:h/zoom+'px'},
  data:{side,label:side==='input'?'输入':props.scope.kind==='arbitration'?'判断输入':'输出',path:props.scope.path,ports:side==='input'?contract.value.inputs:contract.value.outputs,width:w,height:h,scale:1/zoom,readonly:side==='output'&&!!props.scope.value.primitive&&props.scope.kind==='service',showData:props.graph.nodes[0]?.data.showData!==false},
 }))]
})
const edges=computed(()=>{
 const edges=props.graph.edges.filter(e=>e.source!=='@result'&&e.target!=='@result'&&!(e.source==='@entry'&&e.data?.kind!=='reference'))
 if(props.graph.nodes[0]?.data.showData===false)return edges
 const result=props.scope.kind==='arbitration'?props.scope.value.inputs:props.scope.value.result
 for(const [channel,value] of Object.entries(result||{}))for(const ref of references(value)){
  const match=/^steps\.([^.]+)\.result(?:\.(.+))?$/.exec(ref.value)
  const source=match?.[1]||(/^(context|request|event|input)(\.|$)/.test(ref.value)?'@entry':undefined)
  if(source&&nodes.value.some(n=>n.id===source))edges.push({id:`dock-output:${channel}:${ref.value}`,source,target:'@result',sourceHandle:source==='@entry'?'reference:'+ref.value:match?.[2]?'result:'+match[2].split('.')[0]:'out',targetHandle:'output:'+channel,type:'smoothstep',style:{stroke:'#70d8c0'},data:{kind:'result'}})
 }
 if(props.scope.value.primitive&&props.scope.kind==='service')for(const port of contract.value.inputs)edges.push({id:'dock-primitive-input:'+port.path,source:'@entry',target:'@implementation',sourceHandle:'reference:'+port.path,targetHandle:'in',type:'smoothstep',style:{stroke:'#70d8c0'},data:{kind:'reference'}})
 if(props.scope.value.primitive&&props.scope.kind==='service')for(const port of contract.value.outputs)edges.push({id:'dock-primitive:'+port.name,source:'@implementation',target:'@result',sourceHandle:'out',targetHandle:'output:'+port.name,type:'smoothstep',style:{stroke:'#70d8c0'},data:{kind:'result'}})
 return edges
})
async function fit(){
 await nextTick()
 const contentIds=new Set(contentNodes.value.map(n=>n.id)),measured=flow.getNodes.value.filter(n=>contentIds.has(n.id)&&n.dimensions.width>0)
 if(measured.length){
  const bounds=getRectOfNodes(measured),{width,height}=flow.dimensions.value
  // Reserve both docks in screen pixels; fitting the full viewport would hide nodes beneath them.
  const availableWidth=Math.max(80,width-2*(dockWidth.value+32)),availableHeight=Math.max(80,height-76)
  const zoom=Math.max(.15,Math.min(1,availableWidth/Math.max(1,bounds.width),availableHeight/Math.max(1,bounds.height)))
  await flow.setViewport({x:width/2-(bounds.x+bounds.width/2)*zoom,y:(height-28)/2-(bounds.y+bounds.height/2)*zoom,zoom})
 }else await flow.setViewport({x:0,y:0,zoom:1})
 await nextTick();flow.updateNodeInternals(['@entry','@result'])
}
watch(()=>props.scope.key,fit)
watch(()=>[flow.dimensions.value.width,flow.dimensions.value.height],fit)
watch(()=>[flow.viewport.value.zoom,contract.value.inputs.map(p=>p.path).join('|'),contract.value.outputs.map(p=>p.path).join('|')],async()=>{await nextTick();flow.updateNodeInternals(['@entry','@result'])})
defineExpose({fit})
</script>
<template>
 <VueFlow id="task070-detail" class="detail-canvas070" :style="{'--dock-width':dockWidth+'px'}" :nodes="nodes" :edges="edges" :min-zoom=".15" :max-zoom="1.6" :nodes-connectable="!blocked" :delete-key-code="null" :auto-pan-on-node-drag="false" @pane-ready="fit" @nodes-initialized="fit" @node-click="!['@entry','@result'].includes($event.node.id)&&emit('inspect',$event.node.data.path)" @node-double-click="emit('open',$event.node.data.path)" @connect="emit('connect',$event)" @node-drag-stop="emit('moved',$event)" @pane-click="emit('pane')">
  <Background :gap="22" pattern-color="#304252" :size="1"/><Controls position="bottom-left" :style="{left:(dockWidth+24)+'px'}" :show-interactive="false" :show-fit-view="false"/><button class="dock-fit070 nodrag nopan" aria-label="适应内部步骤" @click="fit">适应步骤</button>
  <template #node-step070="node"><StepNode070 :id="node.id" :data="node.data" @expand="emit('open',node.data.path)" @service="emit('open',$event)"/></template>
  <template #node-component070="node"><ComponentNode070 :id="node.id" :data="node.data" @expand="emit('open',node.data.path)"/></template>
  <template #node-scopeDock070="node"><ScopeDock070 :id="node.id" :data="node.data" @configure="emit('configure',node.data.side)"/></template>
 </VueFlow>
</template>
