<script setup lang="ts">
import { computed, onMounted, onBeforeUnmount, ref } from 'vue'
import { X, GitBranch, RefreshCw, Download } from 'lucide-vue-next'
import type { Dict } from '../domain/types'
import type { Transport } from '../domain/runtime'
import { goalPayload } from '../domain/runtime'

const props = defineProps<{ client: Transport; connected: boolean; sourceText: string; session: string; episodes: Dict[]; blocked: string }>()
const panel = ref<HTMLElement | null>(null)
let previousFocus: HTMLElement | null = null
const emit = defineEmits<{ close: [] }>()
const candidates = ref<Dict[]>([]), environments = ref<Dict[]>([]), detail = ref<Dict | null>(null)
const selectedRequests = ref<string[]>([]), selectedVersion = ref(''), environment = ref('')
const editor = ref(''), payload = ref('target: bottle'), error = ref(''), busy = ref(false), diffMode = ref('base')
const version = computed(() => detail.value?.versions.find((v: Dict) => v.id === selectedVersion.value))
const diffLines = computed(() => ((diffMode.value === 'base' ? version.value?.diff_base : version.value?.diff_parent) || '配置与基准一致').split('\n'))
const dirty = computed(() => !!version.value && editor.value !== version.value.plan_text)
const attempts = computed<Dict[]>(() => (detail.value?.attempts || []).filter((a: Dict) => a.version_id === selectedVersion.value).slice().reverse())
const runtimeTests = computed(() => attempts.value.filter(a => a.kind === 'runtime'))
const canRun = computed(() => attempts.value.find(a => a.kind === 'static' && a.environment_id === environment.value)?.status === 'PASSED'
  && !detail.value?.attempts.some((a: Dict) => a.kind === 'runtime' && a.environment_id === environment.value && !['PASSED', 'FAILED'].includes(a.status)))
const labels: Record<string, string> = { UNTESTED: '未测试', PASSED: '通过', FAILED: '失败', UNKNOWN: '结果待确认', RUNNING: '进行中' }
const phases: Record<string, string> = { READY: '资源已就绪，等待提交测试需求', WAIT_READY: '等待资源就绪', START_UNKNOWN: '启动结果待确认', SUBMIT_UNKNOWN: '提交结果待确认', EXECUTING: '执行中', COMPLETED: '已完成', EVIDENCE_INCOMPLETE: '证据不完整', REJECTED: '需求未接纳', VERIFICATION_FAILED: '校验失败' }
async function action(fn: () => Promise<void>) {
  if (busy.value || !props.connected) return
  busy.value = true; error.value = ''
  try { await fn() } catch (e) { error.value = (e as Error).message } finally { busy.value = false }
}
function setDetail(data: Dict, keepVersion = false) {
  const previous = selectedVersion.value
  detail.value = data
  selectedVersion.value = keepVersion && data.versions.some((v: Dict) => v.id === previous) ? previous : data.versions.at(-1).id
  editor.value = version.value.plan_text
}
function chooseVersion(event: Event) {
  const id = (event.target as HTMLSelectElement).value
  if (dirty.value && !window.confirm('放弃未保存的候选修改？')) { (event.target as HTMLSelectElement).value = selectedVersion.value; return }
  selectedVersion.value = id; editor.value = version.value.plan_text
}
async function loadList() {
  const data = await props.client.call('candidate_list'); candidates.value = data.candidates; environments.value = data.environments
}
function open(id: string) {
  if (dirty.value && !window.confirm('放弃未保存的候选修改？')) return
  void action(async () => setDetail(await props.client.call('candidate_get', { candidate_id: id })))
}
function create() {
  if (dirty.value && !window.confirm('放弃未保存的候选修改并创建另一候选？')) return
  void action(async () => {
    setDetail(await props.client.call('candidate_create', { plan_text: props.sourceText, session_id: props.session, request_ids: selectedRequests.value }))
    await loadList()
  })
}
function save() {
  void action(async () => setDetail(await props.client.call('candidate_save', { candidate_id: detail.value!.candidate.id, parent_version: version.value.id, plan_text: editor.value })))
}
function checkOrRun(run: boolean) {
  const env = environments.value.find(e => e.id === environment.value)
  if (run && !window.confirm(`在“${env?.label}”启动候选测试？${env?.kind === 'hardware' ? '这是实机环境，可能加载并控制真实设备。' : '模拟环境由运维配置，标签不代表安全隔离。'}资源 READY 后仍需显式提交测试需求。`)) return
  void action(async () => {
    const params: Dict = { candidate_id: detail.value!.candidate.id, version_id: version.value.id, environment_id: environment.value }
    if (run) params.confirmed = true
    setDetail(await props.client.call(run ? 'candidate_run' : 'candidate_check', params), true)
  })
}
function refresh(attempt: Dict) { void action(async () => setDetail(await props.client.call('candidate_refresh', { attempt_id: attempt.id }), true)) }
function submit(attempt: Dict) {
  if (!window.confirm('确认向这个测试会话提交一次需求？这可能触发机器人动作；超时不会重发。')) return
  void action(async () => setDetail(await props.client.call('candidate_submit', { attempt_id: attempt.id, payload: goalPayload(payload.value), confirmed: true }), true))
}
function download() {
  void action(async () => {
    // Download the server text verbatim: JS would otherwise turn 1.0 into 1,
    // invalidating typed content locks embedded in the report.
    const data = await props.client.call('candidate_export', { candidate_id: detail.value!.candidate.id })
    const blob = new Blob([data.content], { type: 'application/json' })
    const url = URL.createObjectURL(blob), a = document.createElement('a')
    a.href = url; a.download = data.filename; a.click(); setTimeout(() => URL.revokeObjectURL(url), 1000)
  })
}
function close() { if (!dirty.value || window.confirm('放弃未保存的候选修改？')) emit('close') }
function beforeUnload(event: BeforeUnloadEvent) { if (dirty.value) { event.preventDefault(); event.returnValue = '' } }
function keydown(event: KeyboardEvent) {
  if ((event.ctrlKey || event.metaKey) && ['s', 'z', 'y'].includes(event.key.toLowerCase())) {
    event.stopPropagation() // Never save/undo the canvas behind this modal.
    if (event.key.toLowerCase() === 's') { event.preventDefault(); if (dirty.value) save() }
  }
  if (event.key === 'Escape') { event.preventDefault(); event.stopPropagation(); close() }
  if (event.key === 'Tab' && panel.value) {
    const controls = [...panel.value.querySelectorAll<HTMLElement>('button:not(:disabled), input:not(:disabled), textarea:not(:disabled), select:not(:disabled), summary')]
    const first = controls[0], last = controls.at(-1)
    if (!panel.value.contains(document.activeElement)) { event.preventDefault(); (event.shiftKey ? last : first)?.focus() }
    else if (event.shiftKey && (document.activeElement === first || document.activeElement === panel.value)) { event.preventDefault(); last?.focus() }
    else if (!event.shiftKey && document.activeElement === last) { event.preventDefault(); first?.focus() }
  }
}
onMounted(() => { previousFocus = document.activeElement as HTMLElement; panel.value?.focus(); document.addEventListener('keydown', keydown, true); window.addEventListener('beforeunload', beforeUnload); void action(loadList) })
onBeforeUnmount(() => { document.removeEventListener('keydown', keydown, true); window.removeEventListener('beforeunload', beforeUnload); previousFocus?.focus() })
</script>

<template>
  <div class="candidate-backdrop">
    <section ref="panel" class="candidate-panel" tabindex="-1" role="dialog" aria-modal="true" aria-label="Flow 改进候选">
      <header class="candidate-header"><div><GitBranch :size="18"/><strong>Flow 改进候选</strong><span>复制配置 · 对比版本 · 独立验证</span></div><button class="icon-button" aria-label="关闭候选面板" @click="close"><X :size="18"/></button></header>
      <p v-if="!connected" class="candidate-error">运行连接已断开，请关闭面板并重新连接；未保存的编辑不会执行</p>
      <p v-if="error" class="candidate-error" role="alert">{{ error }}</p>
      <div class="candidate-layout">
        <aside>
          <h3>从运行记录创建</h3><p>选择同一会话中的请求。当前导入的 JSON plan 必须与原运行的 Flow revision 一致。</p>
          <label v-for="ep in episodes" :key="ep.episode_id" class="candidate-origin"><input v-model="selectedRequests" type="checkbox" :value="ep.identity.request_id" :disabled="busy"/><code>{{ ep.identity.request_id }}</code><small>{{ ep.execution.status }}</small></label>
          <p v-if="!episodes.length">请先在运行面板刷新请求记录</p>
          <button class="button primary" :disabled="busy || !connected || !selectedRequests.length || !!blocked" @click="create">创建改进候选</button><p v-if="blocked">{{ blocked }}</p>
          <h3>已保存候选 <button class="icon-button" aria-label="刷新候选列表" :disabled="busy || !connected" @click="action(loadList)"><RefreshCw :size="13"/></button></h3>
          <button v-for="c in candidates" :key="c.id" class="candidate-item" :class="{ selected: detail?.candidate.id === c.id }" :disabled="busy || !connected" @click="open(c.id)"><strong>{{ c.name }}</strong><small>{{ c.created_at }} · {{ c.origins.length }} 条来源</small><code>{{ c.id.slice(-12) }}</code></button>
        </aside>
        <main v-if="detail">
          <div class="candidate-title"><div><h2>{{ detail.candidate.name }}</h2><p>原版 {{ detail.candidate.source_flow_ref.revision.slice(0, 16) }} · 原运行保持不变</p></div><button class="button" :disabled="busy || !connected" @click="download"><Download :size="13"/>导出验证报告</button></div>
          <details><summary>来源请求与证据索引（{{ detail.candidate.origins.length }}）</summary><pre>{{ JSON.stringify(detail.candidate.origins, null, 2) }}</pre></details>
          <div class="candidate-tools"><label>候选版本 <select aria-label="候选版本" :value="selectedVersion" :disabled="busy" @change="chooseVersion"><option v-for="(v, i) in detail.versions" :key="v.id" :value="v.id">{{ Number(i) + 1 }} · {{ v.lock.revision.slice(0, 12) }}</option></select></label><span v-if="dirty">有未保存修改</span><button class="button primary" :disabled="busy || !connected || !dirty" @click="save">保存为新 revision</button></div>
          <div class="candidate-editors"><label>任务配置 · YAML / JSON<textarea v-model="editor" aria-label="候选任务配置" spellcheck="false" :disabled="busy"/></label><div><label>版本差异 <select v-model="diffMode" aria-label="差异基准"><option value="base">相对原版</option><option value="parent">相对上一版</option></select></label><pre class="candidate-diff"><span v-for="(line, index) in diffLines" :key="index" :class="{ added: line.startsWith('+'), removed: line.startsWith('-') }">{{ line }}
</span></pre></div></div>
          <p class="candidate-muted">保存后更新差异。只修改参数、操作顺序和校验配置，不部署 Python 代码，也不改变已运行会话。</p>
          <h3>候选验证</h3>
          <p v-if="detail.verification?.[selectedVersion]">静态检查：{{ labels[detail.verification[selectedVersion].static.status] }} · 运行测试：{{ labels[detail.verification[selectedVersion].runtime.status] }}</p>
          <p class="candidate-muted">结论仅针对本 revision 的配置与执行记录，不代表审批发布或实机安全验收。历史失败不会被后续通过覆盖。</p>
          <div class="candidate-tools"><select v-model="environment" aria-label="测试环境" :disabled="busy"><option value="" disabled>显式选择测试环境</option><option v-for="env in environments" :key="env.id" :value="env.id">{{ env.label }} · {{ env.kind === 'hardware' ? '实机' : '模拟' }}</option></select><button class="button" :disabled="busy || !connected || dirty || !environment" @click="checkOrRun(false)">静态检查</button><button class="button" :disabled="busy || !connected || dirty || !environment || !canRun" @click="checkOrRun(true)">启动测试环境中的任务</button></div>
          <p v-if="!environments.length">服务端尚未配置测试环境；不能从页面填写 daemon 地址或默认使用当前机器人</p>
          <p v-if="!runtimeTests.length" class="candidate-untested">运行测试：未测试。静态检查通过不代表任务执行通过</p>
          <label v-if="runtimeTests.some(a => !a.submitted && a.status === 'RUNNING')">测试需求<textarea v-model="payload" class="candidate-payload" aria-label="候选测试需求" :disabled="busy"/></label>
          <article v-for="a in attempts" :key="a.id" class="candidate-attempt"><header><strong>{{ a.kind === 'static' ? '静态检查' : '运行测试' }} · {{ a.environment.label }}</strong><span :class="a.status.toLowerCase()">{{ labels[a.status] || a.status }}</span></header><p>{{ a.created_at }} · {{ a.environment.kind === 'hardware' ? '实机' : '模拟' }} <span v-if="a.phase">· {{ phases[a.phase] || a.phase }}</span></p><code>{{ a.id }}</code><p v-if="a.session_id">session {{ a.session_id }} · request {{ a.request_id }}</p><div v-if="a.kind === 'runtime'" class="candidate-tools"><button class="button" :disabled="busy || !connected || dirty" @click="refresh(a)">查询测试结果</button><button v-if="!a.submitted && a.phase === 'READY'" class="button primary" :disabled="busy || !connected || dirty" @click="submit(a)">提交一次测试需求</button></div><p v-if="a.message">{{ a.message }}</p><details><summary>检查结果与证据</summary><pre>{{ JSON.stringify({ validation: a.validation, evidence: a.evidence || '尚无运行证据' }, null, 2) }}</pre></details></article>
        </main>
        <main v-else class="candidate-empty"><GitBranch :size="36"/><h2>从一次执行开始改进</h2><p>选择来源请求创建候选，或打开已保存的候选<br/>不会覆盖原版，不会自动运行机器人</p></main>
      </div>
    </section>
  </div>
</template>

<style scoped>
.candidate-backdrop{position:fixed;inset:0;background:#07111acc;backdrop-filter:blur(5px);z-index:110;display:flex;align-items:center;justify-content:center}.candidate-panel{width:min(1400px,96vw);height:90vh;background:#142333;border:1px solid #466177;border-radius:12px;display:flex;flex-direction:column;box-shadow:0 30px 100px #0008;font-size:12px;color:#b8cedd}.candidate-header,.candidate-header>div,.candidate-title,.candidate-attempt header{display:flex;align-items:center;justify-content:space-between;gap:12px}.candidate-header{padding:18px 22px;border-bottom:1px solid #31475c}.candidate-header span{font-size:11px;color:#8ba7bb}.candidate-layout{display:grid;grid-template-columns:280px 1fr;min-height:0;flex:1}.candidate-layout aside{border-right:1px solid #31475c;padding:18px;overflow:auto}.candidate-layout main{padding:22px;overflow:auto;min-width:0}.candidate-panel h2{font-size:18px;margin:0}.candidate-panel h3{font-size:13px;margin:18px 0 12px;display:flex;justify-content:space-between}.candidate-panel p{line-height:1.8;color:#91aebe;overflow-wrap:anywhere}.candidate-origin{display:flex;align-items:center;gap:7px;margin:10px 0;overflow-wrap:anywhere}.candidate-origin code{min-width:0;overflow-wrap:anywhere}.candidate-item{display:block;text-align:left;width:100%;padding:12px;background:#1c3042;border:1px solid #365266;border-radius:6px;color:#b9d3df;margin:10px 0;cursor:pointer}.candidate-item.selected{border-color:#66c6ad;background:#214039}.candidate-item small,.candidate-item code{display:block;margin-top:7px;color:#90aebf}.candidate-tools{display:flex;align-items:center;gap:12px;flex-wrap:wrap;margin:14px 0}.candidate-panel select{background:#122332;border:1px solid #446175;color:#bed8e7;border-radius:5px;padding:7px;max-width:100%}.candidate-editors{display:grid;grid-template-columns:1fr 1fr;gap:16px}.candidate-editors>label,.candidate-editors>div{min-width:0}.candidate-panel textarea{display:block;width:100%;height:300px;margin-top:9px;resize:vertical;background:#0e1b29;color:#c2dce5;border:1px solid #365469;border-radius:6px;padding:12px;font:12px/1.7 monospace;tab-size:2}.candidate-panel pre{background:#0d1c29;padding:12px;border-radius:6px;white-space:pre-wrap;overflow-wrap:anywhere;max-height:300px;overflow:auto;font:11px/1.7 monospace;color:#aad4c5}.candidate-diff span{color:#99adbd}.candidate-diff .added{color:#8ee1bb;background:#183b302a}.candidate-diff .removed{color:#f0a6ae;background:#522d382a}.candidate-editors pre{height:300px;margin-top:9px}.candidate-panel details{margin:12px 0}.candidate-panel summary{color:#9bb8c9;cursor:pointer}.candidate-panel .candidate-payload{height:75px}.candidate-attempt{padding:14px;border:1px solid #324f63;border-radius:7px;margin-top:12px;background:#182b3a}.candidate-attempt code{font-size:10px;overflow-wrap:anywhere}.candidate-attempt .passed{color:#7cd7b2}.candidate-attempt .failed{color:#ef9b9b}.candidate-attempt .unknown,.candidate-untested{color:#dec18d}.candidate-error{padding:12px;margin:8px 18px;background:#482e38;color:#f5b4bf!important;white-space:pre-wrap}.candidate-empty{display:flex;flex-direction:column;align-items:center;justify-content:center;text-align:center;gap:20px}.candidate-muted{font-size:11px}@media(max-width:900px){.candidate-layout{grid-template-columns:200px 1fr}.candidate-editors{grid-template-columns:1fr}.candidate-header span{display:none}.candidate-title{align-items:flex-start;flex-direction:column}}@media(max-width:600px){.candidate-layout{display:block;overflow:auto}.candidate-layout aside{max-height:230px;border-right:0;border-bottom:1px solid #31475c}.candidate-layout main{overflow:visible}.candidate-panel{height:96vh}}
</style>
