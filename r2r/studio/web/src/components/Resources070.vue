<script setup lang="ts">
import { computed } from 'vue'
import { ArrowUpRight, Plus, Settings2 } from 'lucide-vue-next'
import { identityLabel } from '../domain/identity'
import { pathKey, type Path } from '../domain/task070'
import type { Resource070 } from '../domain/workspace070'
const props=defineProps<{kind:'service'|'source';resources:Resource070[];selection:Path}>()
const emit=defineEmits<{inspect:[path:Path];open:[path:Path];locate:[path:Path];create:[kind:string]}>()
const items=computed(()=>props.resources.filter(r=>r.kind===props.kind))
const delivery:Record<string,string>={event:'逐条事件',latest:'读取最新值',snapshot:'按需快照'}
</script>
<template>
 <section class="resources070" :aria-label="kind==='service'?'常驻服务目录':'数据通道目录'">
  <header><div><h2>{{ kind==='service'?'常驻服务':'数据通道' }}</h2><p>{{ kind==='service'?'这里定义可复用的后台能力；流程中的服务调用才是步骤。':'这里管理数据类型、生产者和使用位置；数据通道不参与执行排序。' }}</p></div><div class="inline070"><button class="button primary" :aria-label="kind==='service'?'新增服务':'新增数据源'" @click="emit('create',kind==='service'?'service':'source')"><Plus :size="14"/>{{ kind==='service'?'新建服务':'新建数据通道' }}</button><button v-if="kind==='service'" class="button secondary" aria-label="新增组合服务" @click="emit('create','composite')">新建组合服务</button></div></header>
  <p class="resource-guide070">{{ kind==='service'?'构建顺序：选择原语或组织内部步骤 → 配置输入与返回值 → 在流程中添加服务调用。':'构建顺序：定义数据类型与消费方式 → 指定外部输入或结果发布服务 → 为仲裁、步骤选择输入。' }}</p>
  <div v-if="!items.length" class="resource-empty070">{{ kind==='service'?'尚未定义服务。普通步骤可直接使用原语，无需先创建服务。':'尚未定义数据通道。步骤间直接传递结果时无需创建数据通道。' }}</div>
  <article v-for="item in items" :key="pathKey(item.path)" :class="{chosen:pathKey(selection)===pathKey(item.path)}" :data-resource-id="item.id">
   <header><div><h3>{{ identityLabel(item.value.name,item.id) }}</h3><small>定义于 {{ item.owner.label }}</small></div><button class="text-button" :aria-label="'配置'+(kind==='service'?'服务 ':'数据源 ')+item.id" @click="emit('inspect',item.path)"><Settings2 :size="14"/>配置</button><button v-if="kind==='service'" class="button secondary" :aria-label="'展开服务 '+item.id" @click="emit('open',item.path)">展开内部 <ArrowUpRight :size="14"/></button></header>
   <template v-if="kind==='service'"><p>{{ item.value.primitive||'组合服务 · '+item.value.steps.length+' 个内部步骤' }}</p><dl><dt>启动方式</dt><dd>{{ item.trigger?'由数据通道 '+item.trigger+' 触发':item.value.on_event?'待指定触发源':'由调用步骤发起请求' }}</dd><dt>返回通道</dt><dd>{{ Object.keys(item.value.result||{}).join('、')||(item.value.primitive?'由原语声明':'尚未配置') }}</dd></dl></template>
   <template v-else><dl><dt>数据类型</dt><dd>{{ item.value.type||'未指定' }}</dd><dt>消费方式</dt><dd>{{ delivery[item.value.delivery||'event']||item.value.kind }}</dd><dt>数据来自</dt><dd><button v-if="item.producer" class="text-button" @click="emit('open',item.producer.path)">服务返回结果 · {{ item.producer.label }} <ArrowUpRight :size="12"/></button><span v-else>{{ item.value.producer?.service?'未找到服务 '+item.value.producer.service:'外部输入'+(item.value.binding?' · '+item.value.binding:'') }}</span></dd><dt>数据字段</dt><dd>{{ Object.keys(item.value.schema?.properties||{}).join('、')||'未声明字段' }}</dd></dl></template>
   <div class="resource-uses070"><strong>{{ kind==='service'?'调用 / 发布位置':'消费位置' }}</strong><span v-if="!item.uses.length">{{ kind==='service'?'尚未被引用，可独立封装':'尚未绑定消费者，请配置使用位置' }}</span><button v-for="use in item.uses" :key="pathKey(use.path)+use.role" class="text-button" @click="emit('locate',use.path)">{{ use.role }} · {{ use.label }} <ArrowUpRight :size="12"/></button></div>
  </article>
 </section>
</template>
