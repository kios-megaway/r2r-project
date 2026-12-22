<script setup lang="ts">
import { computed, inject } from 'vue'
import { useVueFlow } from '@vue-flow/core'
import { wireGeometryKey, intersectionMarks } from '../domain/intersections'
import type { Edge } from '@vue-flow/core'
const props=defineProps<{edges:Edge[];enabled:boolean;nodes:any[]}>()
const registry=inject(wireGeometryKey)!
const flow=useVueFlow('blueprint')
const visible=computed(()=>new Map(props.edges.filter(e=>!e.hidden).map(e=>[e.id,e])))
const marks=computed(()=>props.enabled?intersectionMarks([...registry.values()].filter(w=>visible.value.has(w.id))):[])
const transform=computed(()=>`translate(${flow.viewport.value.x} ${flow.viewport.value.y}) scale(${flow.viewport.value.zoom})`)
function opacity(owners:string[]){return Math.max(...owners.map(id=>Number((visible.value.get(id)?.style as Record<string,unknown>)?.opacity ?? .5)))}
function color(owners:string[]){const best=owners.map(id=>visible.value.get(id)).find(e=>e?.data?.active)||visible.value.get(owners[0]);return String((best?.style as Record<string,unknown>)?.stroke||'#81cfbf')}
// Prevent annotations drawn over node cards in the top overlay.
const outsideNodes=computed(()=>marks.value.filter(p=>!props.nodes.some(n=>{
 const actual=flow.findNode(n.id);if(!actual)return false
 const pos=actual.computedPosition||actual.position
 return p.x>pos.x-7&&p.x<pos.x+actual.dimensions.width+7&&p.y>pos.y-7&&p.y<pos.y+actual.dimensions.height+7
})))
</script>
<template>
  <svg class="wire-intersection-overlay" aria-hidden="true"><g :transform="transform">
    <g v-for="mark in outsideNodes" :key="mark.id" :transform="`translate(${mark.x} ${mark.y})`" :opacity="opacity(mark.owners)"
       :data-intersection="mark.kind" :data-owner-count="mark.owners.length">
      <circle r="4" :fill="color(mark.owners)" stroke="#142130" stroke-width="1.4"/>
    </g>
  </g></svg>
</template>
