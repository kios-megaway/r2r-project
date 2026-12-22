<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, ref } from 'vue'
import { FileCode2, LockKeyhole, Info, X, RotateCw, TriangleAlert, Pencil, Download } from 'lucide-vue-next'
import PythonEditor from './PythonEditor.vue'
import { highlightPython } from '../domain/python-highlight'
import { catalog, title } from '../domain/catalog'
import { parseSourceSnapshot, snapshotUrl, primitiveSourceForm, type SourceSnapshot } from '../domain/primitive-source'
const props=defineProps<{action:string;editable:boolean;draft?:string}>()
const emit=defineEmits<{close:[];change:[text:string,baseline:string]}>()
const dialog=ref<HTMLDialogElement>(),snapshot=ref<SourceSnapshot>(),loading=ref(false),error=ref('')
const spec=computed(()=>catalog.get(props.action))
const sourceForm=computed(()=>spec.value?primitiveSourceForm(spec.value):undefined)
const baseline=computed(()=>snapshot.value?.segments.map(s=>s.text).join('')||'')
const text=computed(()=>props.draft??baseline.value)
const segments=computed(()=>props.draft!==undefined?highlightPython(text.value):snapshot.value?.segments||[])
const changed=computed(()=>props.draft!==undefined)
const editorNotice=ref('')
const lineCount=computed(()=>text.value.split('\n').length)
let controller:AbortController|undefined
async function load(){
 controller?.abort();snapshot.value=undefined;error.value=''
 if(!spec.value){error.value='此原语没有随工作台发布的源码快照。不会从 action 名称猜测或读取本地路径。';return}
 const request=new AbortController();controller=request;loading.value=true
 try{
  const response=await fetch(snapshotUrl(spec.value,import.meta.env.BASE_URL),{signal:request.signal})
  if(!response.ok)throw new Error('源码快照加载失败，请确认已同步并发布静态资源。')
  const raw=await response.text()
  if(raw.length>8*1024*1024)throw new Error('源码快照过大，无法显示。')
  const data=parseSourceSnapshot(JSON.parse(raw),spec.value)
  if(!request.signal.aborted)snapshot.value=data
 }catch(e){if(!request.signal.aborted)error.value=e instanceof Error?e.message:String(e)}
 finally{if(!request.signal.aborted)loading.value=false}
}
function change(value:string){
 if(props.editable&&snapshot.value){editorNotice.value='';emit('change',value,baseline.value)}
}
function restore(){
 if(props.editable&&changed.value&&window.confirm('放弃此原语的源码草稿，恢复发布时的快照？'))change(baseline.value)
}
function exportPython(){
 if(!props.editable||!snapshot.value||!spec.value)return
 const url=URL.createObjectURL(new Blob([text.value],{type:'text/x-python;charset=utf-8'}))
 const link=document.createElement('a');link.href=url;link.download=spec.value.source.split('/').at(-1)||'primitive.py';link.click()
 setTimeout(()=>URL.revokeObjectURL(url),1000)
 editorNotice.value='已发起 .py 下载；未覆盖项目文件，也未更新运行时或蓝图接口。'
}
function keyboard(event:KeyboardEvent){
 event.stopPropagation()
 if((event.ctrlKey||event.metaKey)&&event.key.toLowerCase()==='s'){
  event.preventDefault();exportPython()
 }
 if(!props.editable&&(event.ctrlKey||event.metaKey)&&['z','y'].includes(event.key.toLowerCase()))event.preventDefault()
}
onMounted(()=>{dialog.value?.showModal();load()})
onBeforeUnmount(()=>{controller?.abort();dialog.value?.close()})
</script>
<template>
 <dialog ref="dialog" class="primitive-source-dialog" aria-labelledby="primitive-source-title" @cancel.prevent="emit('close')" @keydown="keyboard">
  <header class="primitive-source-heading">
   <div class="source-file-icon"><FileCode2 :size="22"/></div>
   <div class="primitive-source-title"><span class="eyebrow">PRIMITIVE SOURCE</span><h2 id="primitive-source-title">{{ title(action) }} <span>Python · {{ sourceForm==='package'?'目录包':'单文件' }}</span></h2></div>
   <span class="source-readonly"><Pencil v-if="editable" :size="13"/><LockKeyhole v-else :size="13"/>{{ editable?'原语库 · 可编辑':'画布 · 只读' }}</span>
   <button class="icon-button" autofocus aria-label="关闭原语源码" @click="emit('close')"><X :size="19"/></button>
  </header>
  <div class="primitive-source-meta"><code>{{ action }}</code><span>{{ spec?.source || '无源码快照' }}</span></div>
  <p class="primitive-source-notice"><Info :size="14"/><span>{{ editable?'离线源码快照 · 编辑仅保留在当前页面，可导出 .py；刷新前请导出。不会直接覆盖项目文件或执行原语。':'离线源码快照 · 画布只能查看；如有原语库草稿则展示同一份内容，请到原语库编辑。' }} 此文件是共享实现，不是当前步骤的专属代码。</span></p>
  <p v-if="sourceForm==='package'" class="primitive-source-warning">此文件属于目录包，导出 .py 仅包含当前模块。分发时请使用 r2r pack 打包整个目录，以包含内部模块和资源。</p>
  <div v-if="loading" class="primitive-source-state" role="status"><RotateCw :size="22"/><p>正在加载 Python 源码…</p></div>
  <div v-else-if="error" class="primitive-source-state" role="alert"><TriangleAlert :size="24"/><p>{{ error }}</p><button v-if="spec" class="button" @click="load"><RotateCw :size="14"/>重新加载</button></div>
  <template v-else-if="snapshot">
   <div v-if="editable" class="primitive-source-actions">
    <span :class="{'text-amber':changed}">{{ changed?'源码草稿 · 未写入项目':'发布快照 · 尚未修改' }}</span><div class="spacer"/>
    <button class="button small-button" :disabled="!changed" @click="restore">恢复快照</button>
    <button class="button small-button primary" @click="exportPython"><Download :size="13"/>导出 .py</button>
   </div>
   <p v-if="changed" class="primitive-source-warning">正在{{ editable?'编辑':'查看' }}原语库源码草稿 · 蓝图端口/spec 仍来自发布快照，未根据草稿重新解析；运行时未更新。</p>
   <p v-if="editorNotice" class="primitive-source-warning" role="status">{{ editorNotice }}</p>
   <p v-if="snapshot.warning" class="primitive-source-warning" role="status">{{ snapshot.warning }}</p>
   <PythonEditor v-if="editable" :model-value="text" @update:model-value="change" @limit="editorNotice='源码超过 1 Mi 字符，未应用本次修改。'"/>
   <div v-else class="primitive-source-code" tabindex="0" role="region" aria-label="只读 Python 源码" :aria-busy="loading">
    <pre class="python-line-numbers" aria-hidden="true"><span v-for="n in lineCount" :key="n">{{ n }}</span></pre>
    <pre class="python-code"><code data-testid="python-source-text"><span v-for="(segment,i) in segments" :key="i" :class="'py-'+segment.kind">{{ segment.text }}</span></code></pre>
   </div>
  </template>
  <footer class="primitive-source-footer"><span>Python · UTF-8<span v-if="snapshot"> · {{ lineCount }} 行</span></span><span v-if="spec" :title="spec.sourceHash">快照 SHA-256 {{ spec.sourceHash.slice(0,12) }}</span><span>{{ editable?'仅页面草稿 · 无运行能力':'仅查看 · 无运行能力' }}</span></footer>
 </dialog>
</template>
<style>
.primitive-source-dialog{width:min(1080px,calc(100vw - 48px));height:min(830px,calc(100dvh - 64px));max-width:none;max-height:none;padding:0;margin:auto;border:1px solid #3b5368;border-radius:10px;color:#c9d6e4;background:#141e2b;box-shadow:0 28px 100px #0009;overflow:hidden}
.primitive-source-dialog[open]{display:flex;flex-direction:column}
.primitive-source-dialog::backdrop{background:#080e18b8;backdrop-filter:blur(3px)}
.primitive-source-heading{display:flex;align-items:center;gap:13px;padding:18px 22px;border-bottom:1px solid #2e4052;background:#1a2736;flex-shrink:0}
.source-file-icon{color:#8de9ce;background:#244038;border:1px solid #4e8b775e;border-radius:7px;padding:9px;display:flex}
.primitive-source-title{flex:1;min-width:0}.primitive-source-title .eyebrow{color:#7798aa;font-size:9px;letter-spacing:1.8px}
.primitive-source-title h2{margin:5px 0 0;font-size:17px;color:#e0eaf2}.primitive-source-title h2 span{font-size:11px;font-weight:400;color:#89a4be;margin-left:8px}
.source-readonly{display:flex;align-items:center;gap:5px;color:#b5c8d4;font-size:11px;background:#263749;border:1px solid #3b5065;border-radius:4px;padding:4px 8px}
.primitive-source-meta{padding:11px 22px;display:flex;align-items:center;gap:10px 22px;flex-wrap:wrap;font-size:11px;border-bottom:1px solid #283949;flex-shrink:0;overflow-wrap:anywhere}.primitive-source-meta code{color:#91dbcb}.primitive-source-meta span{color:#8fa6bd}
.primitive-source-notice{margin:0;padding:10px 22px;display:flex;align-items:flex-start;gap:8px;font-size:11px;line-height:1.65;color:#8ea9be;background:#182634;flex-shrink:0}.primitive-source-notice svg{flex-shrink:0;margin-top:2px}
.primitive-source-code{flex:1;min-height:0;display:flex;overflow:auto;background:#101a26;tab-size:4;outline-offset:-2px}
.primitive-source-code pre{margin:0;padding:18px 0;font:12px/21px 'DejaVu Sans Mono','SFMono-Regular',Consolas,monospace;white-space:pre;text-align:left}
.primitive-source-code .python-line-numbers{position:sticky;left:0;z-index:1;min-width:54px;flex-shrink:0;padding-left:12px;padding-right:14px;text-align:right;color:#526b83;background:#121f2d;border-right:1px solid #27384a;user-select:none}
.python-line-numbers span{display:block;height:21px}
.primitive-source-code .python-code{padding-left:20px;padding-right:28px;color:#c9d6e4;flex:1}.python-code code{font:inherit}
.py-comment{color:#7f96a9;font-style:italic}.py-keyword{color:#c5a8f0}.py-string{color:#91d4b6}.py-number{color:#edbd80}.py-definition{color:#83c9eb}.py-self{color:#e5b47d}.py-operator{color:#9fbcd0}
.primitive-source-actions{display:flex;align-items:center;gap:10px;padding:9px 22px;background:#1a2736;border-bottom:1px solid #2c3d50;flex-shrink:0;font-size:11px;flex-wrap:wrap}
.primitive-source-footer{display:flex;gap:12px;justify-content:space-between;padding:10px 20px;border-top:1px solid #2c3d50;background:#192635;color:#8ea6bc;font-size:10px;flex-wrap:wrap;flex-shrink:0}
.primitive-source-state{flex:1;display:flex;flex-direction:column;align-items:center;justify-content:center;gap:12px;padding:24px;color:#9eb4c9;text-align:center}.primitive-source-state p{max-width:540px;line-height:1.8;overflow-wrap:anywhere}.primitive-source-warning{margin:0;padding:8px 22px;color:#e4bc7e;font-size:11px}
@media(max-width:640px){.primitive-source-dialog{width:calc(100vw - 16px);height:calc(100dvh - 24px)}.primitive-source-heading{padding:12px;gap:8px}.primitive-source-title h2{font-size:14px}.primitive-source-meta,.primitive-source-notice{padding:9px 12px}.primitive-source-actions{display:flex;align-items:center;gap:10px;padding:9px 22px;background:#1a2736;border-bottom:1px solid #2c3d50;flex-shrink:0;font-size:11px;flex-wrap:wrap}
.primitive-source-footer{padding:9px 12px}.source-file-icon{display:none}}
</style>
