import type { Transport } from './runtime'
import type { Dict } from './types'

export class ResourceController {
  snapshot: Dict | null = null
  error = ''
  busy = false
  active = false
  filters = { session_id: '', step_id: '', node_uid: '', offset: 0, limit: 100 }
  private timer?: ReturnType<typeof setTimeout>
  private generation = 0
  constructor(private readonly transport: Transport) {}
  start() { if (this.active) return; this.active = true; this.generation++; void this.refresh() }
  stop() { this.active = false; this.generation++; clearTimeout(this.timer) }
  async refresh() {
    if (!this.active || this.busy) return
    clearTimeout(this.timer)
    const generation = this.generation
    this.busy = true
    try {
      const snapshot = await this.transport.call('monitor', { ...this.filters })
      if (this.active && generation === this.generation) { this.snapshot = snapshot; this.error = '' }
    } catch (error) {
      if (this.active && generation === this.generation) this.error = (error as Error).message
    } finally {
      this.busy = false
      if (this.active) this.timer = setTimeout(() => void this.refresh(), 1500)
    }
  }
}
export function resourceValue(resources: Dict | null | undefined, field: string, divisor = 1) {
  const value = resources?.[field]
  return typeof value === 'number' && Number.isFinite(value) ? (value / divisor).toFixed(1) : '—'
}
