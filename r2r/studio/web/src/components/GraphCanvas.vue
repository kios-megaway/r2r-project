<script setup lang="ts">
import { computed, nextTick, onMounted, watch, ref, provide, shallowReactive } from 'vue'
import { VueFlow, useVueFlow, type Connection } from '@vue-flow/core'
import { Background } from '@vue-flow/background'
import { Controls } from '@vue-flow/controls'
import { MiniMap } from '@vue-flow/minimap'
import { Maximize, LayoutGrid, LockKeyhole } from 'lucide-vue-next'
import PrimitiveNode from './PrimitiveNode.vue'
import RoutedEdge from './RoutedEdge.vue'
import WireIntersections from './WireIntersections.vue'
import { wireGeometryKey, type WireGeometry } from '../domain/intersections'
import { presentGraph } from '../domain/presentation'
import { buildGraph } from '../domain/graph'
import { dropPosition } from '../domain/drop-position'
import type { Dict, Layout, Position, View } from '../domain/types'
const props=defineProps<{task?:Dict;view:View;layout:Layout;selected:string|null;locked:string|null;revision:number}>()
const emit=defineEmits<{
  select:[id:string|null]; edge:[edge:Dict|null]; connect:[connection:Connection];
  move:[positions:Record<string,Position>]; add:[action:string,position:Position]; arrange:[]; view:[view:View];
}>()
const viewportElement=ref<HTMLElement>()
const registry=shallowReactive(new Map<string,WireGeometry>())
provide(wireGeometryKey,registry)
const showJunctions=ref(true)
const flow=useVueFlow({id:'blueprint'})
const rawGraph=computed(()=>buildGraph(props.task,props.view,props.layout,!!props.locked,props.selected))
const showLabels=ref(false),onlyRelated=ref(false),tunnel=ref(''),routing=ref<'orthogonal'|'curve'>('orthogonal')
const selectedEdge=ref<string|null>(null),hoveredEdge=ref<string|null>(null),scopeHelp=ref(false)
const tunnels=computed(()=>[...new Set(rawGraph.value.edges.filter(e=>e.data?.kind==='data').map(e=>e.data.tunnel as string))].sort())
const graph=computed(()=>presentGraph(rawGraph.value,{selectedNode:props.selected,selectedEdge:selectedEdge.value,
  hoveredEdge:hoveredEdge.value,showLabels:showLabels.value,onlyRelated:onlyRelated.value,tunnel:tunnel.value,routing:routing.value}))
const visibleCount=computed(()=>graph.value.edges.filter(e=>!e.hidden).length)
const focusedEdge=computed(()=>rawGraph.value.edges.find(e=>e.id===(hoveredEdge.value||selectedEdge.value)))
function selectNode(id:string|null){selectedEdge.value=null;hoveredEdge.value=null;emit('select',id);emit('edge',null)}
function chooseEdge(edge:any){selectedEdge.value=edge.id;emit('edge',edge);emit('select',null)}
watch(()=>props.selected,id=>{if(id)selectedEdge.value=null})
watch(()=>rawGraph.value.edges,edges=>{if(selectedEdge.value&&!edges.some(e=>e.id===selectedEdge.value))selectedEdge.value=null})

const resident=computed(()=>Array.isArray(props.task?.operations?.steps)||props.task?.steps.some((s:Dict)=>s.action==='R2R.Core.OperationPipeline'))
async function fit(){await nextTick();flow.fitView({padding:.16,minZoom:.25,maxZoom:.8,duration:250})}
watch([()=>props.task?.id,()=>props.view],()=>{tunnel.value='';selectedEdge.value=null;hoveredEdge.value=null;setTimeout(fit,60)})
onMounted(()=>setTimeout(fit,300))
function arrange(){emit('arrange');setTimeout(fit,50)}
function dragStop(event:any){
 const moved=event.nodes?.length?event.nodes:[event.node]
 emit('move',Object.fromEntries(moved.filter(Boolean).map((n:any)=>[n.id,{x:n.position.x,y:n.position.y}])))
}
function acceptsDrop(event:DragEvent){
 return !props.locked && !!event.dataTransfer?.types.includes('application/r2r-primitive')
}
function dragOver(event:DragEvent){
 if(!acceptsDrop(event))return
 event.preventDefault()
 if(event.dataTransfer)event.dataTransfer.dropEffect='copy'
}
function dropped(event:DragEvent){
 if(!acceptsDrop(event)||!viewportElement.value)return
 if((event.target as Element)?.closest('.vue-flow__controls,.vue-flow__minimap'))return
 event.preventDefault();event.stopPropagation()
 const id=event.dataTransfer?.getData('application/r2r-primitive')
 const position=dropPosition({x:event.clientX,y:event.clientY},viewportElement.value.getBoundingClientRect(),flow.viewport.value)
 if(id&&position)emit('add',id,position)
}

function focus(id:string){
 const node=flow.findNode(id)
 if(node)flow.setCenter(node.position.x+140,node.position.y+130,{zoom:.85,duration:250})
}
defineExpose({fit,focus})
</script>
<template>
  <div class="graph-surface" data-testid="graph-canvas">
    <section class="graph-chrome" aria-label="画布工具区">
    <div class="graph-heading">
    <div class="canvas-caption"><span class="canvas-eyebrow">{{ view==='resources'?'RESOURCE GRAPH':'EXECUTION GRAPH' }}</span><strong>{{ view==='resources'?'数据与资源连接':resident?'常驻操作结果链':'有限步骤依赖' }}</strong><span>{{ view==='resources'?'拖动端口创建连接 · 一路输出可被多个原语共享':resident?(task?.operations?'内置目标入口 · 在 YAML 的 operations 中编辑顺序':'只读投影 · 在协调器参数中编辑线性序列'):'同一 task 内：白线等成功，琥珀线等启动；AND/OR 显式汇合' }}</span></div>
    <div class="canvas-actions"><button title="适应全图" aria-label="适应全图" @click="fit"><Maximize :size="15"/></button><button title="重新排列节点（可撤销）" aria-label="自动布局" @click="arrange"><LayoutGrid :size="15"/></button></div>
    </div>
    <div class="wire-toolbar" aria-label="连线显示选项">
      <select v-model="routing" aria-label="连线路径"><option value="orthogonal">直角布线</option><option value="curve">曲线布线</option></select>
      <label title="仅标记同一数据流的实际分叉；无连接的交叉不作标记"><input v-model="showJunctions" type="checkbox"/>连接点</label>
      <label><input v-model="showLabels" type="checkbox"/>全部标签</label>
      <label :title="!selected && !selectedEdge ? '先选择节点或连线' : '仅显示当前关联连接'"><input v-model="onlyRelated" type="checkbox"/>仅相关连线</label>
      <select v-if="view==='resources'" v-model="tunnel" aria-label="筛选隧道"><option value="">全部数据隧道</option><option v-for="name in tunnels" :key="name">{{ name }}</option></select>
      <span>{{ visibleCount }} / {{ rawGraph.edges.length }} 线</span>
      <button v-if="view==='resources'" @click="emit('view','execution')">查看步骤依赖 →</button>
      <button v-else @click="scopeHelp=!scopeHelp">依赖作用域 ?</button>
    </div>
    <div v-if="scopeHelp && view==='execution'" class="dependency-scope" role="note">当前显示同一 task 内的步骤/操作依赖，不同 task 或 session 之间没有统一的跨任务依赖接口。数据线不代表执行顺序。</div>
    <div v-if="locked" class="canvas-lock"><LockKeyhole :size="13"/>{{ locked }}</div>
    </section>
    <div ref="viewportElement" class="graph-viewport" data-testid="graph-viewport" @dragover="dragOver" @drop="dropped">
    <VueFlow id="blueprint" :nodes="graph.nodes" :edges="graph.edges" :min-zoom=".2" :max-zoom="1.6" :delete-key-code="null" :fit-view-on-init="true"
      :nodes-connectable="!locked && !(view==='execution' && resident)" :snap-to-grid="false"
      :edges-updatable="false" :zoom-on-double-click="false" :default-edge-options="{ animated:false }"
      @node-click="({node})=>selectNode(node.id)" @pane-click="()=>selectNode(null)"
      @node-double-click="({node})=>focus(node.id)" @edge-click="({edge})=>chooseEdge(edge)" @edge-mouse-enter="({edge})=>hoveredEdge=edge.id" @edge-mouse-leave="()=>hoveredEdge=null" @connect="c=>emit('connect',c)" @node-drag-stop="dragStop">
      <template #node-primitive="nodeProps"><PrimitiveNode v-bind="nodeProps"/></template>
      <template #edge-routed="edgeProps"><RoutedEdge v-bind="edgeProps"/></template>
      <Background :gap="24" :size="1" pattern-color="#334355"/>
      <Controls :show-interactive="false" position="bottom-left"/>
      <MiniMap :pannable="true" :zoomable="true" position="bottom-right" :node-color="()=> '#3c6673'" mask-color="rgba(12,18,26,.65)"/>
    </VueFlow>
    <WireIntersections :edges="graph.edges" :nodes="graph.nodes" :enabled="showJunctions"/>

    <div v-if="focusedEdge" class="wire-tooltip" role="status">{{ focusedEdge.source }} → {{ focusedEdge.target }}<b>{{ focusedEdge.label }}</b></div>
    <div class="canvas-legend"><span><i class="legend-dot teal"/>Stream</span><span><i class="legend-dot lavender"/>目标 / 校验</span><span><i class="legend-line"/>执行依赖</span><span class="intersection-legend">● 同源连接</span><span class="legend-note">编排视图 · 非实时状态</span></div>
    </div>
  </div>
</template>
