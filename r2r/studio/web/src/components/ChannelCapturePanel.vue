<script setup lang="ts">
import { computed, onBeforeUnmount, ref } from 'vue'
import { Download, RefreshCw, Square, X } from 'lucide-vue-next'
import type { Transport } from '../domain/runtime'
import type { Dict } from '../domain/types'
import { captureAlignment, captureChannels, captureDownload } from '../domain/capture'
const props = defineProps<{ client: Transport; connected: boolean; session: string }>()
const emit = defineEmits<{ close: [] }>()
const session = ref(props.session), channels = ref(''), id = ref(''), duration = ref(10), hz = ref(30), storage = ref(64)
const busy = ref(false), error = ref(''), manifest = ref<Dict | null>(null), records = ref<Dict[]>([]), history = ref<Dict[]>([])
const available = ref<Dict[]>([]), canCapture = ref<boolean | null>(null)
const tolerance = ref(5), after = ref(0), hasMore = ref(false), downloadUrl = ref(''), downloadName = ref(''), selected = ref<Dict | null>(null), preview = ref('')
let alive = true
const groups = computed(() => captureAlignment(records.value, 0, tolerance.value * 1000000, (manifest.value?.channels || []).map((_: Dict, i: number) => i)))
async function action(work: () => Promise<void>) {
  if (busy.value || !props.connected) return
  busy.value = true; error.value = ''
  try { await work() } catch (e) { if (alive) error.value = (e as Error).message } finally { if (alive) busy.value = false }
}
async function refresh() {
  if (!id.value) return
  const result = await props.client.call('capture', { action: 'status', capture_id: id.value })
  if (alive) manifest.value = result
}
function discover() { void action(async () => {
  const result = await props.client.call('capture', { action: 'channels', session_id: session.value.trim() })
  if (alive) { available.value = result.channels; canCapture.value = result.debug_enabled }
}) }
function toggleChannel(channel: Dict, enabled: boolean) {
  const name = `${channel.step_id}:${channel.port}`, selected = channels.value.split('\n').map(row => row.trim()).filter(Boolean)
  channels.value = (enabled ? [...new Set([...selected, name])] : selected.filter(row => row !== name)).join('\n')
}
function start() { void action(async () => {
  const result = await props.client.call('capture', { action: 'start', session_id: session.value.trim(), channels: captureChannels(channels.value),
    duration_ms: Math.round(duration.value * 1000), max_hz: hz.value, max_storage_bytes: Math.round(storage.value * 1048576) })
  if (alive) { manifest.value = result; id.value = result.capture_id; records.value = []; after.value = 0; preview.value = ''; selected.value = null }
}) }
function load() { void action(async () => { records.value = []; after.value = 0; preview.value = ''; selected.value = null; await refresh(); await page() }) }
async function page() {
  const result = await props.client.call('capture', { action: 'read', capture_id: id.value, after: after.value, limit: 100 })
  if (alive) { records.value = result.records; after.value = result.next_cursor; hasMore.value = result.has_more }
}
function stop() { void action(async () => { const result = await props.client.call('capture', { action: 'stop', capture_id: id.value }); if (alive) manifest.value = result; await page() }) }
function list() { void action(async () => { const result = await props.client.call('capture', { action: 'list', ...(session.value.trim() ? { session_id: session.value.trim() } : {}), limit: 50 }); if (alive) history.value = result.captures }) }
function download() { void action(async () => {
  const result = await captureDownload(props.client, id.value)
  if (!alive) return
  if (downloadUrl.value) URL.revokeObjectURL(downloadUrl.value)
  downloadUrl.value = URL.createObjectURL(result.blob); downloadName.value = result.metadata.filename
}) }
function inspect(record: Dict) { void action(async () => {
  const result = await props.client.call('capture', { action: 'data', capture_id: id.value, offset: record.offset, limit: Math.max(1, Math.min(record.size_bytes, 512)) })
  if (!alive) return
  selected.value = record; preview.value = result.data.slice(0, Math.min(record.size_bytes, 512) * 2).match(/.{1,2}/g)?.join(' ') || '空帧'
}) }
onBeforeUnmount(() => { alive = false; if (downloadUrl.value) URL.revokeObjectURL(downloadUrl.value) })
</script>
<template>
  <section class="capture-panel" aria-label="数据通道抓包">
    <header><h3>数据通道抓包</h3><button class="button" aria-label="关闭通道抓包" @click="emit('close')"><X :size="14"/></button></header>
    <p class="hint">仅用于已启用调试的会话。所有通道按同一采集端时钟记录；源时间戳另行保留，不代表跨设备曝光同步。关闭面板不会停止采集，达到时长或容量上限后自动停止。</p>
    <div class="controls"><label>会话 ID<input v-model="session" aria-label="抓包会话 ID" placeholder="调试会话 ID"/></label><label class="channels">输出通道<textarea v-model="channels" aria-label="抓包输出通道" placeholder="camera:frames&#10;detector:objects" rows="2"/></label><label>时长 / 秒<input v-model.number="duration" type="number" min="0.001" max="3600" step="1"/></label><label>每通道上限 / Hz<input v-model.number="hz" type="number" min="1" max="1000"/></label><label>存储上限 / MiB<input v-model.number="storage" type="number" min="1" max="1024"/></label></div>
    <div class="actions"><button class="button" :disabled="busy || !connected || !session" @click="discover">加载可用通道</button><button class="button" :disabled="busy || !connected || !session || !channels" @click="start">开始抓取</button><button class="button" :disabled="busy || !connected" @click="list"><RefreshCw :size="13"/>历史记录</button><span v-if="busy" role="status">正在处理…</span></div>
    <p v-if="canCapture === false" class="hint">该会话尚未启用调试，请先通过 SDK 创建调试会话后关联。</p>
    <div v-if="available.length" class="channel-options"><label v-for="channel in available" :key="channel.step_id + ':' + channel.port"><input type="checkbox" :checked="channels.split('\n').map(row => row.trim()).includes(channel.step_id + ':' + channel.port)" @change="toggleChannel(channel, ($event.target as HTMLInputElement).checked)"/>{{ channel.step_id }}:{{ channel.port }} · {{ channel.transport }}</label></div>
    <div v-if="history.length" class="history"><button v-for="item in history" :key="item.capture_id" class="button" :disabled="busy" @click="id = item.capture_id; load()">{{ item.capture_id.slice(0, 8) }} · {{ item.state }}</button></div>
    <div class="controls"><label class="identity">抓取记录 ID<input v-model="id" aria-label="抓取记录 ID" placeholder="可重新打开历史记录"/></label><button class="button" :disabled="busy || !connected || !id" @click="load">读取记录</button><button class="button" :disabled="busy || !connected || !['RUNNING', 'FINALIZING'].includes(manifest?.state || '')" @click="stop"><Square :size="13"/>停止并落盘</button><button class="button" :disabled="busy || !connected || !manifest || ['RUNNING', 'FINALIZING'].includes(manifest.state)" @click="download"><Download :size="13"/>准备导出</button><a v-if="downloadUrl" class="button" :href="downloadUrl" :download="downloadName">下载 TAR</a></div>
    <p v-if="error" class="error" role="alert">{{ error }}。启动响应不确定时请先查询历史记录，不要重复启动。</p>
    <template v-if="manifest"><p class="summary">{{ manifest.state }} · {{ manifest.frames ?? 0 }} 帧 · {{ ((manifest.storage_bytes ?? 0) / 1048576).toFixed(2) }} MiB · {{ manifest.stop_reason || (manifest.state === 'RUNNING' ? '采集中，点击读取记录刷新' : '记录已结束') }}</p>
      <ul class="stats"><li v-for="(channel, i) in manifest.channels" :key="i">#{{ i }} {{ channel.step_id }}:{{ channel.port }} · 已存 {{ manifest.channel_stats[i]?.recorded ?? 0 }} · 限流 {{ manifest.channel_stats[i]?.rate_limited ?? 0 }} · 队列丢弃 {{ manifest.channel_stats[i]?.queue_dropped ?? 0 }} · 镜像序列缺口 {{ manifest.channel_stats[i]?.mirror_sequence_gaps ?? 0 }}</li></ul>
      <p class="hint">回调竞争丢弃 {{ manifest.callback_contention_dropped ?? 0 }}。计数仅覆盖采集端可观测情况，不保证全帧无损；外置 Blob 的可用性记录在每帧元数据中。</p>
      <div class="table-wrap"><table><thead><tr><th>帧</th><th>通道</th><th>相对接收 / ms</th><th>源时间 / ns</th><th>大小</th><th>内容</th></tr></thead><tbody><tr v-for="record in records" :key="record.cursor"><td>{{ record.cursor }}</td><td>#{{ record.channel }}</td><td>{{ (record.received_offset_ns / 1000000).toFixed(3) }}</td><td>{{ record.source_stamp_ns_decimal ?? record.source_stamp_ns ?? '未提供' }}</td><td>{{ record.size_bytes }} B {{ record.truncated ? '（截断）' : '' }}</td><td><button class="button" :disabled="busy || !connected" @click="inspect(record)">预览</button></td></tr></tbody></table></div>
      <p v-if="!records.length" class="hint">当前页暂无样本。检查通道是否输出，或停止后重新读取。</p><button v-if="hasMore" class="button" :disabled="busy || !connected" @click="action(page)">下一页</button>
      <details><summary>时间对齐预览（当前页，参考通道 #0）</summary><label>容差 / ms <input v-model.number="tolerance" type="number" min="0" max="1000" step="0.1"/></label><p class="hint">最近邻、每帧最多匹配一次；缺失帧不插值。完整跨页对齐请使用 SDK align_records。</p><p v-for="group in groups.slice(0, 20)" :key="group.anchor.cursor" class="aligned">{{ (group.anchor.received_offset_ns / 1000000).toFixed(3) }} ms <span v-for="match in group.matches" :key="match.channel">#{{ match.channel }} {{ match.delta_ns == null ? '缺失' : `${(match.delta_ns / 1000000).toFixed(3)} ms` }}　</span></p></details>
      <details v-if="selected" open><summary>帧 {{ selected.cursor }} · 前 512 字节（hex）与元数据</summary><pre>{{ preview }}</pre><pre>{{ JSON.stringify(selected, null, 2) }}</pre></details>
    </template>
  </section>
</template>
<style scoped>
.capture-panel { margin-top: 16px; padding-top: 16px; border-top: 1px solid var(--border, #394354); color: var(--text, #e4e8ef); font-size: 12px; min-width: 0; }
header,.actions,.controls { display:flex; align-items:center; gap:10px; flex-wrap:wrap; margin-bottom:12px; } header { justify-content:space-between; } h3 { font-size:14px; margin:0; }
label { display:flex; flex-direction:column; gap:5px; } input,textarea { background:#151c27; border:1px solid #44526a; border-radius:4px; color:#edf3fb; padding:7px; width:110px; font:inherit; }
.identity input { width:min(320px, 100%); } .identity { flex:1 1 260px; } .channels { flex:1 1 260px; } textarea { width:100%; box-sizing:border-box; resize:vertical; } .hint { color:#bac6d8; line-height:1.7; } .error { color:#ffb8bd; }
.summary { font-variant-numeric:tabular-nums; }.stats { padding-left:20px; line-height:1.8; }.history { display:flex; flex-wrap:wrap; gap:8px; margin-bottom:12px; }
.channel-options { display:flex; flex-wrap:wrap; gap:10px; padding:6px 0 14px; } .channel-options label { flex-direction:row; align-items:center; } .channel-options input { width:auto; }
.table-wrap { overflow:auto; } table { width:100%; border-collapse:collapse; white-space:nowrap; font-variant-numeric:tabular-nums; } th,td { text-align:left; padding:8px; border-bottom:1px solid #394354; } th { color:#bac6d8; font-weight:500; }
details { margin-top:12px; } summary { cursor:pointer; padding:6px 0; } pre { overflow:auto; max-height:240px; white-space:pre-wrap; overflow-wrap:anywhere; background:#151c27; padding:10px; }.aligned { font-variant-numeric:tabular-nums; }
:focus-visible { outline:2px solid #9dc4ff; outline-offset:3px; } .button { min-height:32px; }
@media(max-width:640px) { .controls>label { flex:1 1 120px; } input { width:100%; box-sizing:border-box; } .channels { flex-basis:100%; } }
</style>
