import { expect, it, vi } from 'vitest'
import { newId, identityLabel } from '../src/domain/identity'
it('generates unique UUID v4 identifiers accepted by every authoring validator',()=>{
 const ids=new Set<string>()
 for(const kind of ['task','step','service','source','tunnel'] as const)for(let i=0;i<25;i++){
  const id=newId(kind,ids)
  expect(id).toMatch(new RegExp('^'+kind+(kind==='tunnel'?'_[0-9a-f]{12}4[0-9a-f]{3}[89ab][0-9a-f]{15}$':'_[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$')))
  if(kind==='tunnel')expect(id).toMatch(/^[A-Za-z][A-Za-z0-9_]{0,63}$/)
  expect(id.length).toBeLessThanOrEqual(48)
  expect(ids.has(id)).toBe(false);ids.add(id)
 }
})
it('retries collisions and keeps names separate from identities',()=>{
 let n=0
 const mock=vi.spyOn(globalThis.crypto,'getRandomValues').mockImplementation((bytes:any)=>{bytes.fill(n++<2?0:1);return bytes})
 try{const first=newId('step');expect(newId('step',[first])).not.toBe(first)}finally{mock.mockRestore()}
 expect(identityLabel('饮品选择','ask')).toBe('饮品选择（ask）')
 expect(identityLabel(undefined,'ask')).toBe('ask')
})
