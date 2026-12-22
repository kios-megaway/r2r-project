import type { Edge, Node } from '@vue-flow/core'
import type { Dict } from './types'

export interface WireOptions {
  selectedNode: string | null
  selectedEdge: string | null
  hoveredEdge: string | null
  showLabels: boolean
  onlyRelated: boolean
  tunnel: string
  routing: 'orthogonal' | 'curve'
}

/** Visual projection only. Original edges, paths and YAML bindings remain intact. */
export function presentGraph(graph: { nodes: Node[]; edges: Edge[] }, options: WireOptions) {
  const focusEdge = graph.edges.find(e => e.id === (options.hoveredEdge || options.selectedEdge))
  const focused = !!options.selectedNode || !!focusEdge
  const neighbors = new Set<string>(options.selectedNode ? [options.selectedNode] : [])
  const related = (edge: Edge) => focusEdge ? edge.id === focusEdge.id :
    edge.source === options.selectedNode || edge.target === options.selectedNode
  const groups = new Map<string, Edge[]>()
  for (const e of graph.edges) {
    const key = `${e.source}\0${e.sourceHandle}`
    groups.set(key, [...(groups.get(key) || []), e])
    if (related(e)) { neighbors.add(e.source); neighbors.add(e.target) }
  }
  const groupKeys = [...groups.keys()].sort()
  const edges = graph.edges.map(e => {
    const active = focused && related(e)
    const filtered = !!options.tunnel && e.data?.tunnel !== options.tunnel
    const hidden = filtered || (options.onlyRelated && focused && !active)
    const group = groups.get(`${e.source}\0${e.sourceHandle}`) || []
    // Deterministic offset lanes separate different outputs of a shared source.
    const siblings = groupKeys.filter(k => k.startsWith(e.source + '\0'))
    const lane = siblings.indexOf(`${e.source}\0${e.sourceHandle}`)
    return {
      ...e, type: 'routed', hidden,
      style: { ...e.style, opacity: focused ? active ? 1 : .1 : .52, strokeWidth: active ? 2.6 : 1.4 },
      zIndex: active ? 10 : 0,
      data: { ...e.data, caption: e.label, active, showLabel: options.showLabels || !!focusEdge && active,
        routing: options.routing, lane: Math.max(0,lane), fanout: group.length,
        branch: group.findIndex(branch => branch.id === e.id) },
    } as Edge
  })
  const nodes = graph.nodes.map(n => ({ ...n, data: { ...n.data, wireDimmed: focused && !neighbors.has(n.id) } }))
  return { nodes, edges }
}

export function joinMode(value: unknown): 'AND' | 'OR' | null {
  if (Array.isArray(value)) return value.length > 1 ? 'AND' : null
  if (value && typeof value === 'object') {
    if (Array.isArray((value as Dict).and)) return 'AND'
    if (Array.isArray((value as Dict).or)) return 'OR'
  }
  return null
}
