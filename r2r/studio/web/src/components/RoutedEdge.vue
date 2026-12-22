<script setup lang="ts">
import { computed, inject, watch, onBeforeUnmount } from 'vue'
import { BaseEdge, getBezierPath, type EdgeProps } from '@vue-flow/core'
import { wireGeometryKey, orthogonalPoints, roundedPath } from '../domain/intersections'
const props = defineProps<EdgeProps>()
const path = computed(() => {
  const coords = { sourceX:props.sourceX, sourceY:props.sourceY, sourcePosition:props.sourcePosition,
    targetX:props.targetX, targetY:props.targetY, targetPosition:props.targetPosition }
  if (props.data.routing === 'curve') return getBezierPath({ ...coords, curvature:.22 })
  return [roundedPath(orthogonalPoints(props.sourceX,props.sourceY,props.targetX,props.targetY,props.data.lane))]

})
const registry=inject(wireGeometryKey)
watch(()=>[path.value[0],props.data.routing,props.source,props.target,props.sourceHandleId,props.targetHandleId],()=>{
  if(!registry)return
  let points
  if(props.data.routing==='orthogonal') {
    points=orthogonalPoints(props.sourceX,props.sourceY,props.targetX,props.targetY,props.data.lane)
  } else {
    // Sample actual SVG curve, bounded to 64 segments per edge. Curves are an
    // approximate visual intersection test; orthogonal routes are exact.
    const element=document.createElementNS('http://www.w3.org/2000/svg','path')
    element.setAttribute('d',String(path.value[0]));const length=element.getTotalLength()
    const n=Math.max(8,Math.min(64,Math.ceil(length/20)))
    points=Array.from({length:n+1},(_,i)=>{const p=element.getPointAtLength(length*i/n);return {x:p.x,y:p.y}})
  }
  registry.set(props.id,{id:props.id,source:props.source,sourceHandle:props.sourceHandleId||'',target:props.target,
    targetHandle:props.targetHandleId||'',kind:props.data.kind,tunnel:props.data.tunnel,points})
},{immediate:true})
onBeforeUnmount(()=>registry?.delete(props.id))
// Place labels near destination, never repeatedly on the shared trunk.
const labelX=computed(()=>props.targetX-18-Math.min(String(props.data.caption || '').length*3.1,145))
</script>
<template>
  <g :class="['routed-edge',{'wire-active':data.active}]">
    <title>{{ source }} → {{ target }} · {{ data.caption }}{{ data.fanout>1 ? ` · 同一输出共享给 ${data.fanout} 个输入` : '' }}</title>
    <BaseEdge :id="id" :path="path[0]" :style="style" :marker-end="markerEnd" :interaction-width="18"
      :label="data.showLabel ? data.caption : undefined" :label-x="labelX" :label-y="targetY-13"
      :label-show-bg="true" :label-bg-padding="[5,3]" :label-bg-border-radius="4"
      :label-style="{fill:data.active?'#e0f3ef':'#a6b8c9',fontSize:'10px'}"
      :label-bg-style="{fill:'#132333',fillOpacity:.95}"/>
  </g>
</template>
