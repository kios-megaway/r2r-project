<script setup lang="ts">
import { onMounted, onBeforeUnmount, ref, watch } from 'vue'
import { EditorState } from '@codemirror/state'
import { EditorView, keymap, lineNumbers, highlightActiveLine, highlightActiveLineGutter, drawSelection } from '@codemirror/view'
import { defaultKeymap, history, historyKeymap, indentWithTab } from '@codemirror/commands'
import { python } from '@codemirror/lang-python'
import { syntaxHighlighting, indentUnit, bracketMatching } from '@codemirror/language'
import { pythonHighlighter } from '../domain/python-highlight'
const props=defineProps<{modelValue:string}>()
const emit=defineEmits<{'update:modelValue':[text:string];limit:[]}>()
const host=ref<HTMLElement>();let editor:EditorView|undefined
onMounted(()=>{
 editor=new EditorView({parent:host.value,state:EditorState.create({doc:props.modelValue,extensions:[
  lineNumbers(),highlightActiveLine(),highlightActiveLineGutter(),drawSelection(),history(),python(),
  syntaxHighlighting(pythonHighlighter),indentUnit.of('    '),bracketMatching(),
  keymap.of([...defaultKeymap,...historyKeymap,indentWithTab]),
  EditorView.contentAttributes.of({'aria-label':'编辑 Python 源码','spellcheck':'false'}),
  EditorState.changeFilter.of(transaction=>{
   if(transaction.newDoc.length>1024*1024){emit('limit');return false}
   return true
  }),
  EditorView.updateListener.of(update=>{if(update.docChanged)emit('update:modelValue',update.state.sliceDoc())}),
  EditorView.theme({
   '&':{height:'100%',backgroundColor:'#101a26',color:'#c9d6e4'},
   '.cm-scroller':{overflow:'auto',fontFamily:"'DejaVu Sans Mono',Consolas,monospace",fontSize:'12px',lineHeight:'21px'},
   '.cm-content':{padding:'18px 0',caretColor:'#8de9ce'},'.cm-line':{padding:'0 20px'},
   '.cm-gutters':{backgroundColor:'#121f2d',color:'#526b83',borderRight:'1px solid #27384a'},
   '.cm-lineNumbers .cm-gutterElement':{minWidth:'36px',padding:'0 14px 0 10px'},
   '.cm-activeLine,.cm-activeLineGutter':{backgroundColor:'#1a2e3a'},
   '&.cm-focused':{outline:'none'},'.cm-cursor':{borderLeftColor:'#8de9ce'},
   '&.cm-focused .cm-selectionBackground,.cm-selectionBackground':{backgroundColor:'#31566b'},
   '.cm-matchingBracket':{backgroundColor:'#326352',color:'#dcfff4'},
  },{dark:true}),
 ]})})
})
watch(()=>props.modelValue,value=>{
 if(editor&&value!==editor.state.sliceDoc())editor.dispatch({changes:{from:0,to:editor.state.doc.length,insert:value}})
})
onBeforeUnmount(()=>editor?.destroy())
</script>
<template><div ref="host" class="python-editor" data-testid="python-editor"/></template>
<style>.python-editor{flex:1;min-height:0;overflow:hidden}.python-editor .cm-editor{height:100%}</style>
