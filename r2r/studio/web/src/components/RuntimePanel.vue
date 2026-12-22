<script setup lang="ts">
import { computed, onBeforeUnmount, reactive, ref, watch } from 'vue'
import { Play, PlugZap, RefreshCw, Send, ScanEye, X } from 'lucide-vue-next'
import { RuntimeClient, RuntimeController, goalPayload, loadBookmark } from '../domain/runtime'
import CandidatePanel from './CandidatePanel.vue'
import ResourceMonitorPanel from './ResourceMonitorPanel.vue'
import ChannelCapturePanel from './ChannelCapturePanel.vue'
import type { Dict } from '../domain/types'

const props = defineProps<{ task?: Dict; blocked: string; sourceText: string; monitoringHidden?: boolean }>()
const emit = defineEmits<{ connected: [value: boolean] }>()
const STORAGE = 'r2r-studio-runtime-identities-v1'
let saved: string | null = null
try { saved = localStorage.getItem(STORAGE) } catch { /* storage may be disabled */ }
const storageError = ref('')
const candidatesOpen = ref(false)
const resourcesOpen = ref(false)
const captureOpen = ref(false)
const client = new RuntimeClient()
const runtime = reactive(new RuntimeController(client, data => {
  try { localStorage.setItem(STORAGE, JSON.stringify(data)); storageError.value = '' }
  catch { storageError.value = '身份保存失败，已阻止执行。请允许本站本地存储后再试'; throw new Error(storageError.value) }
}, loadBookmark(saved)))
const token = ref(''), sessionInput = ref(runtime.session), payload = ref('target: bottle')
const evidence = ref<Dict | null>(null), imageUrl = ref(''), evidenceBusy = ref(false)
const episodes = computed(() => runtime.report?.episodes || [])
const currentReceipts = computed(() => runtime.receipts.filter(r => r.session_id === runtime.session && !episodes.value.some((ep: Dict) => ep.identity.request_id === r.request_id)).slice().reverse())
const status = computed(() => !runtime.connected ? '未连接' : !runtime.session ? '待启动 / 关联' : (runtime.state?.busy ? 'BUSY' : runtime.state?.state) || 'UNKNOWN')
const labels: Record<string, string> = { COMPLETED: '成功', FAILED: '失败', CANCELLED: '已取消', UNKNOWN: '结果待确认', RUNNING: '执行中', REJECTED: '未接纳' }
watch(() => runtime.connected, v => emit('connected', v))
watch(() => runtime.session, v => { sessionInput.value = v; closeEvidence() })
async function connect() { client.token = token.value; await runtime.connect(); if (runtime.connected) { token.value = ''; await runtime.refresh() } }
function disconnect() { runtime.disconnect(); client.token = ''; token.value = ''; closeEvidence() }
async function start() {
  if (props.blocked || !props.task || !window.confirm(`启动任务 ${props.task.id}？这会在已连接运行时加载资源。Python 页面草稿不会部署。`)) return
  await runtime.start(props.task, props.sourceText); await runtime.refresh()
}
function attach() { try { runtime.attach(sessionInput.value.trim()); void runtime.refresh() } catch (e) { runtime.error = (e as Error).message } }
function detach() { if (!window.confirm('解除页面关联不会停止任务或机器人，确认继续？')) return; try { runtime.detach() } catch(e) { runtime.error = (e as Error).message } }
async function submit() {
  try {
    const value = goalPayload(payload.value)
    if (!window.confirm('确认提交这次需求？它可能触发真实机器人动作。失败或超时不会自动重试。')) return
    await runtime.submit(value)
  } catch (e) { runtime.error = (e as Error).message }
}
function closeEvidence() { evidence.value = null; if (imageUrl.value) URL.revokeObjectURL(imageUrl.value); imageUrl.value = '' }
async function showEvidence(ep: Dict, check: Dict) {
  if (evidenceBusy.value) return
  const sid = runtime.session
  evidenceBusy.value = true; runtime.error = ''; closeEvidence()
  try {
    const data = await client.call('evidence', { session_id: sid, request_id: ep.identity.request_id, evaluation_id: check.evaluation_id })
    if (runtime.session !== sid || !runtime.connected) return
    if (!['image/png', 'image/jpeg'].includes(data.mime_type) || data.evaluation_id !== check.evaluation_id) throw new Error('证据身份或格式不匹配')
    const raw = Uint8Array.from(atob(data.image_base64), c => c.charCodeAt(0))
    imageUrl.value = URL.createObjectURL(new Blob([raw], { type: data.mime_type }))
    evidence.value = data
  } catch (e) { runtime.error = (e as Error).message }
  finally { evidenceBusy.value = false }
}
const poll = setInterval(() => { if (runtime.connected && runtime.session && !document.hidden) void runtime.refresh() }, 1500)
onBeforeUnmount(() => { clearInterval(poll); disconnect() })
</script>

<template>
  <section class="runtime-panel" aria-label="在线运行面板">
    <div class="runtime-toolbar">
      <span :class="['runtime-state', { online: runtime.connected }]">{{ status }}</span>
      <template v-if="!runtime.connected">
        <input v-model="token" type="password" autocomplete="off" placeholder="Studio 访问令牌" aria-label="Studio 访问令牌" @keyup.enter="connect" />
        <button class="button" :disabled="runtime.busy || !token" @click="connect"><PlugZap :size="14"/>连接运行时</button>
        <small>需从 Studio Bridge 地址打开；daemon 密钥留在服务端</small>
      </template>
      <template v-else>
        <button class="button" :disabled="runtime.busy" @click="disconnect">断开连接</button>
        <button class="button" :aria-expanded="captureOpen" @click="captureOpen = !captureOpen">通道抓包</button>
        <button class="button" :aria-expanded="resourcesOpen" @click="resourcesOpen = !resourcesOpen">资源监控</button>
        <button class="button" :disabled="runtime.busy" @click="candidatesOpen = true">改进候选</button>
        <span class="runtime-hint">断开页面不会停止机器人</span>
        <button class="button primary" :disabled="!!blocked || !task || runtime.busy || !!runtime.session || !!runtime.context" @click="start"><Play :size="14"/>启动当前任务</button>
      </template>
    </div>
    <div v-if="blocked && runtime.connected" class="runtime-note">{{ blocked }}</div>
    <div v-if="runtime.error || storageError" class="runtime-error" role="alert">{{ runtime.error || storageError }}</div>
    <div v-if="runtime.validation && !runtime.validation.valid" class="runtime-error"><strong>运行时校验未通过，未启动</strong><div v-for="(issue,i) in runtime.validation.issues" :key="i">{{ issue.message || issue.code }}</div></div>
    <div v-if="runtime.context" class="runtime-note">启动结果待确认 · <code>{{ runtime.context }}</code><button class="button" :disabled="!runtime.connected || runtime.busy" @click="runtime.resolveStart">查询启动结果</button></div>
    <div class="runtime-session-row">
      <input v-model="sessionInput" placeholder="已有 session_id" aria-label="已有会话 ID" />
      <button class="button" :disabled="!runtime.connected || runtime.busy" @click="attach">关联会话</button>
      <button v-if="runtime.session" class="button" :disabled="runtime.busy || runtime.pending" @click="detach">解除关联</button>
      <code v-if="runtime.session" class="runtime-session-id">{{ runtime.session }}</code>
      <button class="button" :disabled="!runtime.connected || !runtime.session || runtime.busy" @click="runtime.refresh"><RefreshCw :size="13"/>查询状态</button>
      <button class="button" :disabled="!runtime.connected || !runtime.session || runtime.busy" @click="runtime.review"><ScanEye :size="13"/>刷新请求记录</button>
    </div>
    <p v-if="runtime.session" class="runtime-hint" style="margin-bottom:10px">此会话与当前画布独立；修改 YAML 不会热更新运行中的任务</p>
    <div v-if="runtime.session" class="runtime-columns">
      <div class="runtime-goal">
        <label for="runtime-payload">本次需求 <small>YAML / JSON 对象</small></label>
        <textarea id="runtime-payload" v-model="payload" spellcheck="false" :disabled="runtime.busy" />
        <div class="runtime-goal-footer"><span>{{ runtime.pending ? '仍有请求结果待确认，请先查询' : '只有资源 READY 且空闲时才能提交' }}</span><button class="button primary" :disabled="!runtime.canSubmit" @click="submit"><Send :size="13"/>提交需求</button></div>
      </div>
      <div class="runtime-results">
        <div class="runtime-version">{{ runtime.report?.summary?.task_name || '已关联运行会话' }}<code v-if="runtime.report?.summary?.flow_ref" :title="runtime.report.summary.flow_ref.revision">{{ runtime.report.summary.flow_ref.id }} · {{ runtime.report.summary.flow_ref.revision.slice(0,12) }}</code><span v-else>版本信息待查询 / 未版本化</span></div>
        <div v-for="receipt in currentReceipts" :key="receipt.request_id" class="runtime-receipt"><code>{{ receipt.request_id }}</code><span :class="['runtime-result',receipt.status.toLowerCase()]">{{ labels[receipt.status] || receipt.status }}</span></div>
        <div v-for="ep in episodes" :key="ep.episode_id" class="runtime-episode">
          <header><code>{{ ep.identity.request_id }}</code><span :class="['runtime-result', ep.execution.status.toLowerCase()]">{{ labels[ep.execution.status] || ep.execution.status }}</span></header>
          <div class="runtime-checks"><span v-for="(op,i) in ep.operations" :key="i">{{ op.logical_step_id }} · {{ op.phase }} · {{ op.status }}</span></div>
          <div v-for="(check,i) in ep.verification.checks" :key="i" class="runtime-check"><span>Milestone · {{ check.logical_step_id }} · {{ check.verdict }}</span><button class="button" :disabled="check.evidence !== 'available' || evidenceBusy || !runtime.connected" @click="showEvidence(ep,check)">查看证据</button><small v-if="check.evidence !== 'available'">{{ check.evidence }}</small></div>
        </div>
        <p v-if="!episodes.length && !currentReceipts.length" class="runtime-empty">暂无请求记录；已运行会话可刷新历史，页面不会代替运行时推断结果</p>
      </div>
    </div>
    <ChannelCapturePanel v-if="captureOpen" :client="client" :connected="runtime.connected" :session="runtime.session" @close="captureOpen = false"/>
    <ResourceMonitorPanel v-if="resourcesOpen" :client="client" :connected="runtime.connected && !monitoringHidden" @close="resourcesOpen = false"/>
    <CandidatePanel v-if="candidatesOpen" :client="client" :connected="runtime.connected" :source-text="sourceText" :session="runtime.session" :episodes="episodes" :blocked="blocked" @close="candidatesOpen = false"/>
    <div v-if="evidence" class="runtime-evidence" role="dialog" aria-label="Milestone 证据"><header><strong>Milestone · {{ evidence.verdict }}</strong><button class="icon-button" aria-label="关闭证据" @click="closeEvidence"><X :size="16"/></button></header><img :src="imageUrl" alt="本次 Milestone 校验的相机图像"/><div><code>{{ evidence.evaluation_id }}</code><p>模型 {{ evidence.model?.id || '未知' }}</p><p v-for="(criterion,i) in evidence.criteria" :key="i">{{ criterion.description || criterion.id }} · {{ criterion.effective_verdict || criterion.verdict }}<br/>{{ criterion.reason }}</p><small>图像摘要 {{ evidence.evidence_ref.image_sha256 }}</small></div></div>
  </section>
</template>

<style scoped>
.runtime-panel{color:#b8cbdb;font-size:11px;padding:4px 6px;min-height:110px}.runtime-toolbar,.runtime-session-row{display:flex;align-items:center;gap:9px;flex-wrap:wrap;margin-bottom:12px}.runtime-panel input{background:#111e2b;border:1px solid #3c5266;border-radius:5px;color:#c9dce9;padding:8px;min-width:185px}.runtime-state{border:1px solid #506073;color:#a4b6c8;border-radius:20px;padding:5px 12px;font-size:10px}.runtime-state.online{border-color:#478479;color:#8bdbc2}.runtime-hint,.runtime-toolbar small{color:#8097a8;font-size:10px}.runtime-note{background:#203247;padding:9px;border-radius:5px;margin-bottom:10px;line-height:1.8}.runtime-note .button{margin-left:10px}.runtime-error{background:#472a33;color:#f5bdc4;padding:9px;border-radius:5px;margin-bottom:10px;white-space:pre-wrap}.runtime-session-id{font-size:10px;color:#87b9cf}.runtime-columns{display:grid;grid-template-columns:minmax(220px,1fr) minmax(320px,1.6fr);gap:16px}.runtime-goal label{display:flex;justify-content:space-between;margin-bottom:8px}.runtime-goal label small{color:#7c98ac}.runtime-goal textarea{width:100%;height:110px;resize:vertical;background:#111c28;color:#c1dce7;border:1px solid #334e62;border-radius:6px;padding:10px;font:12px/1.6 monospace}.runtime-goal-footer{display:flex;align-items:center;justify-content:space-between;gap:8px;margin-top:8px}.runtime-goal-footer span{color:#8b9cab;font-size:10px}.runtime-version{display:flex;flex-wrap:wrap;gap:10px;margin-bottom:10px;color:#9fbbc9}.runtime-version code{color:#80c9b5}.runtime-receipt,.runtime-episode header,.runtime-check{display:flex;align-items:center;justify-content:space-between;gap:8px}.runtime-receipt{padding:6px 0}.runtime-receipt code,.runtime-episode code{font-size:10px;overflow-wrap:anywhere}.runtime-result{color:#bdc5d5;font-size:10px;white-space:nowrap}.runtime-result.completed{color:#78d6b0}.runtime-result.failed,.runtime-result.rejected{color:#f3a1a6}.runtime-result.unknown{color:#dfc08c}.runtime-result.running{color:#8dcaf1}.runtime-episode{border:1px solid #344b5e;background:#172735;padding:10px;border-radius:6px;margin-top:8px}.runtime-checks{display:flex;flex-wrap:wrap;gap:5px;margin:8px 0;color:#95aabd;font:9px monospace}.runtime-checks span{background:#233747;padding:4px;border-radius:3px}.runtime-check{font-size:10px;flex-wrap:wrap}.runtime-check small{color:#bb9a76}.runtime-empty{color:#8c9fb1;line-height:1.8}.runtime-evidence{position:fixed;z-index:105;inset:15% 18%;background:#142333;border:1px solid #4d6a80;border-radius:12px;box-shadow:0 30px 130px #000c;overflow:auto;padding:18px;display:grid;grid-template-columns:1fr 1fr;gap:14px}.runtime-evidence header{grid-column:1/-1;display:flex;justify-content:space-between;align-items:center}.runtime-evidence img{width:100%;object-fit:contain;max-height:50vh}.runtime-evidence p{line-height:1.7;margin:10px 0}.runtime-evidence code,.runtime-evidence small{overflow-wrap:anywhere;color:#90adbe}@media(max-width:900px){.runtime-columns{grid-template-columns:1fr}.runtime-evidence{inset:10% 5%;grid-template-columns:1fr}.runtime-session-row input{min-width:120px}}
</style>
