<script setup lang="ts">
import { computed } from 'vue'
import { ArrowRight, Plus, Settings2 } from 'lucide-vue-next'
import { identityLabel } from '../domain/identity'
import BindingMap070 from './BindingMap070.vue'
import { arbitrationRoutes070, bindingLabel070 } from '../domain/workspace070'
import { arbitrationSources070, intentNames070, sourcesFor, type Path, type Scope } from '../domain/task070'
import type { Dict } from '../domain/types'
const props=defineProps<{task:Dict;scope:Scope;options:string[]}>()
const emit=defineEmits<{inspect:[path:Path];open:[path:Path];patch:[path:Path,value:unknown];create:[];error:[message:string]}>()
const sources=computed(()=>sourcesFor(props.task,props.scope))
const subscriptions=computed(()=>arbitrationSources070(props.task,props.scope))
const routes=computed(()=>arbitrationRoutes070(props.task,props.scope))
function trigger(id:string){const current:string[]=subscriptions.value;emit('patch',[...props.scope.path,'event_sources'],current.includes(id)?current.filter(s=>s!==id):[...current,id])}
</script>
<template>
 <section class="arbitration-contract070" aria-label="仲裁配置说明">
  <div class="arb070-intro"><p>收到事件后，运行时提供任务状态和能力契约，仲裁器选择对应的业务子流程。</p></div>
  <section><header><h3>触发输入</h3><span>哪些新事件需要重新判断</span></header><div class="arb070-triggers"><label v-for="(source,id) in sources" :key="id"><input type="checkbox" :checked="subscriptions.includes(String(id))" @change="trigger(String(id))"/><strong>{{ identityLabel(source.name,String(id)) }}</strong><span>{{ source.type }}</span></label><p v-if="!Object.keys(sources).length">尚无数据通道。请在“数据”视图创建输入，再选择触发事件。</p></div><p class="hint070">订阅列表决定何时触发；读取相机快照等补充数据，不等于订阅它的更新。</p></section>
  <section><header><h3>判断器</h3><button class="text-button" @click="emit('inspect',scope.path)"><Settings2 :size="14"/>配置判断器与超时</button></header><p>{{ scope.value.primitive||scope.value.service||(scope.value.model?'R2R.Core.ConversationalArbiter':'尚未绑定判断器') }}</p><p class="hint070">原语实现 arbitrate(event, context)。规则、LLM 和 VLM 使用同一接口，模型是原语的 params.model 初始化参数。</p><p class="hint070">事件和任务上下文由运行时直接提供，无需重复映射。</p><details v-if="scope.value.inputs!==undefined||scope.value.steps!==undefined" class="arb070-bindings"><summary>兼容准备输入 · {{ Object.keys(scope.value.inputs||{}).length }} 个命名字段</summary><p v-for="(value,name) in scope.value.inputs" :key="name"><strong>{{ name }}</strong> ← {{ bindingLabel070(value) }}</p><BindingMap070 label="判断输入" :value="scope.value.inputs" :options="options" @change="emit('patch',[...scope.path,'inputs'],$event)" @error="emit('error',$event)"/></details></section>
  <section><header><h3>意图去向</h3><button class="text-button" @click="emit('create')"><Plus :size="14"/>添加处理流程</button></header><p class="hint070">输出意图名称与这里的绑定一致。切换与恢复由运行时执行，无需额外绘制插入节点。</p><div class="arb070-route-head"><span>输出意图</span><span>处理流程</span><span>切换策略</span></div><div v-for="route in routes" :key="route.label" class="arb070-route"><strong>{{ intentNames070(route.step).join(' / ') }}</strong><button class="text-button" @click="emit('open',route.path)">{{ route.label }} <ArrowRight :size="13"/></button><button class="text-button" @click="emit('inspect',route.path)">{{ route.step.transition?.mode==='replace'?'替换当前流程':route.step.transition?.mode==='enqueue'?'排队执行':'插入，保留原流程' }} · {{ route.step.transition?.after_success==='wait'?'完成后等新意图':'完成后尝试恢复' }}</button></div><p v-if="!routes.length">尚无处理流程。可先添加空流程，再逐步完善内部步骤。</p></section>
 </section>
</template>
