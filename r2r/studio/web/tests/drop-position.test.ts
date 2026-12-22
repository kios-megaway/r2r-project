import { describe, expect, it } from 'vitest'
import { dropPosition } from '../src/domain/drop-position'

describe('palette release position -> separate canvas layout',()=>{
 const bounds={left:234,top:260,width:1000,height:560}
 it('subtracts sidebar and tool-area offsets at normal zoom',()=>{
  expect(dropPosition({x:634,y:460},bounds,{x:0,y:0,zoom:1})).toEqual({x:400,y:200})
 })
 it('accounts for both pan directions and zoom levels without grid rounding',()=>{
  for(const zoom of [.2,.55,1,1.6])for(const pan of [{x:140,y:50},{x:-320,y:-150}]){
   const point={x:683,y:493}
   const position=dropPosition(point,bounds,{...pan,zoom})!
   expect(position.x*zoom+pan.x+bounds.left).toBeCloseTo(point.x)
   expect(position.y*zoom+pan.y+bounds.top).toBeCloseTo(point.y)
  }
 })
 it('handles resized viewport with a wrapped toolbar',()=>{
  expect(dropPosition({x:200,y:440},{left:0,top:340,width:640,height:400},{x:20,y:-30,zoom:.5})).toEqual({x:360,y:260})
 })
 it('ignores drops outside the actual graph or invalid/unexportable coordinates',()=>{
  for(const point of [{x:234,y:259},{x:233,y:400},{x:1234,y:400},{x:500,y:820},{x:NaN,y:400}]){
   expect(dropPosition(point,bounds,{x:0,y:0,zoom:1})).toBeNull()
  }
  expect(dropPosition({x:300,y:400},bounds,{x:0,y:0,zoom:0})).toBeNull()
  expect(dropPosition({x:300,y:400},bounds,{x:1e9,y:0,zoom:1})).toBeNull()
 })
})
