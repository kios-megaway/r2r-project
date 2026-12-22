import { pythonLanguage } from '@codemirror/lang-python'
import { highlightTree, tagHighlighter, tags } from '@lezer/highlight'
import type { SourceSegment, TokenKind } from './primitive-source'

// Same token classes for the live editor and the canvas read-only preview.
export const pythonHighlighter=tagHighlighter([
 {tag:tags.keyword,class:'py-keyword'}, {tag:tags.comment,class:'py-comment'},
 {tag:tags.string,class:'py-string'}, {tag:tags.number,class:'py-number'},
 {tag:[tags.definition(tags.variableName),tags.className],class:'py-definition'},
 {tag:tags.self,class:'py-self'}, {tag:tags.operator,class:'py-operator'},
])
export function highlightPython(source:string):SourceSegment[]{
 const segments:SourceSegment[]=[];let cursor=0
 highlightTree(pythonLanguage.parser.parse(source),pythonHighlighter,(from,to,classes)=>{
  if(from>cursor)segments.push({kind:'plain',text:source.slice(cursor,from)})
  segments.push({kind:classes.split(' ')[0].slice(3) as TokenKind,text:source.slice(from,to)})
  cursor=to
 })
 if(cursor<source.length)segments.push({kind:'plain',text:source.slice(cursor)})
 return segments
}
