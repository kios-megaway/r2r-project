import { describe, expect, it } from 'vitest'
import { readFileSync } from 'node:fs'
import { createHash } from 'node:crypto'
import { execFileSync } from 'node:child_process'
import { specs } from '../src/domain/catalog'
import { parseSourceSnapshot, snapshotUrl } from '../src/domain/primitive-source'

describe('read-only Python source snapshots',()=>{
 it('ships the exact registered Python sources with matching hashes and safe typed tokens',()=>{
  for(const spec of specs){
   const raw=readFileSync(`../../${spec.source}`)
   const data=JSON.parse(readFileSync(`public/primitive-sources/${spec.sourceHash}.json`,'utf8'))
   const snapshot=parseSourceSnapshot(data,spec)
   expect(createHash('sha256').update(raw).digest('hex')).toBe(spec.sourceHash)
   expect(snapshot.segments.map(s=>s.text).join('')).toBe(raw.toString('utf8'))
   expect(snapshot.segments.some(s=>s.kind==='keyword')).toBe(true)
   expect(snapshot.warning).toBe('')
   expect(snapshotUrl(spec,'/studio/')).toBe(`/studio/primitive-sources/${spec.sourceHash}.json`)
  }
 })
 it('rejects mismatched sources, malformed tokens and arbitrary URL paths',()=>{
  const spec=specs[0]
  const good=JSON.parse(readFileSync(`public/primitive-sources/${spec.sourceHash}.json`,'utf8'))
  for(const patch of [{source:'../../secret.py'},{sourceHash:'bad'},{segments:[{kind:'script',text:'bad'}]},{segments:[{kind:'plain',text:1}]},{segments:[{kind:'plain',text:'x'.repeat(1024*1024+1)}]}]){
   expect(()=>parseSourceSnapshot({...good,...patch},spec)).toThrow()
  }
  expect(()=>snapshotUrl({...spec,sourceHash:'../../secret'},'/')).toThrow()
 })
 it('tokenizer preserves multiline strings, decorators, Unicode, CRLF, HTML-like text and never executes code',()=>{
  const python=String.raw`
import json
from source_snapshot import highlight
samples = [
    '@decorator\ndef example(self, x=42):\n    # 中文注释\n    return """first\n<script>alert(1)</script>\nlast"""\n',
    'class Demo:\r\n    text = "中文"\r\n',
    'raise RuntimeError("must never execute")\n',
    'value = "unterminated triple\n"""',
    '',
]
result = []
for text in samples:
    segments, warning = highlight(text)
    assert ''.join(s['text'] for s in segments) == text
    result.append({'segments': segments, 'warning': warning})
print(json.dumps(result))
`
  const cases=JSON.parse(execFileSync('python3',['-c',python],{cwd:'../scripts',encoding:'utf8'}))
  expect(cases[0].segments).toContainEqual({kind:'definition',text:'example'})
  expect(cases[0].segments).toContainEqual({kind:'number',text:'42'})
  expect(cases[0].segments.some((s:any)=>s.kind==='comment'&&s.text.includes('中文'))).toBe(true)
  expect(cases[0].segments.some((s:any)=>s.kind==='string'&&s.text.includes('<script>'))).toBe(true)
  expect(cases[3].warning).not.toBe('')
 })
})

import { highlightPython } from '../src/domain/python-highlight'
describe('live Python draft highlighting',()=>{
 it('preserves text including incomplete Python, Unicode and markup without generating HTML',()=>{
  for(const source of ['','# 中文\nanswer = 42\n', 'def foo(:\n  pass', 'x = """first\nlast"""', 'x = "<script>alert(1)</script>"', 'x="中文"\r\n']){
   expect(highlightPython(source).map(s=>s.text).join('')).toBe(source)
  }
 })
 it('highlights keywords, names, strings, numbers and comments in edits',()=>{
  const tokens=highlightPython('def foo(self):\n    # 中文\n    return "value", 42\n')
  for(const kind of ['keyword','definition','string','number','comment'])expect(tokens.some(s=>s.kind===kind)).toBe(true)
 })
})

import { primitiveSourceForm } from '../src/domain/primitive-source'
describe('primitive authoring forms',()=>{
 it('recognizes both forms while preserving compatibility with older catalogs',()=>{
  expect(primitiveSourceForm({source:'primitives/python/R2R_Test_Echo.py'})).toBe('single-file')
  expect(primitiveSourceForm({source:'primitives/python/R2R_Test_Echo/primitive.py'})).toBe('package')
  expect(primitiveSourceForm({source:'primitives/python/R2R_Test_Echo/__init__.py'})).toBe('package')
  expect(primitiveSourceForm({source:'other/implementation.py',sourceForm:'package'})).toBe('package')
 })
 it('discovers packages and single files without importing their code',()=>{
  const script = `
import tempfile, pathlib, sys
sys.path.insert(0, '../scripts')
from primitive_catalog import discover_sources
with tempfile.TemporaryDirectory() as tmp:
    root = pathlib.Path(tmp)
    single = root / 'R2R_Test_Single.py'
    single.write_text('raise RuntimeError("must not import")')
    package = root / 'R2R_Test_Package'
    package.mkdir()
    (package / '__init__.py').write_text('from .primitive import UserPrimitive')
    (package / 'primitive.py').write_text('raise RuntimeError("must not import")')
    (root / 'helper.py').write_text('')
    found = discover_sources([root])
    assert (single, 'single-file') in found
    assert (package / 'primitive.py', 'package') in found
    assert len(found) == 2
`
  expect(()=>execFileSync('python3',['-c',script],{encoding:'utf8'})).not.toThrow()
 })
})
