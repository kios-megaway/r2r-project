<script setup lang="ts">
import { computed, inject, nextTick, onBeforeUnmount, onMounted, ref, useId } from 'vue'
import { Check, ChevronDown, ChevronRight, Search } from 'lucide-vue-next'
import type { ComputedRef } from 'vue'
import { pickerDisplay070, pickerLabelsKey070, filterPickerTree070, pickerAncestors070, pickerRows070, pickerTree070, type PickerNode070 } from '../domain/picker070'
const props=withDefaults(defineProps<{modelValue:string;options:string[];label?:string;labels?:Record<string,string>;kind?:'reference'|'identifier';allowManual?:boolean;manualLabel?:string;emptyMessage?:string}>(),{label:'引用路径',kind:'reference',allowManual:true})
const emit=defineEmits<{'update:modelValue':[value:string]}>()
const uid='reference-tree-'+useId(),open=ref(false),manual=ref(false),query=ref(''),expanded=ref(new Set<string>()),active=ref('')
const root=ref<HTMLElement>(),trigger=ref<HTMLButtonElement>(),popup=ref<HTMLElement>(),search=ref<HTMLInputElement>(),treeElement=ref<HTMLElement>()
const position=ref<Record<string,string>>({})
const providedLabels=inject<ComputedRef<Record<string,string>>|undefined>(pickerLabelsKey070,undefined)
const labels=computed(()=>props.labels||providedLabels?.value)
const tree=computed(()=>pickerTree070(props.options,props.kind,labels.value))
const display=computed(()=>pickerDisplay070(props.modelValue,props.kind,labels.value))
const rows=computed(()=>pickerRows070(filterPickerTree070(tree.value,query.value),expanded.value,!!query.value.trim()))
const activeIndex=computed(()=>rows.value.findIndex(row=>row.node.id===active.value))
function rowId(index:number){return uid+'-item-'+index}
function place(){
 if(!trigger.value)return
 const rect=trigger.value.getBoundingClientRect(),below=window.innerHeight-rect.bottom-10,above=rect.top-10
 const height=Math.min(370,Math.max(below,above)),width=Math.min(Math.max(rect.width,280),window.innerWidth-16)
 position.value={position:'fixed',left:Math.max(8,Math.min(rect.left,window.innerWidth-width-8))+'px',width:width+'px',maxHeight:height+'px',...(below>=Math.min(300,above)?{top:rect.bottom+4+'px'}:{bottom:window.innerHeight-rect.top+4+'px'})}
}
async function show(){
 if(open.value){close();return}
 query.value='';expanded.value=new Set(pickerAncestors070(tree.value,props.modelValue));active.value=pickerAncestors070(tree.value,props.modelValue).at(-1)||rows.value[0]?.node.id||''
 open.value=true;place();await nextTick();search.value?.focus();scrollActive()
}
function close(restore=false){open.value=false;if(restore)nextTick(()=>trigger.value?.focus())}
function choose(node:PickerNode070){if(!node.value){toggle(node);return}emit('update:modelValue',node.value);close(true)}
function toggle(node:PickerNode070){if(!node.children.length)return;const copy=new Set(expanded.value);if(copy.has(node.id))copy.delete(node.id);else copy.add(node.id);expanded.value=copy;active.value=node.id}
function scrollActive(){nextTick(()=>document.getElementById(rowId(activeIndex.value))?.scrollIntoView({block:'nearest'}))}
function move(index:number){active.value=rows.value[Math.max(0,Math.min(rows.value.length-1,index))]?.node.id||'';scrollActive()}
function searchChanged(){active.value=rows.value[0]?.node.id||''}
function keys(event:KeyboardEvent){
 const index=activeIndex.value,row=rows.value[index]
 if(event.key==='Escape'){event.preventDefault();event.stopPropagation();close(true);return}
 if(event.key==='Tab'){close();return}
 if(event.target===search.value&&!['ArrowDown','ArrowUp','Enter'].includes(event.key))return
 if(['ArrowDown','ArrowUp','Home','End','ArrowLeft','ArrowRight','Enter',' '].includes(event.key))event.preventDefault();else return
 if(event.target===search.value){treeElement.value?.focus();if(event.key==='ArrowDown'){move(index<0?0:index);return}}
 if(event.key==='ArrowDown')move(index+1)
 else if(event.key==='ArrowUp')move(index-1)
 else if(event.key==='Home')move(0)
 else if(event.key==='End')move(rows.value.length-1)
 else if(row){
  if(event.key==='Enter')choose(row.node)
  else if(event.key===' ')row.node.children.length?toggle(row.node):choose(row.node)
  else if(event.key==='ArrowRight'){if(row.node.children.length&&!expanded.value.has(row.node.id)){expanded.value=new Set([...expanded.value,row.node.id])}else if(row.node.children.length)move(index+1)}
  else if(event.key==='ArrowLeft'){if(expanded.value.has(row.node.id)&&!query.value){const copy=new Set(expanded.value);copy.delete(row.node.id);expanded.value=copy}else for(let i=index-1;i>=0;i--)if(rows.value[i]!.depth<row.depth){move(i);break}}
 }
}
function outside(event:PointerEvent){const node=event.target as Node;if(open.value&&!root.value?.contains(node)&&!popup.value?.contains(node))close()}
function scrolling(event:Event){if(open.value&&!popup.value?.contains(event.target as Node))place()}
onMounted(()=>{document.addEventListener('pointerdown',outside);window.addEventListener('resize',place);document.addEventListener('scroll',scrolling,true)})
onBeforeUnmount(()=>{document.removeEventListener('pointerdown',outside);window.removeEventListener('resize',place);document.removeEventListener('scroll',scrolling,true)})
</script>
<template>
 <div ref="root" class="reference-picker070" role="group" :aria-label="label+'选择'">
  <button ref="trigger" type="button" role="combobox" :aria-label="label" :aria-controls="uid" aria-haspopup="tree" :aria-expanded="open" class="reference-tree070-trigger" :title="modelValue" @click="show" @keydown.down.prevent="!open&&show()" @keydown.up.prevent="!open&&show()"><span :class="{'reference-tree070-placeholder':!modelValue}">{{ display||'选择'+(kind==='reference'?'来源字段':'标识') }}</span><ChevronDown :size="14"/></button>
  <button v-if="allowManual" type="button" class="text-button" @click="manual=!manual">{{ manual?'收起手动输入':manualLabel||(kind==='reference'?'手动输入路径':'手动输入 ID') }}</button>
  <input v-if="allowManual&&manual" :value="modelValue" :aria-label="label+'手动输入'" :placeholder="kind==='reference'?'例如 steps.capture.result.image':'输入标识'" @input="emit('update:modelValue',($event.target as HTMLInputElement).value)"/>
  <Teleport to="body"><div v-if="open" ref="popup" class="reference-tree070-popup" :style="position" @keydown="keys">
   <label class="reference-tree070-search"><Search :size="14"/><input ref="search" v-model="query" :aria-label="label+'搜索'" placeholder="搜索步骤、字段或完整路径" @input="searchChanged"/></label>
   <div :id="uid" ref="treeElement" role="tree" :aria-label="label+'选项'" tabindex="0" :aria-activedescendant="activeIndex>=0?rowId(activeIndex):undefined" class="reference-tree070-list">
    <div v-for="(row,index) in rows" :id="rowId(index)" :key="row.node.id" role="treeitem" :aria-label="row.node.value||row.node.label" :aria-level="row.depth" :aria-selected="!!row.node.value&&row.node.value===modelValue" :aria-expanded="row.node.children.length?(!!query||expanded.has(row.node.id)):undefined" :data-value="row.node.value" :class="['reference-tree070-item',{active:active===row.node.id,selected:!!row.node.value&&row.node.value===modelValue}]" :style="{paddingLeft:(8+(row.depth-1)*16)+'px'}" @click="active=row.node.id;choose(row.node)" @mousemove="active=row.node.id">
     <button v-if="row.node.children.length" type="button" tabindex="-1" class="reference-tree070-toggle" :aria-label="(expanded.has(row.node.id)?'收起 ':'展开 ')+row.node.label" @click.stop="toggle(row.node);treeElement?.focus()"><ChevronDown v-if="query||expanded.has(row.node.id)" :size="14"/><ChevronRight v-else :size="14"/></button><span v-else class="reference-tree070-spacer"/>
     <span class="reference-tree070-label" :title="row.node.value||row.node.label">{{ row.node.label }}</span><Check v-if="!!row.node.value&&row.node.value===modelValue" :size="13"/><small v-else-if="row.node.value&&row.node.children.length">整体</small>
    </div><p v-if="!rows.length" class="reference-tree070-empty">{{ emptyMessage||(query?(allowManual?'没有匹配项，可修改搜索或展开手动输入。':'没有匹配项，请修改搜索。'):(allowManual?'当前没有可选项，可展开手动输入。':'当前没有可选项，请先定义对应接口。')) }}</p>
   </div>
  </div></Teleport>
 </div>
</template>
