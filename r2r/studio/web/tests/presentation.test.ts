import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { parseTask } from '../src/domain/document'
import { buildGraph } from '../src/domain/graph'
import { emptyLayout } from '../src/domain/layout'
import { joinMode, presentGraph, type WireOptions } from '../src/domain/presentation'
const task=()=>parseTask(readFileSync(new URL('../public/examples/fulfillment.yaml',import.meta.url),'utf8')).tasks[0]
const options:WireOptions={selectedNode:null,selectedEdge:null,hoveredEdge:null,showLabels:false,onlyRelated:false,tunnel:'',routing:'orthogonal'}

describe('wire visual projection never changes semantic graph',()=>{
 it('quiets all labels by default and retains exact endpoints/paths',()=>{
  const raw=buildGraph(task(),'resources',emptyLayout(),false,null)
  const before=JSON.stringify(raw)
  const output=presentGraph(raw,options)
  expect(output.edges.length).toBe(raw.edges.length)
  expect(output.edges.every(e=>!e.data.showLabel&&e.data.routing==='orthogonal')).toBe(true)
  for(let i=0;i<raw.edges.length;i++){
    expect(output.edges[i].source).toBe(raw.edges[i].source)
    expect(output.edges[i].targetHandle).toBe(raw.edges[i].targetHandle)
    expect(output.edges[i].data.path).toEqual(raw.edges[i].data.path)
  }
  expect(JSON.stringify(raw)).toBe(before)
 })
 it('focuses node neighborhood and can hide unrelated connections',()=>{
  const raw=buildGraph(task(),'resources',emptyLayout(),false,null)
  const output=presentGraph(raw,{...options,selectedNode:'grasp',onlyRelated:true})
  expect(output.edges.filter(e=>!e.hidden).every(e=>e.source==='grasp'||e.target==='grasp')).toBe(true)
  expect(output.nodes.find(n=>n.id==='grasp')!.data.wireDimmed).toBe(false)
  expect(output.nodes.find(n=>n.id==='navigate_handoff')!.data.wireDimmed).toBe(true)
  expect(output.edges.filter(e=>e.data.active).length).toBeGreaterThan(1)
 })
 it('hover shows one full label; same output uses same lane but preserves separate branches',()=>{
  const raw=buildGraph(task(),'resources',emptyLayout(),false,null)
  const edge=raw.edges.find(e=>e.source==='cameras'&&e.target==='grasp'&&e.targetHandle==='in:head')!
  const output=presentGraph(raw,{...options,hoveredEdge:edge.id})
  expect(output.edges.filter(e=>e.data.showLabel).length).toBe(1)
  const fanout=output.edges.filter(e=>e.source===edge.source&&e.sourceHandle===edge.sourceHandle)
  expect(fanout.length).toBeGreaterThan(1)
  expect(new Set(fanout.map(e=>e.data.lane)).size).toBe(1)
  expect(new Set(fanout.map(e=>e.id)).size).toBe(fanout.length)
  expect(new Set(fanout.map(e=>e.data.branch)).size).toBe(fanout.length)
 })
 it('tunnel filtering changes visibility only, restoring all is lossless',()=>{
  const raw=buildGraph(task(),'resources',emptyLayout(),false,null)
  const filtered=presentGraph(raw,{...options,tunnel:'head_frames'})
  expect(filtered.edges.filter(e=>!e.hidden).every(e=>e.data.tunnel==='head_frames')).toBe(true)
  expect(presentGraph(raw,options).edges.filter(e=>!e.hidden).length).toBe(raw.edges.length)
 })
 it('AND/OR dependencies are not presented as interchangeable arrows',()=>{
  expect(joinMode(['a','b'])).toBe('AND')
  expect(joinMode({and:['a','b']})).toBe('AND')
  expect(joinMode({or:['a','b']})).toBe('OR')
  expect(joinMode('a')).toBeNull()
  const t=task();t.steps.find((s:any)=>s.step_id==='ready').waits.start={or:['goal_input','cameras']}
  const graph=buildGraph(t,'execution',emptyLayout(),false,null)
  expect(graph.nodes.find(n=>n.id==='ready')!.data.joinMode).toBe('OR')
  expect(graph.edges.filter(e=>e.target==='ready').every(e=>String(e.label).startsWith('OR'))).toBe(true)
 })
})

it('automatic task goals project operation order without exposing internal control nodes',()=>{
 const parsed=parseTask(readFileSync(new URL('../public/examples/simple.yaml',import.meta.url),'utf8'))
 const t=parsed.tasks[0];const before=JSON.stringify(t)
 const graph=buildGraph(t,'execution',emptyLayout(),true,null)
 expect(graph.nodes.map(n=>n.id)).toEqual(['camera','pick','verify','pack'])
 expect(graph.edges.map(e=>[e.source,e.target])).toEqual([['pick','verify'],['verify','pack']])
 expect(graph.edges[1]!.label).toBe('PASS')
 expect(graph.nodes.some(n=>n.id==='r2r_task_service')).toBe(false)
 expect(JSON.stringify(t)).toBe(before)
})
