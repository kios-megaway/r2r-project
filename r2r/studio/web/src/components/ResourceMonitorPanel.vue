<script setup lang="ts">
import { computed, onBeforeUnmount, onMounted, reactive, ref, watch } from 'vue'
import { RefreshCw, X } from 'lucide-vue-next'
import type { Transport } from '../domain/runtime'
import type { Dict } from '../domain/types'
import { ResourceController, resourceValue as value } from '../domain/resources'
const props = defineProps<{ client: Transport; connected: boolean }>()
const emit = defineEmits<{ close: [] }>()
const monitor = reactive(new ResourceController(props.client))
const view = ref('workers'), sort = ref('cpu_percent')
const session = ref(''), step = ref(''), node = ref('')
const rows = computed(() => [...(monitor.snapshot?.[view.value] || [])].sort((a: Dict, b: Dict) => (b.resources?.[sort.value] ?? -1) - (a.resources?.[sort.value] ?? -1)))
function sync() { if (props.connected && !document.hidden) monitor.start(); else monitor.stop() }
function apply() {
  monitor.stop(); monitor.snapshot = null
  monitor.filters = { session_id: session.value.trim(), step_id: step.value.trim(), node_uid: node.value.trim(), offset: 0, limit: 100 }
  sync()
}
function page(direction: number) {
  monitor.stop()
  monitor.filters.offset = Math.max(0, monitor.filters.offset + direction * monitor.filters.limit)
  sync()
}
watch(() => props.connected, sync)
onMounted(() => { document.addEventListener('visibilitychange', sync); sync() })
onBeforeUnmount(() => { monitor.stop(); document.removeEventListener('visibilitychange', sync) })
</script>

<template>
  <section class="resource-monitor" aria-label="运行资源监控">
    <header><h3>运行资源</h3><span class="sample" aria-live="polite">{{ monitor.snapshot ? `样本 #${monitor.snapshot.sequence}` : monitor.busy ? '正在采集…' : '等待连接' }}</span><button class="button" aria-label="关闭资源监控" @click="emit('close')"><X :size="14"/></button></header>
    <p class="resource-hint">打开面板时按需采集，每 1.5 秒刷新。CPU 以单核 100% 计，RSS 包含 Worker 缓存，短步骤可能在两次采样间完成。</p>
    <form class="filters" @submit.prevent="apply">
      <input v-model="session" aria-label="监控会话 ID" placeholder="全部会话" maxlength="256"/>
      <input v-model="step" aria-label="监控步骤 ID" placeholder="全部步骤" maxlength="256"/>
      <input v-model="node" aria-label="监控节点 UID" placeholder="本机 / 节点 UID" maxlength="256"/>
      <button class="button" :disabled="!connected">应用筛选</button>
      <button type="button" class="button" :disabled="!connected || monitor.busy" @click="monitor.refresh()"><RefreshCw :size="13"/>刷新</button>
    </form>
    <p v-if="monitor.error" class="resource-error" role="alert">{{ monitor.error }}。{{ monitor.snapshot ? '保留上次样本，等待刷新' : '请检查运行时连接后刷新' }}</p>
    <template v-if="monitor.snapshot">
      <div class="resource-summary"><span>节点 {{ monitor.snapshot.node_uid }}</span><span>CPU {{ value(monitor.snapshot.node, 'cpu_percent') }}%</span><span>可用内存 {{ value(monitor.snapshot.node, 'memory_available_bytes', 1048576) }} MiB</span><span>采集 {{ monitor.snapshot.collection_us }} μs</span><span>{{ new Date(monitor.snapshot.sampled_at_us / 1000).toLocaleTimeString() }}</span></div>
      <p v-if="monitor.snapshot.gpus?.length" class="resource-hint"><span v-for="gpu in monitor.snapshot.gpus" :key="gpu.index">GPU {{ gpu.index }} · {{ value(gpu, 'gpu_percent') }}% · {{ value(gpu, 'memory_used_bytes', 1048576) }} MiB　</span></p>
      <div class="resource-toolbar"><label>查看 <select v-model="view"><option value="workers">Worker</option><option value="steps">步骤</option></select></label><label>排序 <select v-model="sort"><option value="cpu_percent">CPU</option><option value="rss_bytes">内存</option></select></label><span>{{ rows.length }} 项</span><template v-if="view === 'steps'"><span>共 {{ monitor.snapshot.steps_total }} 项</span><button class="button" :disabled="monitor.busy || monitor.filters.offset === 0" @click="page(-1)">上一页</button><button class="button" :disabled="monitor.busy || !monitor.snapshot.steps_truncated" @click="page(1)">下一页</button></template></div>
      <div class="resource-scroll" tabindex="0" role="region" aria-label="资源占用表">
        <table><thead><tr><th>{{ view === 'workers' ? 'Worker / PID' : '步骤 / 状态' }}</th><th>会话 / 步骤</th><th>CPU %</th><th>RSS MiB</th><th>GPU %</th><th>显存 MiB</th><th>线程</th><th>读 KiB/s</th><th>写 KiB/s</th></tr></thead>
          <tbody><tr v-for="(row, i) in rows" :key="`${view}-${i}`"><td>{{ view === 'workers' ? `${row.worker_id} / ${row.pid}` : `${row.step_id} / ${row.state}` }}<small>{{ view === 'workers' ? (row.busy ? '执行中' : '空闲') : row.resource_scope }}</small></td><td><code>{{ row.session_id || '—' }}</code><small>{{ row.step_id || '—' }}</small></td><td>{{ value(row.resources, 'cpu_percent') }}</td><td>{{ value(row.resources, 'rss_bytes', 1048576) }}</td><td>{{ value(row.resources, 'gpu_percent') }}</td><td>{{ value(row.resources, 'gpu_memory_bytes', 1048576) }}</td><td>{{ value(row.resources, 'threads') }}</td><td>{{ value(row.resources, 'read_bytes_per_second', 1024) }}</td><td>{{ value(row.resources, 'write_bytes_per_second', 1024) }}</td></tr></tbody>
        </table>
        <p v-if="!rows.length" class="empty">当前筛选下没有{{ view === 'workers' ? '存活的 Worker' : '活动会话的步骤' }}。</p>
      </div>
      <p class="resource-hint">— 表示等待下一次采样、进程不可访问或无法归属。步骤数据是所属 Worker 的进程指标；内置步骤与控制步骤共享 Daemon 进程。</p>
    </template>
  </section>
</template>

<style scoped>
.resource-monitor { margin-top: 16px; padding-top: 16px; border-top: 1px solid var(--border, #394354); color: var(--text, #e4e8ef); }
header, .filters, .resource-summary, .resource-toolbar { display: flex; gap: 12px; align-items: center; flex-wrap: wrap; }
header h3 { margin: 0; font-size: 15px; } header .button { margin-left: auto; }
.resource-hint, .sample { color: #bac6d8; font-size: 12px; line-height: 1.6; }
.filters { margin: 12px 0; } input, select { background: #17202e; color: #e4e8ef; border: 1px solid #58687d; border-radius: 5px; padding: 6px 8px; font: inherit; font-size: 12px; }
input { min-width: 120px; width: 170px; } input::placeholder { color: #b3bfd0; }
.resource-summary { font-size: 12px; margin: 12px 0; } .resource-toolbar { font-size: 12px; margin: 12px 0; }
.resource-scroll { overflow: auto; max-height: 360px; scrollbar-color: #667c99 #17202e; }
table { width: 100%; border-collapse: collapse; font-size: 12px; font-variant-numeric: tabular-nums; white-space: nowrap; }
th, td { padding: 8px 10px; text-align: right; border-bottom: 1px solid #394354; } th { background: #17202e; position: sticky; top: 0; } th:nth-child(-n+2), td:nth-child(-n+2) { text-align: left; }
td small { display: block; color: #bac6d8; margin-top: 3px; } code { font-size: 11px; }
.resource-error { color: #ffb8bd; font-size: 12px; } .empty { color: #bac6d8; padding: 12px; font-size: 12px; }
:focus-visible { outline: 2px solid #9dc4ff; outline-offset: 3px; } ::selection { background: #405c83; color: #fff; }
@media (max-width: 640px) { input { flex: 1 1 120px; min-width: 0; } .resource-summary { gap: 8px; } }
</style>
