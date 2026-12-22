<script setup lang="ts">
import type { Dict } from '../domain/types'
defineProps<{graph:Dict}>()
</script>
<template>
 <svg v-if="graph?.nodes?.length" class="mini070" :viewBox="`0 0 ${graph.width} ${graph.height}`" role="img" :aria-label="`内部步骤依赖缩略图：${graph.nodes.map((n:Dict)=>n.label).join('、')}`">
  <path v-for="edge in graph.edges" :key="edge.id" :d="`M ${edge.source.x+64} ${edge.source.y+10} H ${(edge.source.x+64+edge.target.x)/2} V ${edge.target.y+10} H ${edge.target.x}`" fill="none" stroke="#89c6ba" stroke-width="1.6"/>
  <g v-for="node in graph.nodes" :key="node.id"><title>{{ node.label }}</title><rect :x="node.x" :y="node.y" width="64" height="20" rx="3" fill="#263b4a" stroke="#719aab"/><text :x="node.x+32" :y="node.y+13" text-anchor="middle" fill="#d9e7ee" font-size="8">{{ node.label.length>7?node.label.slice(0,6)+'…':node.label }}</text></g>
 </svg>
</template>
