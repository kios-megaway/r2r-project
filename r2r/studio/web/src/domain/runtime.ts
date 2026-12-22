import { isAlias, isMap, parseAllDocuments, visit } from 'yaml'
import type { Dict } from './types'

export const TERMINAL = new Set(['COMPLETED', 'FAILED', 'CANCELLED'])
export const safeId = (value: unknown): value is string => typeof value === 'string' && /^[A-Za-z0-9_-]{1,128}$/.test(value)
export const newId = (prefix: string) => `${prefix}_${Array.from(crypto.getRandomValues(new Uint8Array(16)), b => b.toString(16).padStart(2, '0')).join('')}`
export function goalPayload(text: string): Dict {
  if (new TextEncoder().encode(text).length > 32768) throw new Error('需求不能超过 32 KiB')
  const docs = parseAllDocuments(text, { uniqueKeys: true, strict: true })
  if (docs.length !== 1 || docs[0].errors.length || docs[0].warnings.length) throw new Error('需求 YAML 格式错误或包含未知标签')
  let count = 0
  visit(docs[0], (_key, node, path) => {
    if (++count > 10000 || path.length > 48) throw new Error('需求结构过大或过深')
    if (isAlias(node) || (node as any)?.anchor || (node as any)?.tag) throw new Error('需求不支持 alias、anchor 或标签')
    if (isMap(node)) for (const pair of node.items) {
      if (typeof (pair.key as any)?.value !== 'string' || ['<<', '__proto__', 'constructor', 'prototype'].includes((pair.key as any)?.value)) throw new Error('需求键必须是普通字符串')
    }
  })
  const value = docs[0].toJS({ maxAliasCount: 0 })
  if (!value || typeof value !== 'object' || Array.isArray(value)) throw new Error('需求必须是一个 YAML / JSON 对象')
  const raw = JSON.stringify(value, (_key, item) => {
    if (typeof item === 'number' && (!Number.isFinite(item) || (Number.isInteger(item) && !Number.isSafeInteger(item)))) throw new Error('需求包含不安全数值')
    return item
  })
  if (new TextEncoder().encode(raw).length > 32768) throw new Error('需求不能超过 32 KiB')
  return JSON.parse(raw)
}

export interface Transport { call(command: string, params?: Dict): Promise<Dict> }
export class RuntimeClient implements Transport {
  token = ''
  async call(command: string, params: Dict = {}): Promise<Dict> {
    const controller = new AbortController(), timeout = setTimeout(() => controller.abort(), 25000)
    try {
      const response = await fetch('./api/runtime', { method: 'POST', credentials: 'omit', cache: 'no-store',
        headers: { 'Content-Type': 'application/json', Authorization: `Bearer ${this.token}` },
        body: JSON.stringify({ command, params }), signal: controller.signal })
      const body = await response.json().catch(() => null)
      if (!response.ok || !body || !Object.hasOwn(body, 'data')) throw new Error(body?.error || 'Studio Bridge 不可用，请通过 Bridge 地址访问')
      return body.data
    } catch (error) {
      if ((error as Error).name === 'AbortError') throw new Error('响应超时，执行结果未知；请查询原身份，不要重发')
      throw error
    } finally { clearTimeout(timeout) }
  }
}
export interface Receipt { session_id: string; request_id: string; status: string }
export interface Bookmark { session_id: string; context_id: string; receipts: Receipt[] }
const EMPTY = (): Bookmark => ({ session_id: '', context_id: '', receipts: [] })
export function loadBookmark(raw: string | null): Bookmark {
  try {
    const data = JSON.parse(raw || '{}')
    return {
      session_id: safeId(data.session_id) ? data.session_id : '',
      context_id: safeId(data.context_id) ? data.context_id : '',
      receipts: Array.isArray(data.receipts) ? data.receipts.filter((r: Receipt) => r && safeId(r.session_id) && safeId(r.request_id))
        .slice(-50).map((r: Receipt) => ({ session_id: r.session_id, request_id: r.request_id, status: 'UNKNOWN' })) : [],
    }
  } catch { return EMPTY() }
}

/** Only explicit start/submit cause effects. Poll/restore never retry them. */
export class RuntimeController {
  connected = false
  busy = false
  error = ''
  session = ''
  context = ''
  state: Dict | null = null
  report: Dict | null = null
  validation: Dict | null = null
  receipts: Receipt[] = []
  epoch = 0
  constructor(public transport: Transport, private persist: (b: Bookmark) => void = () => {}, bookmark = EMPTY()) {
    this.session = bookmark.session_id; this.context = bookmark.context_id; this.receipts = bookmark.receipts
  }
  save() { this.persist({ session_id: this.session, context_id: this.context, receipts: this.receipts.map(r => ({ ...r })) }) }
  get pending() { return this.receipts.some(r => r.session_id === this.session && !TERMINAL.has(r.status) && r.status !== 'REJECTED') }
  get canSubmit() { return this.connected && !this.busy && !!this.session && this.state?.ready === true && !this.state?.busy && !this.pending }
  async connect() {
    this.error = ''; this.busy = true
    try { await this.transport.call('connect'); this.connected = true }
    catch (e) { this.connected = false; this.error = String((e as Error).message) }
    finally { this.busy = false }
  }
  disconnect() { this.epoch++; this.connected = false; this.state = null; this.report = null }
  detach() {
    if (this.busy || this.pending || this.context) throw new Error('请先查询未确认的启动或请求结果')
    this.epoch++; this.session = ''; this.state = null; this.report = null; this.save()
  }
  async start(plan: Dict, originalJson?: string) {
    if (!this.connected || this.busy || this.session || this.context) return
    this.busy = true; this.error = ''; this.validation = null
    try {
      let snapshot: Dict | string = JSON.parse(JSON.stringify(plan, (_key, value) => {
        if (typeof value === 'number' && (!Number.isFinite(value) || (Number.isInteger(value) && !Number.isSafeInteger(value)))) throw new Error('任务包含不安全数值，未启动')
        return value
      }))
      if (typeof snapshot === 'string' || !snapshot.operations) throw new Error('首版仅支持 operations 任务')
      if (snapshot.metadata?.flow_lock) {
        if (!originalJson || JSON.stringify(JSON.parse(originalJson)) !== JSON.stringify(plan)) throw new Error('版本化任务请导入工具生成的单个 JSON plan 原文，不要转为 YAML')
        snapshot = originalJson // preserve integers vs floats / negative zero
      }
      this.validation = await this.transport.call('validate', { plan: snapshot })
      if (!this.validation.valid) return
      this.context = newId('studio_start'); this.save() // before sending
      const data = await this.transport.call('start', { plan: snapshot, context_id: this.context })
      if (data.started === false) { this.validation = data.validation; this.context = ''; this.save(); return }
      if (!safeId(data.session_id)) throw new Error('启动身份未知，请查询启动结果')
      this.session = data.session_id; this.context = ''; this.state = null; this.report = null; this.save()
    } catch (e) { this.error = (e as Error).message }
    finally { this.busy = false }
  }
  async resolveStart() {
    if (!this.connected || this.busy || !this.context) return
    this.busy = true; this.error = ''
    try {
      const data = await this.transport.call('sessions')
      const matches = (data.sessions || []).filter((s: Dict) => s.context_id === this.context && safeId(s.session_id))
      if (matches.length !== 1) throw new Error('启动结果尚未确认；未重新启动。可由运维核对会话 ID 后关联')
      this.session = matches[0].session_id; this.context = ''; this.state = null; this.save()
    } catch (e) { this.error = (e as Error).message }
    finally { this.busy = false }
  }
  attach(session: string) {
    if (this.busy || !safeId(session)) throw new Error('请输入有效的会话 ID')
    this.epoch++; this.session = session; this.context = ''; this.state = null; this.report = null; this.save()
  }
  async refresh() {
    if (!this.connected || !this.session || this.busy) return
    const sid = this.session, epoch = this.epoch
    this.busy = true; this.error = ''
    try {
      const state = await this.transport.call('status', { session_id: sid })
      if (epoch !== this.epoch) return
      if (state.session_id !== sid) throw new Error('运行状态身份不匹配')
      this.state = state
      for (const receipt of this.receipts.filter(r => r.session_id === sid && !TERMINAL.has(r.status) && r.status !== 'REJECTED')) {
        const result = await this.transport.call('result', { session_id: sid, request_id: receipt.request_id })
        if (epoch !== this.epoch) return
        receipt.status = result.session_id === sid && result.request_id === receipt.request_id && result.scope === 'request'
          && (TERMINAL.has(result.status) || result.status === 'RUNNING') ? result.status : 'UNKNOWN'
      }
      this.save()
    } catch (e) { if (epoch === this.epoch) { this.state = null; this.error = (e as Error).message } }
    finally { this.busy = false }
  }
  async submit(payload: Dict) {
    if (!this.canSubmit) return
    this.busy = true; this.error = ''
    const receipt = { session_id: this.session, request_id: newId('studio_goal'), status: 'UNKNOWN' }
    try {
      this.receipts = [...this.receipts, receipt].slice(-50); this.save()
      const result = await this.transport.call('submit', { session_id: receipt.session_id, request_id: receipt.request_id, payload })
      if (result.session_id !== undefined && (result.session_id !== receipt.session_id || result.request_id !== receipt.request_id)) throw new Error('接纳响应身份不匹配')
      if (typeof result.accepted !== 'boolean') throw new Error('接纳响应不完整，结果待确认')
      receipt.status = result.accepted === true ? 'RUNNING' : 'REJECTED'
      if (!result.accepted) this.error = `需求未接纳：${result.code || 'UNKNOWN'}`
      this.state = null; this.save()
    } catch (e) { receipt.status = 'UNKNOWN'; this.state = null; this.error = (e as Error).message }
    finally { this.busy = false }
  }
  async review() {
    if (!this.connected || !this.session || this.busy) return
    const epoch = this.epoch, sid = this.session
    this.busy = true; this.error = ''
    try {
      const data = await this.transport.call('report', { session_id: sid })
      if (epoch !== this.epoch) return
      if (data.summary?.session_id !== sid) throw new Error('报告身份不匹配')
      this.report = data
    } catch (e) { if (epoch === this.epoch) this.error = (e as Error).message }
    finally { this.busy = false }
  }
}
