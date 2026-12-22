import { afterEach, describe, expect, it, vi } from 'vitest'
import { ResourceController, resourceValue } from '../src/domain/resources'
afterEach(() => vi.useRealTimers())
describe('on-demand resources', () => {
  it('does no work until opened, shares one request, and stops polling', async () => {
    vi.useFakeTimers()
    const call = vi.fn().mockResolvedValue({ sequence: 1 })
    const monitor = new ResourceController({ call })
    await vi.advanceTimersByTimeAsync(10000); expect(call).not.toHaveBeenCalled()
    monitor.start(); monitor.start(); await Promise.resolve()
    expect(call).toHaveBeenCalledTimes(1)
    await vi.advanceTimersByTimeAsync(1500); expect(call).toHaveBeenCalledTimes(2)
    monitor.stop(); await vi.advanceTimersByTimeAsync(10000); expect(call).toHaveBeenCalledTimes(2)
  })
  it('discards a response after close and retains a stale sample on error', async () => {
    let resolve!: (value: any) => void
    const call = vi.fn().mockImplementation(() => new Promise(r => { resolve = r }))
    const monitor = new ResourceController({ call }); monitor.start(); monitor.stop()
    resolve({ sequence: 1 }); await Promise.resolve(); expect(monitor.snapshot).toBeNull()
    call.mockResolvedValue({ sequence: 2 }); monitor.start(); await Promise.resolve()
    expect(monitor.snapshot?.sequence).toBe(2)
    call.mockRejectedValue(new Error('offline')); await monitor.refresh()
    expect(monitor.snapshot?.sequence).toBe(2); expect(monitor.error).toBe('offline'); monitor.stop()
  })
  it('renders unknown values without reporting zero', () => {
    expect(resourceValue(null, 'cpu_percent')).toBe('—')
    expect(resourceValue({ cpu_percent: 0 }, 'cpu_percent')).toBe('0.0')
  })
})
