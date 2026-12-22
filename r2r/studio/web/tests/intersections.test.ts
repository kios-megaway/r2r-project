import { describe,expect,it } from 'vitest'
import { intersectionMarks,orthogonalPoints,roundedPath,type WireGeometry } from '../src/domain/intersections'
const wire=(id:string,points:{x:number;y:number}[],overrides:Partial<WireGeometry>={}):WireGeometry=>({id,points,source:id,sourceHandle:'out:data',target:id+'_target',targetHandle:'in:data',kind:'data',tunnel:id,...overrides})
describe('intersection markers respect topology, not just geometry',()=>{
 it('leaves unrelated crossings unmarked',()=>{
  const edges=[wire('a',[{x:0,y:50},{x:100,y:50}]),wire('b',[{x:50,y:0},{x:50,y:100}])]
  const before=JSON.stringify(edges);const marks=intersectionMarks(edges)
  expect(marks).toEqual([])
  expect(JSON.stringify(edges)).toBe(before)
 })
 it('marks same source branch once, ignores continuous overlapping trunk',()=>{
  const one=wire('a',orthogonalPoints(0,0,200,100,0),{source:'camera',tunnel:'image'})
  const two=wire('b',orthogonalPoints(0,0,200,200,0),{source:'camera',tunnel:'image'})
  const marks=intersectionMarks([one,two]);expect(marks).toHaveLength(1)
  expect(marks[0]).toMatchObject({kind:'junction',x:44,y:100})
 })
 it('same tunnel from different producers is not a physical shared junction',()=>{
  const marks=intersectionMarks([wire('a',[{x:0,y:50},{x:100,y:50}],{tunnel:'same'}),wire('b',[{x:50,y:0},{x:50,y:100}],{tunnel:'same'})])
  expect(marks).toEqual([])
 })
 it('AND/OR execution fan-in does not imply data connection',()=>{
  const a=wire('a',orthogonalPoints(0,0,200,100,0),{kind:'dependency',source:'same'})
  const b=wire('b',orthogonalPoints(0,0,200,200,0),{kind:'dependency',source:'same'})
  expect(intersectionMarks([a,b])).toEqual([])
 })
 it('ports, parallel lines, removed edges and shifted geometry do not leave stale dots',()=>{
  expect(intersectionMarks([wire('a',[{x:0,y:0},{x:100,y:0}]),wire('b',[{x:100,y:0},{x:100,y:100}])])).toEqual([])
  expect(intersectionMarks([wire('a',[{x:0,y:0},{x:100,y:0}]),wire('b',[{x:0,y:50},{x:100,y:50}])])).toEqual([])
  expect(intersectionMarks([wire('a',[{x:0,y:0},{x:100,y:0}])])).toEqual([])
  expect(roundedPath(orthogonalPoints(0,0,200,100,0))).toContain(' Q ')
 })
})


describe('orthogonal routes for nearby nodes',()=>{
 it('uses a straight segment for aligned forward ports, including the former 100px boundary',()=>{
  for(const gap of [.1,1,20,60,99,100,101,340])for(const lane of [0,1,8]) {
   const points=orthogonalPoints(300,120,300+gap,120,lane)
   expect(points[0]).toEqual({x:300,y:120})
   expect(points.at(-1)).toEqual({x:300+gap,y:120})
   expect(points.every(p=>p.y===120)).toBe(true)
   expect(points.every((p,i)=>!i||p.x>=points[i-1].x)).toBe(true)
   expect(roundedPath(points)).not.toMatch(/NaN|Infinity/)
  }
 })
 it('keeps offset forward routes inside the port rectangle, even with large lane offsets',()=>{
  for(const gap of [1,20,60,100,101,340])for(const ty of [-80,125,300])for(const lane of [0,1,8]) {
   const points=orthogonalPoints(300,120,300+gap,ty,lane)
   expect(points.every(p=>p.x>=300&&p.x<=300+gap&&p.y>=Math.min(120,ty)&&p.y<=Math.max(120,ty))).toBe(true)
   expect(points.every((p,i)=>!i||p.x>=points[i-1].x)).toBe(true)
   expect(points.every((p,i)=>!i||p.x===points[i-1].x||p.y===points[i-1].y)).toBe(true)
  }
 })
 it('retains return routing for targets at or behind the source',()=>{
  for(const tx of [300,250,-100]) {
   const points=orthogonalPoints(300,120,tx,240,0)
   expect(points[0]).toEqual({x:300,y:120})
   expect(points.at(-1)).toEqual({x:tx,y:240})
   expect(points.some(p=>p.x>300)).toBe(true)
   expect(points.some(p=>p.x<tx)).toBe(true)
   expect(points.some(p=>p.y<120)).toBe(true)
  }
 })
 it('keeps shared-source junction dots on narrow forward branches',()=>{
  const a=wire('a',orthogonalPoints(0,0,60,100,0),{source:'camera',tunnel:'image'})
  const b=wire('b',orthogonalPoints(0,0,60,200,0),{source:'camera',tunnel:'image'})
  expect(intersectionMarks([a,b])).toEqual([expect.objectContaining({kind:'junction',x:27,y:100})])
 })
})
