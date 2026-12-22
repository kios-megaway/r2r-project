import type { InjectionKey, ShallowReactive } from 'vue'
import type { Position } from './types'

export interface WireGeometry {
  id: string; source: string; sourceHandle: string; target: string; targetHandle: string;
  kind: string; tunnel?: string; points: Position[];
}
export const wireGeometryKey: InjectionKey<ShallowReactive<Map<string,WireGeometry>>> = Symbol('wire-geometry')
export interface IntersectionMark extends Position { id: string; kind: 'junction'; owners: string[] }
const EPS=.01
const near=(a:Position,b:Position)=>Math.hypot(a.x-b.x,a.y-b.y)<4
const cross=(a:Position,b:Position)=>a.x*b.y-a.y*b.x
const sub=(a:Position,b:Position)=>({x:a.x-b.x,y:a.y-b.y})
function intersection(a:Position,b:Position,c:Position,d:Position):Position|null {
  if(Math.max(a.x,b.x)+EPS<Math.min(c.x,d.x)||Math.max(c.x,d.x)+EPS<Math.min(a.x,b.x)||
     Math.max(a.y,b.y)+EPS<Math.min(c.y,d.y)||Math.max(c.y,d.y)+EPS<Math.min(a.y,b.y))return null
  const r=sub(b,a),s=sub(d,c),den=cross(r,s)
  if(Math.abs(den)<EPS)return null // Continuous shared segments are not repeated junction dots.
  const t=cross(sub(c,a),s)/den,u=cross(sub(c,a),r)/den
  if(t<-EPS||t>1+EPS||u<-EPS||u>1+EPS)return null
  return {x:a.x+t*r.x,y:a.y+t*r.y}
}
function sameStream(a:WireGeometry,b:WireGeometry):boolean {
  return a.kind==='data'&&b.kind==='data'&&a.source===b.source&&a.sourceHandle===b.sourceHandle&&a.tunnel===b.tunnel
}
/** Pure geometry, no graph mutation. Dots only on a shared data source, never on control fan-in. */
export function intersectionMarks(wires:WireGeometry[]):IntersectionMark[] {
  const marks:IntersectionMark[]=[]
  const input=[...wires].sort((a,b)=>a.id.localeCompare(b.id))
  for(let i=0;i<input.length;i++)for(let j=i+1;j<input.length;j++) {
    const a=input[i],b=input[j];if(a.points.length<2||b.points.length<2)continue
    if(!sameStream(a,b))continue // Unconnected crossings are intentionally unmarked.
    for(let x=1;x<a.points.length;x++)for(let y=1;y<b.points.length;y++) {
      const p=intersection(a.points[x-1],a.points[x],b.points[y-1],b.points[y]);if(!p)continue
      // Port terminals already have pins. Junction annotations must not cover them.
      if([a.points[0],a.points.at(-1)!,b.points[0],b.points.at(-1)!].some(end=>near(p,end)))continue
      {
        const rays=new Set<string>()
        for(const route of [a,b])for(let k=1;k<route.points.length;k++) {
          const start=route.points[k-1],end=route.points[k],v=sub(end,start),at=sub(p,start)
          if(Math.abs(cross(v,at))>EPS || p.x<Math.min(start.x,end.x)-EPS || p.x>Math.max(start.x,end.x)+EPS || p.y<Math.min(start.y,end.y)-EPS || p.y>Math.max(start.y,end.y)+EPS)continue
          for(const q of [start,end])if(Math.hypot(q.x-p.x,q.y-p.y)>EPS)rays.add(String(Math.round(Math.atan2(q.y-p.y,q.x-p.x)*100)))
        }
        if(rays.size<3)continue // Shared bend is not a branch junction.
      }
      const kind='junction' as const
      const existing=marks.find(m=>m.kind===kind&&near(m,p))
      if(existing){existing.owners=[...new Set([...existing.owners,a.id,b.id])];continue}
      marks.push({...p,id:`${kind}:${a.id}:${b.id}:${Math.round(p.x)}:${Math.round(p.y)}`,kind,owners:[a.id,b.id]})
      if(marks.length>=2000)return marks // Bounded visual annotations, never a bound on actual connections.
    }
  }
  return marks
}
/** Deterministic orthogonal path skeleton, shared output uses one trunk. */
export function orthogonalPoints(sx:number,sy:number,tx:number,ty:number,lane:number):Position[] {
  // A short forward gap is still forward: do not send it through the return lane.
  // Clamp the shared trunk to available space so even narrow gaps stay monotone in x.
  if(tx>sx) {
    const x=sx+Math.min((tx-sx)*.45,44+lane*16)
    return [{x:sx,y:sy},{x,y:sy},{x,y:ty},{x:tx,y:ty}].filter((p,i,a)=>!i||Math.hypot(p.x-a[i-1].x,p.y-a[i-1].y)>EPS)
  }
  const x1=sx+30+lane*12,x2=tx-30-lane*12,y=Math.min(sy,ty)-55-lane*14
  return [{x:sx,y:sy},{x:x1,y:sy},{x:x1,y},{x:x2,y},{x:x2,y:ty},{x:tx,y:ty}]
}
export function roundedPath(points:Position[],radius=8):string {
  if(points.length<2)return ''
  let path=`M ${points[0].x} ${points[0].y}`
  for(let i=1;i<points.length-1;i++){
    const a=points[i-1],b=points[i],c=points[i+1],l1=Math.hypot(b.x-a.x,b.y-a.y),l2=Math.hypot(c.x-b.x,c.y-b.y)
    if(!l1||!l2)continue
    const r=Math.min(radius,l1/2,l2/2)
    const before={x:b.x+(a.x-b.x)*r/l1,y:b.y+(a.y-b.y)*r/l1},after={x:b.x+(c.x-b.x)*r/l2,y:b.y+(c.y-b.y)*r/l2}
    path+=` L ${before.x} ${before.y} Q ${b.x} ${b.y} ${after.x} ${after.y}`
  }
  const end=points.at(-1)!;return path+` L ${end.x} ${end.y}`
}
