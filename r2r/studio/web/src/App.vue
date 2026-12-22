<script setup lang="ts">
import { version as studioVersion } from '../package.json'
import { newId } from './domain/identity'
import { computed, defineAsyncComponent, nextTick, onMounted, onBeforeUnmount, ref } from 'vue'
import { stringify } from 'yaml'
import { Play, Info, ScanEye, ArrowDownToLine, ArrowUpFromLine, Blocks, Check, CheckCircle2, ChevronDown, CircleHelp, Code2, FileCode2, FolderOpen, Grid2X2, Layers3, LockKeyhole, Menu, Plus, Radio, Redo2, Search, ShieldCheck, TriangleAlert, Undo2, Workflow, X, XCircle, Zap, PanelBottomClose, PanelBottomOpen } from 'lucide-vue-next'
import type { Connection } from '@vue-flow/core'
import GraphCanvas from './components/GraphCanvas.vue'
import Inspector from './components/Inspector.vue'
import TaskWorkspace070 from './components/TaskWorkspace070.vue'
import { is070 } from './domain/task070'
import './task070.css'
import { catalog, category, specs, title } from './domain/catalog'
import { clone, localIssues, MAX_FILE_BYTES, parseTask, taskLock } from './domain/document'
import { addStep, connectSteps, deleteStep, disconnect, duplicateStep, removeField, renameStep, setField } from './domain/commands'
import { emptyLayout, parseLayout } from './domain/layout'
import examples from './data/examples.json'
import type { Dict, Layout, Position, View } from './domain/types'

const RuntimePanel=defineAsyncComponent(()=>import('./components/RuntimePanel.vue'))
const runtimeConnected=ref(false),runtimeOpened=ref(false)
function openRuntime(){runtimeOpened.value=true;lowerTab.value='运行状态';lowerOpen.value=true}
const runtimeBlocked=computed(()=>sourceDraft.value!==source.value?'YAML 有未应用修改，请先应用':pythonDrafts.value.size?'Python 页面草稿尚未部署，请先导出并由开发者部署、清除草稿后再启动':parsed.value.locked||(!task.value?.operations?'当前 Bridge 尚未提供 0.7.0 分层任务的一键启动接口；请导出部署，或关联已有会话查看状态':'') )

const PrimitiveSource=defineAsyncComponent(()=>import('./components/PrimitiveSource.vue'))
const sourceAction=ref<string|null>(null),sourceEditable=ref(false)
const pythonDrafts=ref(new Map<string,string>())
const currentPythonDraft=computed(()=>{const spec=catalog.get(sourceAction.value||'');return spec?pythonDrafts.value.get(spec.source):undefined})
function openPrimitiveSource(action:string,editable:boolean){sourceEditable.value=editable;sourceAction.value=action}
function changePythonSource(text:string,baseline:string){
 const spec=catalog.get(sourceAction.value||'')
 if(!sourceEditable.value||!spec)return
 if(text===baseline)pythonDrafts.value.delete(spec.source)
 else pythonDrafts.value.set(spec.source,text)
}
const source=ref(''),filename=ref('tasks.yaml'),origin=ref(''),exampleId=ref('fulfillment'),taskIndex=ref(0)
const loaded=ref(false),savedSource=ref(''),layout=ref<Layout>(emptyLayout()),revision=ref(0)
const view=ref<View>('resources'),selected=ref<string|null>(null),edge=ref<Dict|null>(null)
const sourceDraft=ref(''),search=ref(''),filter=ref('全部'),lowerTab=ref('问题'),lowerOpen=ref(true), libraryView=ref<'library'|'outline'>('library')
const menu=ref(false),help=ref(false),paletteOpen=ref(false),toast=ref(''),toastError=ref(false),importError=ref(''),layoutWarning=ref('')
let toastTimer:ReturnType<typeof setTimeout>
const fileInput=ref<HTMLInputElement>(),layoutInput=ref<HTMLInputElement>(),canvas=ref<InstanceType<typeof GraphCanvas>>()
const parsed=computed(()=>parseTask(source.value))
const task=computed(()=>parsed.value.tasks[taskIndex.value])
const modern=computed(()=>is070(task.value)&&!task.value?.operations)
const modernCanvas=ref<InstanceType<typeof TaskWorkspace070>>()
const modernIssues=ref(false)
const lock=computed(()=>parsed.value.locked||taskLock(task.value))
const issues=computed(()=>localIssues(parsed.value,taskIndex.value))
const errors=computed(()=>issues.value.filter(i=>i.severity==='error'))
const warnings=computed(()=>issues.value.filter(i=>i.severity==='warning'))
const currentStep=computed(()=>task.value?.steps.find((s:Dict)=>s.step_id===selected.value))
const dirty=computed(()=>source.value!==savedSource.value)
const resident=computed(()=>!!task.value?.operations||task.value?.steps.some((s:Dict)=>s.action==='R2R.Core.OperationPipeline'))
const stepCount=computed(()=>task.value?.steps.length||0)
const sourceLines=computed(()=>sourceDraft.value.split('\n'))
const milestoneCount=computed(()=>task.value?.steps.filter((s:Dict)=>s.milestone?.enabled!==false&&s.milestone || s.action==='R2R.VLM.ResidentMilestone').length||0)
const backgroundCount=computed(()=>task.value?.steps.filter((s:Dict)=>s.background===true).length||0)
const tabs=['全部','视觉','动作','编排','校验','工具']
const shownSpecs=computed(()=>specs.filter(s=>(filter.value==='全部'||category(s.id)===filter.value)&&(`${s.id} ${title(s.id)} ${s.summary}`).toLowerCase().includes(search.value.toLowerCase())).sort((a,b)=>Number(b.id.startsWith('R2R.FC.'))-Number(a.id.startsWith('R2R.FC.'))||a.id.localeCompare(b.id)))
const history=ref<{source:string;layout:Layout;label:string}[]>([]),future=ref<typeof history.value>([]),activity=ref<{text:string;at:string}[]>([])

function notify(message:string,error=false){toast.value=message;toastError.value=error;clearTimeout(toastTimer);toastTimer=setTimeout(()=>toast.value='',6000)}
function record(message:string){activity.value=[{text:message,at:new Date().toLocaleTimeString('zh-CN',{hour12:false})},...activity.value].slice(0,80)}
function pushHistory(label:string){history.value=[...history.value,{source:source.value,layout:clone(layout.value),label}].slice(-80);future.value=[]}
function commit(text:string,label:string){
 if(text===source.value)return
 pushHistory(label);source.value=text;sourceDraft.value=text;revision.value++;record(label)
}
function run(action:()=>void){if(sourceDraft.value!==source.value){notify('YAML 有未应用修改，请先应用或还原，再编辑画布。',true);return}try{action()}catch(e){notify(e instanceof Error?e.message:String(e),true)}}
function field(path:string[],value:unknown){if(selected.value)run(()=>commit(setField(parsed.value,taskIndex.value,selected.value!,path,value),'更新 '+selected.value+' · '+path.join('.')))}
function remove(path:string[]){if(selected.value)run(()=>commit(removeField(parsed.value,taskIndex.value,selected.value!,path),'移除 '+path.join('.')))}
function rename(id:string){if(!selected.value)return;run(()=>{
 const from=selected.value!,next=renameStep(parsed.value,taskIndex.value,from,id)
 commit(next,`重命名 ${from} → ${id}`)
 const layouts=layout.value.tasks[task.value!.id]
 if(layouts)for(const positions of Object.values(layouts)){if(positions[from]){positions[id]=positions[from];delete positions[from]}}
 selected.value=id
})}
function add(action:string,position?:Position){run(()=>{
 const result=addStep(parsed.value,taskIndex.value,action)
 // One undo transaction contains the YAML addition and its separate layout.
 commit(result.text,'添加 '+title(action))
 if(position&&task.value){
  layout.value.tasks[task.value.id] ||= {}
  layout.value.tasks[task.value.id][view.value] ||= {}
  layout.value.tasks[task.value.id][view.value][result.id]={...position}
 }
 selected.value=result.id;edge.value=null;paletteOpen.value=false
 // Palette drops keep the current viewport; a button add still focuses its
 // automatically placed node because there is no pointer release position.
 if(!position)nextTick(()=>setTimeout(()=>canvas.value?.focus(result.id),70))
})}
function duplicate(){if(!selected.value)return;run(()=>{const result=duplicateStep(parsed.value,taskIndex.value,selected.value!);commit(result.text,'复制节点（不复制控制依赖或输出）');selected.value=result.id;notify('已复制；请明确连接新节点的依赖与输出。')})}
function removeNode(){if(!selected.value)return;if(!window.confirm(`删除步骤 ${selected.value}？有下游引用时将阻止删除。`))return;run(()=>{commit(deleteStep(parsed.value,taskIndex.value,selected.value!),'删除 '+selected.value);selected.value=null})}
function connect(connection:Connection){run(()=>{commit(connectSteps(parsed.value,taskIndex.value,connection),'连接 '+connection.source+' → '+connection.target);notify(connection.sourceHandle==='exec:out'?'执行依赖已创建':'数据连接已创建；未自动添加启动依赖。')})}
function disconnectEdge(){if(edge.value)run(()=>{commit(disconnect(parsed.value,taskIndex.value,{...edge.value!.data,target:edge.value!.target}),'断开 '+edge.value!.source+' → '+edge.value!.target);edge.value=null})}
function move(positions:Record<string,Position>){
 if(!task.value)return
 const existing=layout.value.tasks[task.value.id]?.[view.value]||{}
 if(Object.entries(positions).every(([id,p])=>existing[id]?.x===p.x&&existing[id]?.y===p.y))return
 pushHistory('移动节点布局')
 layout.value.tasks[task.value.id] ||= {};layout.value.tasks[task.value.id][view.value]={...existing,...positions}
}
function arrange(){if(!task.value)return;pushHistory('自动布局');if(layout.value.tasks[task.value.id])delete layout.value.tasks[task.value.id][view.value];record('重新排列画布（不修改任务 YAML）')}
function undo(){if(sourceDraft.value!==source.value){notify('请先应用或还原 YAML 文本修改。',true);return}const last=history.value.at(-1);if(!last)return;future.value.push({source:source.value,layout:clone(layout.value),label:last.label});history.value=history.value.slice(0,-1);source.value=last.source;layout.value=clone(last.layout);sourceDraft.value=source.value;taskIndex.value=Math.min(taskIndex.value,Math.max(0,parsed.value.tasks.length-1));revision.value++;selected.value=null;edge.value=null;record('撤销：'+last.label)}
function redo(){if(sourceDraft.value!==source.value){notify('请先应用或还原 YAML 文本修改。',true);return}const last=future.value.at(-1);if(!last)return;history.value.push({source:source.value,layout:clone(layout.value),label:last.label});future.value=future.value.slice(0,-1);source.value=last.source;layout.value=clone(last.layout);sourceDraft.value=source.value;taskIndex.value=Math.min(taskIndex.value,Math.max(0,parsed.value.tasks.length-1));revision.value++;selected.value=null;edge.value=null;record('重做：'+last.label)}
function confirmReplace(){return !(dirty.value||sourceDraft.value!==source.value||history.value.length)||window.confirm('当前草稿或布局尚未导出，是否放弃并打开另一个文件？')}
function acceptFile(text:string,name:string,where:string){
 const model=parseTask(text)
 source.value=text;sourceDraft.value=text;savedSource.value=text;filename.value=name;origin.value=where
 layout.value=emptyLayout();taskIndex.value=0;selected.value=null;edge.value=null;history.value=[];future.value=[];revision.value++
 loaded.value=true;importError.value='';layoutWarning.value=''
 view.value=model.locked?'yaml':'resources';activity.value=[];record('打开 '+name+' · '+where)
 if(model.locked)notify('源码已保留，无法投影到画布：'+model.locked,true)
}
async function loadExample(id:string,initial=false){
 if(!initial&&!confirmReplace())return
 const example=examples.find(e=>e.id===id);if(!example)return
 try{
  const response=await fetch(`${import.meta.env.BASE_URL}examples/${id}.yaml`)
  if(!response.ok)throw new Error('无法加载样例')
  acceptFile(await response.text(),id==='foreach'?'foreach-tasks.yaml':id==='resident'?'pipeline-tasks.yaml':'tasks.yaml',example.source)
  exampleId.value=id;menu.value=false
 }catch(e){importError.value=String(e);notify('加载失败，可使用导入 YAML 打开本地文件。',true)}
}
async function openFile(event:Event){
 const input=event.target as HTMLInputElement,file=input.files?.[0];input.value=''
 if(!file)return
 if(file.size>MAX_FILE_BYTES){notify('文件超过 1 MiB，未读取。',true);return}
 if(!confirmReplace())return
 try{acceptFile(await file.text(),file.name,'用户选择的本地文件');exampleId.value=''}catch(e){notify(String(e),true)}
}
function download(text:string,name:string){const url=URL.createObjectURL(new Blob([text],{type:'application/yaml;charset=utf-8'}));const a=document.createElement('a');a.href=url;a.download=name;document.body.appendChild(a);a.click();a.remove();setTimeout(()=>URL.revokeObjectURL(url),1000)}
function exportYaml(){
 if(sourceDraft.value!==source.value){notify('YAML 文本有未应用修改，请先应用或还原。',true);view.value='yaml';return}
 if(!source.value)return
 if(errors.value.length&&!window.confirm('当前存在离线检查错误。仍要导出草稿原文？（不会执行）'))return
 download(source.value,filename.value);savedSource.value=source.value;record('导出 '+filename.value);notify('已下载 YAML；不会覆盖工作区文件，也不会执行任务。')
}
function exportLayout(){download(stringify(layout.value,{lineWidth:110}),filename.value.replace(/\.(yaml|yml)$/i,'')+'.layout.yaml');notify('布局已单独导出，任务 YAML 不含坐标。')}
async function importLayout(event:Event){const input=event.target as HTMLInputElement,file=input.files?.[0];input.value='';if(!file)return
 if(file.size>MAX_FILE_BYTES){notify('布局文件超过上限',true);return}
 try{const next=parseLayout(await file.text());pushHistory('导入布局');layout.value=next;layoutWarning.value=task.value&&!next.tasks[task.value.id]?'布局中没有当前任务，使用自动布局。':'';notify('已应用布局；没有修改 task');setTimeout(()=>canvas.value?.fit(),60)}catch(e){notify(String(e),true)}
}
function switchView(next:View){if(view.value==='yaml'&&sourceDraft.value!==source.value&&next!=='yaml'){notify('YAML 中的编辑尚未应用，画布仍显示已应用版本。')}view.value=next;edge.value=null}
function selectTask(event:Event){taskIndex.value=Number((event.target as HTMLSelectElement).value);selected.value=null;edge.value=null;if(view.value==='yaml')sourceDraft.value=source.value}
function applyYaml(){const model=parseTask(sourceDraft.value);if(model.locked){notify(model.locked,true);return}commit(sourceDraft.value,'应用 YAML 源码修改');taskIndex.value=Math.min(taskIndex.value,model.tasks.length-1);notify('已应用源码；请查看离线问题列表。')}
function newTask(){if(!confirmReplace())return;acceptFile('# 新建 R2R 任务\ntasks:\n  - id: '+newId('task')+'\n    name: 新建任务\n    graph_version: 2\n    services: {}\n    data_sources: {}\n    steps: []\n','tasks.yaml','新建文档');exampleId.value='';notify('添加普通步骤、服务或数据源，开始编排。')}
function validate(){lowerOpen.value=true;lowerTab.value='问题';record(`离线检查：${errors.value.length} 个错误，${warnings.value.length} 个警告`);notify(`离线检查完成：${errors.value.length} 个错误、${warnings.value.length} 个警告。本次未调用 daemon 校验。`,errors.value.length>0)}
function selectIssue(id?:string){if(!id)return;selected.value=id;edge.value=null;if(view.value==='yaml')view.value='resources';setTimeout(()=>canvas.value?.focus(id),50)}
function startDrag(event:DragEvent,id:string){event.dataTransfer?.setData('application/r2r-primitive',id);if(event.dataTransfer)event.dataTransfer.effectAllowed='copy'}
function beforeUnload(event:BeforeUnloadEvent){if(pythonDrafts.value.size||dirty.value||sourceDraft.value!==source.value||history.value.some(h=>h.label.includes('布局'))){event.preventDefault();event.returnValue=''}}
function keyboard(event:KeyboardEvent){
 if(sourceAction.value)return
 if((event.ctrlKey||event.metaKey)&&event.key.toLowerCase()==='s'){event.preventDefault();exportYaml();return}
 const target=event.target as HTMLElement;if(target.closest('input,textarea,select,[contenteditable="true"]'))return
 if((event.ctrlKey||event.metaKey)&&event.key.toLowerCase()==='z'){event.preventDefault();event.shiftKey?redo():undo()}
 if((event.ctrlKey||event.metaKey)&&event.key.toLowerCase()==='y'){event.preventDefault();redo()}
 if(event.key==='Escape'){help.value=false;menu.value=false;edge.value=null;paletteOpen.value=false}
}
onMounted(()=>{loadExample(new URLSearchParams(location.search).get('example')||'fulfillment',true);window.addEventListener('beforeunload',beforeUnload);window.addEventListener('keydown',keyboard)})
onBeforeUnmount(()=>{window.removeEventListener('beforeunload',beforeUnload);window.removeEventListener('keydown',keyboard);clearTimeout(toastTimer)})
</script>
<template>
  <div class="studio-shell">
    <header class="topbar">
      <div class="brand"><div class="brand-mark"><Blocks :size="23" stroke-width="1.7"/></div><div><strong>R2R <span>STUDIO</span></strong><small>BLUEPRINT EDITOR</small></div></div>
      <div class="document-crumb"><span class="crumb-divider">/</span><FolderOpen :size="15"/><button class="document-menu-button" @click="menu=!menu" aria-label="打开文件菜单">{{ filename }}<ChevronDown :size="13"/></button><span :class="['dirty-indicator',dirty?'unsaved':'']">{{ dirty?'草稿已修改':'本地副本' }}</span>
        <div v-if="menu" class="document-menu"><button @click="newTask();menu=false"><Plus :size="15"/>新建任务</button><button @click="fileInput?.click();menu=false"><FolderOpen :size="15"/>导入 YAML 文件</button><div class="menu-label">仓库中的真实样例</div><button v-for="example in examples" :key="example.id" @click="loadExample(example.id)"><FileCode2 :size="14"/>{{ example.title }}<Check v-if="exampleId===example.id" :size="13"/></button><hr/><button @click="layoutInput?.click();menu=false"><Layers3 :size="14"/>导入布局</button><button @click="exportLayout();menu=false"><ArrowDownToLine :size="14"/>导出布局</button></div>
      </div>
      <div class="top-actions"><span class="offline"><span :class="['dot',runtimeConnected?'teal':'amber']"/>{{ runtimeConnected?'运行时已连接':'离线编辑' }}</span><button class="button secondary" @click="fileInput?.click()"><ArrowUpFromLine :size="14"/><span>导入</span></button><button class="button primary" @click="exportYaml" :disabled="!loaded"><ArrowDownToLine :size="15"/>导出 YAML</button><button class="icon-button" aria-label="帮助与功能边界" title="帮助" @click="help=true"><CircleHelp :size="18"/></button></div>
      <input ref="fileInput" data-testid="yaml-upload" type="file" accept=".yaml,.yml,.json" hidden @change="openFile"/><input ref="layoutInput" data-testid="layout-upload" type="file" accept=".yaml,.yml,.json" hidden @change="importLayout"/>
    </header>
    <div v-if="modern && view!=='yaml' && task" class="workspace modern070">
      <div class="modern070-bar"><select :value="taskIndex" aria-label="当前任务" @change="selectTask"><option v-for="(t,i) in parsed.tasks" :key="t.id" :value="i">{{ t.name||t.id }}</option></select><span class="modern070-note">分层编排 · 共用原语 · 事件驱动</span><div class="spacer"/><button class="icon-button" aria-label="撤销" :disabled="!history.length" @click="undo"><Undo2 :size="16"/></button><button class="icon-button" aria-label="重做" :disabled="!future.length" @click="redo"><Redo2 :size="16"/></button><button class="button secondary" @click="modernIssues=!modernIssues"><ShieldCheck :size="14"/>检查 <span class="modern070-problems">{{ errors.length }} 错误 · {{ warnings.length }} 警告</span></button><button class="button secondary" @click="openRuntime"><Play :size="14"/>运行状态</button><button class="button secondary" @click="switchView('yaml')"><Code2 :size="14"/>YAML</button></div>
      <TaskWorkspace070 ref="modernCanvas" :task="task" :parsed="parsed" :task-index="taskIndex" :layout="layout" :view="view" :blocked="sourceDraft!==source" @change="(text,label)=>run(()=>commit(text,label))" @error="notify($event,true)" @move="move" @arrange="arrange" @source="openPrimitiveSource($event,false)" @yaml="switchView('yaml')"/>
      <section v-if="modernIssues" class="modern070-issues" aria-label="离线检查结果"><div v-for="(issue,i) in issues" :key="i" class="issue"><XCircle v-if="issue.severity==='error'" class="error-text" :size="14"/><TriangleAlert v-else-if="issue.severity==='warning'" class="warning-text" :size="14"/><Info v-else :size="14"/><span>{{ issue.message }}</span></div></section>
      <section v-if="runtimeOpened&&lowerOpen&&lowerTab==='运行状态'" class="modern070-runtime"><header><strong>运行状态</strong><button class="icon-button" aria-label="关闭运行状态" @click="lowerOpen=false"><X :size="15"/></button></header><RuntimePanel :task="task" :blocked="runtimeBlocked" :source-text="source" @connected="runtimeConnected=$event"/></section>
    </div>
    <div v-else class="workspace">
      <aside v-if="!modern" :class="['palette',{open:paletteOpen}]">
        <div class="panel-heading library-switch"><button :class="{active:libraryView==='library'}" @click="libraryView='library'"><Grid2X2 :size="14"/>原语库</button><button :class="{active:libraryView==='outline'}" @click="libraryView='outline'"><Layers3 :size="14"/>任务节点</button></div>
        <template v-if="libraryView==='outline'">
          <div class="outline-caption">{{ stepCount }} 个节点 · 点击定位画布</div>
          <div class="primitive-list task-outline"><button v-for="(s,i) in task?.steps || []" :key="s.step_id" :class="{active:selected===s.step_id}" @click="selectIssue(s.step_id)"><span>{{ String(Number(i)+1).padStart(2,'0') }}</span><div><strong>{{ s.name||(s.foreach?'有界循环':title(s.action||'未知')) }}</strong><small>{{ s.step_id }}</small></div><ScanEye v-if="s.milestone" :size="13"/></button></div>
        </template>
        <template v-else>
        <div class="palette-search"><Search :size="15"/><input v-model="search" placeholder="搜索原语 / 能力" aria-label="搜索原语"/><kbd>/</kbd></div>
        <div class="category-tabs"><button v-for="name in tabs" :key="name" :class="{active:filter===name}" @click="filter=name">{{ name }}</button></div>
        <div class="library-caption">本地能力快照 <span>{{ shownSpecs.length }} 项</span></div>
        <div class="primitive-list">
          <div v-for="spec in shownSpecs" :key="spec.id" class="library-item" :data-category="category(spec.id)" :draggable="spec.declared&&!lock" @dragstart="startDrag($event,spec.id)" :title="spec.summary">
            <div class="library-item-icon"><ScanEye v-if="category(spec.id)==='校验'" :size="17"/><Radio v-else-if="category(spec.id)==='视觉'" :size="17"/><Workflow v-else-if="category(spec.id)==='编排'" :size="17"/><Zap v-else :size="17"/></div>
            <div class="library-item-info"><strong>{{ title(spec.id) }}</strong><small>{{ spec.id }}</small></div>
            <button class="icon-button library-source" :aria-label="'编辑源码 '+spec.id" title="编辑 Python 源码（页面草稿）" @pointerdown.stop @click.stop="openPrimitiveSource(spec.id,true)"><FileCode2 :size="14"/></button>
            <button class="library-add" :disabled="!!lock||!spec.declared" :aria-label="'添加 '+spec.id" @click="add(spec.id)"><Plus :size="14"/></button>
          </div>
          <div v-if="!shownSpecs.length" class="empty-search">没有匹配的原语</div>
        </div>
        </template>
        <div class="catalog-note"><ShieldCheck :size="16"/><div><strong>不执行原语的离线快照</strong><p>从本地源码提取字面量 spec。<br/>不代表 daemon 当前能力。</p></div></div>
      </aside>
      <main class="main-panel">
        <div class="task-toolbar">
          <button class="icon-button mobile-palette" @click="paletteOpen=!paletteOpen" aria-label="显示原语库"><Menu :size="18"/></button>
          <div class="task-name"><span class="tiny-label">TASK</span><select :value="taskIndex" @change="selectTask" aria-label="选择任务" :disabled="!parsed.tasks.length"><option v-for="(t,i) in parsed.tasks" :key="t.id" :value="i">{{ t.id }}</option></select></div>
          <div class="mode-badge"><span class="dot"/>{{ modern?'分层任务':task?.steps.some((s:Dict)=>s.foreach)?'实验性 foreach':resident?'常驻操作':'有限 DAG' }}</div>
          <div class="edit-actions"><button class="icon-button" :disabled="!history.length" @click="undo" title="撤销 Ctrl+Z" aria-label="撤销"><Undo2 :size="16"/></button><button class="icon-button" :disabled="!future.length" @click="redo" title="重做 Ctrl+Shift+Z" aria-label="重做"><Redo2 :size="16"/></button><span class="vertical-divider"/><button class="button validate" @click="validate"><ShieldCheck :size="15"/>离线检查</button><button class="button" @click="openRuntime" title="打开在线运行面板；不会自动执行任务"><Play :size="13"/>运行</button></div>
        </div>
        <div class="view-toolbar"><div class="view-tabs"><button :class="{active:view==='resources'}" @click="switchView('resources')"><Layers3 :size="14"/>{{ modern?'任务图':'资源' }}</button><button :class="{active:view==='execution'}" @click="switchView('execution')"><Workflow :size="14"/>执行</button><button :class="{active:view==='yaml'}" @click="switchView('yaml')"><Code2 :size="15"/>YAML</button></div><div class="graph-stats"><span>{{ stepCount }} 节点</span><i/> <span>{{ milestoneCount }} 校验</span><i/><span>{{ backgroundCount }} 常驻</span></div></div>
        <div v-if="importError" class="error-banner">{{ importError }}</div>
        <template v-if="view==='yaml'">
          <section class="yaml-workspace"><div class="yaml-editor-bar"><FileCode2 :size="15"/><span>{{ filename }}</span><span v-if="sourceDraft!==source" class="text-amber">有未应用修改</span><div class="spacer"/><button class="text-button" @click="sourceDraft=source">还原文本</button><button class="button small-button primary" @click="applyYaml" :disabled="sourceDraft===source">应用到画布</button></div>
            <p class="yaml-note"><Info :size="13"/>源文件是唯一事实来源。应用前解析；未支持的高级语法不自动丢弃。</p>
            <div class="yaml-code"><div class="line-numbers" aria-hidden="true"><span v-for="(_,i) in sourceLines" :key="i">{{ i+1 }}</span></div><textarea v-model="sourceDraft" aria-label="任务 YAML 源码" spellcheck="false" wrap="off"/></div>
          </section>
        </template>
        <GraphCanvas v-else-if="loaded && task" ref="canvas" :task="task" :view="view" :layout="layout" :selected="selected" :locked="lock" :revision="revision" @select="selected=$event" @edge="edge=$event" @connect="connect" @move="move" @add="add" @arrange="arrange" @view="switchView"/>
        <div v-else class="main-empty"><Blocks :size="35"/><h2>{{ loaded?'无法投影此文档':'正在载入工作台' }}</h2><p>{{ parsed.locked||'正在读取本地任务样例…' }}</p><button class="button" @click="switchView('yaml')">查看保留的源码</button></div>
        <section :class="['bottom-panel',{collapsed:!lowerOpen,'runtime-expanded':lowerOpen&&lowerTab==='运行状态'}]">
          <header><div class="bottom-tabs"><button v-for="tab in ['问题','修改记录','运行状态']" :key="tab" :class="{active:lowerTab===tab}" @click="lowerTab=tab;lowerOpen=true;if(tab==='运行状态')runtimeOpened=true">{{ tab }}<span v-if="tab==='问题'" :class="['issue-count',errors.length?'has-errors':'']">{{ errors.length+warnings.length }}</span></button></div><button class="icon-button" :aria-label="lowerOpen?'折叠底部面板':'展开底部面板'" @click="lowerOpen=!lowerOpen"><PanelBottomClose v-if="lowerOpen" :size="16"/><PanelBottomOpen v-else :size="16"/></button></header>
          <div v-show="lowerOpen" class="bottom-content">
            <template v-if="lowerTab==='问题'"><button v-for="(issue,i) in issues" :key="i" class="issue" @click="selectIssue(issue.step)"><XCircle v-if="issue.severity==='error'" class="error-text" :size="14"/><TriangleAlert v-else-if="issue.severity==='warning'" class="warning-text" :size="14"/><Info v-else :size="14"/><code v-if="issue.step">{{ issue.step }}</code><span>{{ issue.message }}</span><small v-if="issue.field">{{ issue.field }}</small></button></template>
            <template v-else-if="lowerTab==='修改记录'"><div v-for="(entry,i) in activity" :key="i" class="history-entry"><time>{{ entry.at }}</time><span>{{ entry.text }}</span></div></template>
            <RuntimePanel v-if="runtimeOpened" v-show="lowerTab==='运行状态'" :monitoring-hidden="!lowerOpen || lowerTab!=='运行状态'" :task="task" :blocked="runtimeBlocked" :source-text="source" @connected="runtimeConnected=$event"/>
          </div>
        </section>
      </main>
      <Inspector v-if="!modern" :step="currentStep" :edge="edge" :task="task" :locked="lock" :text="source" @field="field" @remove="remove" @rename="rename" @duplicate="duplicate" @delete="removeNode" @disconnect="disconnectEdge" @source="openPrimitiveSource($event,false)" @dependencies="switchView('execution'); nextTick(()=>selected && canvas?.focus(selected))" @error="notify($event,true)"/>
    </div>
    <footer class="statusbar"><span><span class="dot teal"/>{{ runtimeConnected?'运行时已连接 · 显式提交':'本地编辑 · 运行时未连接' }}</span><span class="status-path" :title="origin">{{ origin }}</span><div class="spacer"/><span v-if="layoutWarning" class="warning-text">{{ layoutWarning }}</span><span v-if="pythonDrafts.size" class="warning-text">{{ pythonDrafts.size }} 份 Python 草稿 · 未写入项目</span><span>YAML · UTF-8</span><span>草稿 r{{ revision }}</span><span>Vue 3 / Studio {{ studioVersion }}</span></footer>
    <PrimitiveSource v-if="sourceAction" :key="sourceAction" :action="sourceAction" :editable="sourceEditable" :draft="currentPythonDraft" @change="changePythonSource" @close="sourceAction=null"/>
    <Transition name="toast"><div v-if="toast" :class="['toast',{'is-error':toastError}]" role="status"><TriangleAlert v-if="toastError" :size="17"/><CheckCircle2 v-else :size="17"/><span>{{ toast }}</span><button @click="toast=''" aria-label="关闭提示"><X :size="15"/></button></div></Transition>
    <div v-if="help" class="modal-backdrop" @click.self="help=false"><section role="dialog" aria-modal="true" aria-label="工作台帮助" class="help-dialog"><button class="modal-close icon-button" @click="help=false" aria-label="关闭帮助"><X :size="19"/></button><div class="help-emblem"><Blocks :size="30"/></div><p class="eyebrow">R2R BLUEPRINT STUDIO</p><h2>R2R {{ studioVersion }}<br/>分层组织复杂任务。</h2><p>服务、仲裁、数据源与子流程可以分层编辑，普通步骤和服务调用共用原语。导出 YAML 与布局后，由部署环境校验并运行。</p><ul><li>0.7.0 总览展示意图子流程，双击进入内部 step 图。</li><li>服务和数据源放在组件栏，在属性中选择输入来源。</li><li>支持澄清循环、意图切换、恢复策略与组合服务。</li><li>拖动端口连数据线；执行视图连有限步骤依赖。</li><li>常驻操作是只读投影，在 coordinator 参数中明确编辑顺序。</li><li>foreach / 高级语法保留原文，只读显示或源码编辑。</li><li>不支持的失败分支、自动恢复、局部取消不会伪造。</li><li>没有持久化草稿或自动保存，关闭前请导出。</li></ul><div class="shortcut-list"><span><kbd>Ctrl S</kbd>导出 YAML</span><span><kbd>Ctrl Z</kbd>撤销</span><span><kbd>Shift Ctrl Z</kbd>重做</span></div><button class="button primary" @click="help=false">开始编排</button></section></div>
  </div>
</template>
