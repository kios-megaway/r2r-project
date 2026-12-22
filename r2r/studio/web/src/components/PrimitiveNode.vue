<script setup lang="ts">
import { Handle, Position } from '@vue-flow/core'
import { Camera, Route, Workflow, ScanEye, Box, Repeat2, Radio, Link2 } from 'lucide-vue-next'
import type { Dict, Port } from '../domain/types'
const props=defineProps<{ id: string; data: Dict }>()
const icons: Record<string,any>={视觉:Camera,动作:Route,编排:Workflow,校验:ScanEye,工具:Box}
const portKind=(p:Port)=>p.method==='rpc'?'blob':p.name==='goal'||p.name==='requests'?'goal':'stream'
</script>
<template>
  <article :class="['blueprint-node', { chosen: data.selected, 'wire-dimmed':data.wireDimmed, 'has-milestone': data.step.milestone?.enabled !== false && data.step.milestone }]"
    :data-node-id="id" :data-category="data.category">
    <header class="node-title">
      <component :is="data.step.foreach ? Repeat2 : icons[data.category]" :size="16"/>
      <strong>{{ data.title }}</strong><span class="node-number">{{ String(data.index).padStart(2,'0') }}</span>
    </header>
    <div class="node-meta"><span class="node-id" :title="id">{{ id }}</span><span v-if="data.step.background || data.autoResident" class="badge badge-amber"><Radio :size="10"/> 常驻</span><span v-else class="badge">有限</span></div>
    <div class="node-action" :title="data.step.action">{{ data.step.action || 'foreach · 实验性组' }}</div>
    <div v-if="data.step.foreach" class="group-preview"><Repeat2 :size="19"/><span>{{ data.step.foreach.steps?.length || 0 }} 个模板步骤<br/><small>from: {{ data.step.foreach.from }} · 只读</small></span></div>
    <template v-else-if="data.view === 'resources'">
      <div class="port-grid">
        <div class="port-column">
          <div v-for="port in data.inputs" :key="port.name" class="port-row input-port" :class="portKind(port)">
            <Handle :id="'in:'+port.name" type="target" :position="Position.Left" :connectable="!data.locked" :title="'输入 '+port.name"/>
            <span :title="port.name">{{ port.name }}</span><small>{{ port.method==='rpc'?'RPC':port.type || '?' }}</small>
          </div>
        </div>
        <div class="port-column output-column">
          <div v-for="port in data.outputs" :key="port.name" class="port-row output-port" :class="portKind(port)">
            <small>{{ port.method==='rpc'?'RPC':port.type || '?' }}</small><span :title="port.name">{{ port.name }}</span>
            <Handle :id="'out:'+port.name" type="source" :position="Position.Right" :connectable="!data.locked" :title="'输出 '+port.name"/>
          </div>
        </div>
      </div>
      <div v-if="!data.inputs.length && !data.outputs.length" class="no-ports">无声明的数据端口</div>
      <section v-if="data.step.milestone && data.step.milestone.enabled !== false" class="node-milestone">
        <div class="milestone-title"><ScanEye :size="14"/> Milestone <span>{{ data.step.milestone.criteria?.length || 0 }} 条判据</span></div>
        <div class="port-row milestone-port"><Handle id="milestone:image" type="target" :position="Position.Left" :connectable="!data.locked"/><span>image</span><small :title="data.step.milestone.inputs?.image">{{ data.step.milestone.inputs?.image || '未连接' }}</small></div>
        <div class="port-row milestone-port"><Handle id="milestone:goal" type="target" :position="Position.Left" :connectable="!data.locked"/><span>goal</span><small>{{ data.step.milestone.context_inputs?.goal || '可选上下文' }}</small></div>
      </section>
    </template>
    <template v-else>
      <div v-if="data.operationView" class="exec-row">
        <Handle id="op:in" type="target" :position="Position.Left" :connectable="false"/><span>操作请求</span><span>关联结果</span><Handle id="op:out" type="source" :position="Position.Right" :connectable="false"/>
      </div>
      <div v-else class="exec-row">
        <Handle id="exec:in" type="target" :position="Position.Left" :connectable="!data.locked"/><span>{{ data.joinMode ? data.joinMode+' 汇合' : '启动条件' }}</span><span>{{ data.step.background?'已启动':data.step.milestone?.enabled!==false&&data.step.milestone?'校验后完成':'成功' }}</span><Handle id="exec:out" type="source" :position="Position.Right" :connectable="!data.locked"/>
      </div>
      <div v-if="data.step.milestone && data.step.milestone.enabled !== false" class="exec-note"><ScanEye :size="14"/> 附加 Milestone · 未执行</div>
      <div v-else-if="data.step.action==='R2R.VLM.ResidentMilestone'" class="exec-note"><ScanEye :size="14"/> 只在 PASS 时放行</div>
      <div v-else class="exec-note"><Link2 :size="13"/> {{ data.operationView?'操作序列投影 · 不改启动依赖':'启动依赖与数据连接分别设置' }}</div>
    </template>
    <footer><span :class="['dot',data.spec?.simulation?'amber':'neutral']"/>{{ data.spec?.simulation?'模拟能力':'未连接运行时' }}<span class="footer-label">{{ data.spec?.declared?'离线 spec':'接口未解析' }}</span></footer>
  </article>
</template>
