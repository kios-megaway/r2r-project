import { describe, it, expect, vi } from 'vitest'
import { RuntimeController, RuntimeClient, loadBookmark, goalPayload, safeId, type Transport } from '../src/domain/runtime'

function setup() {
  const calls: { command: string; params: any }[] = []
  const transport: Transport = { call: vi.fn(async (command, params = {}) => {
    calls.push({ command, params: structuredClone(params) })
    if (command === 'validate') return { valid: true }
    if (command === 'start') return { session_id: 'session_1' }
    if (command === 'status') return { session_id: params.session_id, ready: true, busy: false, state: 'READY' }
    if (command === 'submit') return { accepted: true, session_id: params.session_id, request_id: params.request_id }
    if (command === 'result') return { ...params, scope: 'request', status: 'COMPLETED' }
    return {}
  }) }
  const persist = vi.fn()
  const controller = new RuntimeController(transport, persist)
  return { controller, transport, persist, calls }
}
const plan = { id: 'simple', operations: { steps: ['act'] }, steps: [{ step_id: 'act', action: 'Action' }] }

describe('Studio request execution state', () => {
  it('does nothing on construct or bookmark restore; saves context and request before dispatch', async () => {
    const { controller: c, transport, persist, calls } = setup()
    expect(calls).toEqual([])
    await c.connect(); await c.start(plan)
    expect(c.session).toBe('session_1'); expect(c.context).toBe('')
    const saved = persist.mock.calls.map(c => c[0])
    expect(saved[0].context_id).toMatch(/^studio_start_/)
    expect(saved[0].session_id).toBe('')
    await c.refresh(); expect(c.canSubmit).toBe(true)
    await c.submit({ target: 'bottle' })
    const submitted = calls.find(c => c.command === 'submit')!
    expect(c.receipts[0].request_id).toBe(submitted.params.request_id)
    expect(c.receipts[0].status).toBe('RUNNING'); expect(c.canSubmit).toBe(false)
    await c.refresh(); expect(c.receipts[0].status).toBe('COMPLETED'); expect(c.canSubmit).toBe(true)
    expect(JSON.stringify(persist.mock.calls)).not.toContain('bottle')
    expect(transport.call).toHaveBeenCalledTimes(7)
  })
  it('validation errors never start or write an uncertain context', async () => {
    const { controller: c, transport, persist } = setup(); c.connected = true
    vi.mocked(transport.call).mockResolvedValue({ valid: false, issues: [{ message: 'bad' }] })
    await c.start(plan); expect(transport.call).toHaveBeenCalledTimes(1); expect(c.context).toBe(''); expect(persist).not.toHaveBeenCalled()
  })
  it('lost start blocks another start and resolves by original context', async () => {
    const { controller: c, transport } = setup(); c.connected = true
    vi.mocked(transport.call).mockImplementation(async command => {
      if (command === 'validate') return { valid: true }
      if (command === 'start') throw new Error('lost')
      return { sessions: [{ session_id: 'found', context_id: c.context }] }
    })
    await c.start(plan); const context = c.context; expect(context).not.toBe('')
    await c.start(plan); expect(transport.call).toHaveBeenCalledTimes(2)
    await c.resolveStart(); expect(c.session).toBe('found'); expect(c.context).toBe('')
  })
  it('ambiguous session discovery never silently selects or restarts', async () => {
    const { controller: c, transport } = setup(); c.connected = true; c.context = 'ctx'
    vi.mocked(transport.call).mockResolvedValue({ sessions: [] })
    await c.resolveStart(); expect(c.context).toBe('ctx'); expect(c.error).toContain('尚未确认')
  })
  it('stores UNKNOWN on lost/malformed admission; polls never resubmit', async () => {
    for (const malformed of [false, true]) {
      const { controller: c, transport, calls } = setup(); c.connected = true; c.attach('s'); await c.refresh()
      const impl = vi.mocked(transport.call).getMockImplementation()!
      vi.mocked(transport.call).mockImplementation(async (command, params) => {
        if (command === 'submit') { if (malformed) return {}; throw new Error('lost') }
        return impl(command, params)
      })
      await c.submit({}); expect(c.receipts[0].status).toBe('UNKNOWN'); expect(c.canSubmit).toBe(false)
      await c.submit({ different: true }); await c.refresh()
      expect(c.receipts[0].status).toBe('COMPLETED')
      expect(vi.mocked(transport.call).mock.calls.filter(x => x[0] === 'submit')).toHaveLength(1)
      expect(calls.some(x => x.command === 'cancel')).toBe(false)
    }
  })
  it('NOT_FOUND and mismatched results remain UNKNOWN and cannot enable new work', async () => {
    const { controller: c, transport } = setup(); c.connected = true; c.attach('s'); await c.refresh(); await c.submit({})
    const impl = vi.mocked(transport.call).getMockImplementation()!
    vi.mocked(transport.call).mockImplementation(async (cmd, params) => cmd === 'result' ? { ...params, status: 'NOT_FOUND' } : impl(cmd, params))
    await c.refresh(); expect(c.receipts[0].status).toBe('UNKNOWN'); expect(c.canSubmit).toBe(false)
  })
  it('READY loss invalidates submit permission', async () => {
    const { controller: c, transport } = setup(); c.connected = true; c.attach('s'); await c.refresh()
    vi.mocked(transport.call).mockRejectedValue(new Error('disconnected'))
    await c.refresh(); expect(c.state).toBeNull(); expect(c.canSubmit).toBe(false)
  })
  it('late refresh response cannot replace disconnected state', async () => {
    const { controller: c, transport } = setup(); c.connected = true; c.attach('s')
    let resolve!: (value: any) => void
    vi.mocked(transport.call).mockImplementation(() => new Promise(r => resolve = r))
    const pending = c.refresh(); c.disconnect(); resolve({ session_id: 's', ready: true }); await pending
    expect(c.state).toBeNull(); expect(c.connected).toBe(false)
  })
  it('rejected goals do not become execution failures', async () => {
    const { controller: c, transport } = setup(); c.connected = true; c.attach('s'); await c.refresh()
    vi.mocked(transport.call).mockResolvedValue({ accepted: false, code: 'RECOVERY_REQUIRED' })
    await c.submit({}); expect(c.receipts[0].status).toBe('REJECTED'); expect(c.error).toContain('RECOVERY_REQUIRED')
  })
  it('failed identity persistence prevents any physical request', async () => {
    const transport = { call: vi.fn(async () => ({ valid: true })) }
    const c = new RuntimeController(transport, () => { throw new Error('quota') }); c.connected = true
    await c.start(plan); expect(transport.call).toHaveBeenCalledTimes(1)
    c.context = ''; c.session = 's'; c.state = { ready: true, busy: false }; await c.submit({})
    expect(transport.call).toHaveBeenCalledTimes(1); expect(c.receipts[0].status).toBe('UNKNOWN')
  })
  it('restores only bounded identities, not tokens/payload/status claims', () => {
    const b = loadBookmark(JSON.stringify({ session_id: 's', context_id: 'ctx', token: 'secret', receipts: [{ session_id: 's', request_id: 'r', status: 'COMPLETED', payload: 'secret' }] }))
    expect(b.receipts[0].status).toBe('UNKNOWN'); expect(JSON.stringify(b)).not.toContain('secret')
    expect(loadBookmark(null)).toEqual({ session_id: '', context_id: '', receipts: [] })
    expect(safeId(undefined)).toBe(false)
  })
  it('parses bounded business YAML, rejects aliases, duplicates, tags and unsafe numbers', () => {
    expect(goalPayload('target: bottle\nitems: [one, two]')).toEqual({ target: 'bottle', items: ['one', 'two'] })
    for (const text of ['[a,b]', 'x: &a 1\ny: *a', 'x: 1\nx: 2', 'x: .nan', 'x: !thing 1', 'x: 9007199254740993', 'constructor: 1', 'x: 1\n---\ny: 2', 'x: '+ 'a'.repeat(32768)]) expect(() => goalPayload(text)).toThrow()
  })
  it('HTTP transport sends token only in header, uses same-origin endpoint and never retries', async () => {
    const fetch = vi.fn().mockResolvedValue({ ok: false, json: async () => ({ error: 'unavailable' }) }); vi.stubGlobal('fetch', fetch)
    const c = new RuntimeClient(); c.token = 'secret'
    await expect(c.call('submit', { payload: {} })).rejects.toThrow('unavailable')
    expect(fetch).toHaveBeenCalledTimes(1); expect(fetch.mock.calls[0][0]).toBe('./api/runtime')
    expect(fetch.mock.calls[0][1].headers.Authorization).toBe('Bearer secret')
    expect(fetch.mock.calls[0][1].body).not.toContain('secret'); vi.unstubAllGlobals()
  })
})

it('unsafe numeric plan is not normalized silently into a different executable', async () => {
  const { controller: c, transport } = setup(); c.connected = true
  await c.start({ ...plan, parameters: { x: Infinity } })
  expect(c.error).toContain('不安全数值'); expect(c.busy).toBe(false); expect(transport.call).not.toHaveBeenCalled()
})

it('forwards the original locked JSON text so binary64 numbers retain their types', async () => {
  const { controller: c, transport } = setup(); c.connected = true
  const raw = '{"id":"locked","operations":{"steps":["a"]},"steps":[],"metadata":{"flow_lock":{"x":1.0,"y":-0.0}}}'
  await c.start(JSON.parse(raw), raw)
  expect(vi.mocked(transport.call).mock.calls[0][1]?.plan).toBe(raw)
  expect(vi.mocked(transport.call).mock.calls[1][1]?.plan).toBe(raw)
})
it('locked plans without their original JSON never silently reserialize', async () => {
  const { controller: c, transport } = setup(); c.connected = true
  await c.start({ ...plan, metadata: { flow_lock: {} } }, 'tasks: []')
  expect(transport.call).not.toHaveBeenCalled(); expect(c.busy).toBe(false)
})
