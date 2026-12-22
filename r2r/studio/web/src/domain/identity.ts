/** Prefixes satisfy existing task/step/service/source validators (including 48-char sources). */
export function newId(kind:'task'|'step'|'service'|'source'|'tunnel'|'arbiter',existing:Iterable<string>=[]):string {
 const used=new Set(existing)
 let id:string
 do {
  const bytes=globalThis.crypto.getRandomValues(new Uint8Array(16))
  bytes[6]=(bytes[6]!&0x0f)|0x40;bytes[8]=(bytes[8]!&0x3f)|0x80
  const hex=Array.from(bytes,b=>b.toString(16).padStart(2,'0')).join('')
  // Legacy stream tunnels allow only letters, numbers and underscores.
  id=kind+'_'+(kind==='tunnel'?hex:[hex.slice(0,8),hex.slice(8,12),hex.slice(12,16),hex.slice(16,20),hex.slice(20)].join('-'))
 }while(used.has(id))
 return id
}
export function identityLabel(name:unknown,id:string):string {
 const text=typeof name==='string'?name.trim():''
 return text&&text!==id?`${text}（${id}）`:id
}
