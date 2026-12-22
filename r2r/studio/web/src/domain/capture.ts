import type { Transport } from './runtime'
import type { Dict } from './types'
export function captureChannels(text: string) {
  const rows = text.split('\n').map(line => line.trim()).filter(Boolean)
  if (!rows.length || rows.length > 16) throw new Error('请选择 1–16 个通道，每行填写 step:port')
  const seen = new Set<string>()
  return rows.map(row => {
    const pos = row.lastIndexOf(':')
    if (pos <= 0 || pos === row.length - 1 || /[\x00-\x1f]/.test(row) || seen.has(row)) throw new Error('通道格式为 step:port，且不能重复')
    seen.add(row); return { step_id: row.slice(0, pos), port: row.slice(pos + 1) }
  })
}
export function captureAlignment(records: Dict[], reference: number, tolerance: number, channels: number[]) {
  if (!Number.isFinite(tolerance) || tolerance < 0) return []
  const groups = new Map<number, Dict[]>()
  for (const channel of channels) groups.set(channel, [])
  for (const row of records) groups.get(row.channel)?.push(row)
  for (const rows of groups.values()) rows.sort((a, b) => a.received_offset_ns - b.received_offset_ns || a.cursor - b.cursor)
  const used = new Set<number>()
  return (groups.get(reference) || []).map(anchor => ({ anchor, matches: channels.map(channel => {
    if (channel === reference) return { channel, frame: anchor, delta_ns: 0 }
    const candidates = (groups.get(channel) || []).filter(row => !used.has(row.cursor) && Math.abs(row.received_offset_ns - anchor.received_offset_ns) <= tolerance)
    candidates.sort((a, b) => Math.abs(a.received_offset_ns - anchor.received_offset_ns) - Math.abs(b.received_offset_ns - anchor.received_offset_ns) || a.cursor - b.cursor)
    const frame = candidates[0] || null
    if (frame) used.add(frame.cursor)
    return { channel, frame, delta_ns: frame ? frame.received_offset_ns - anchor.received_offset_ns : null }
  }) }))
}
export async function captureDownload(transport: Transport, id: string): Promise<{ metadata: Dict; blob: Blob }> {
  const metadata = await transport.call('capture', { action: 'export', capture_id: id })
  if (metadata.size_bytes > 64 * 1048576) throw new Error('记录超过浏览器 64 MiB 下载上限，请使用 r2r capture export 或 SDK 流式导出')
  const chunks: Uint8Array<ArrayBuffer>[] = []
  let offset = 0
  while (true) {
    const page = await transport.call('capture', { action: 'download', capture_id: id, offset, limit: 131072 })
    if (typeof page.data !== 'string' || page.data.length % 2 || /[^0-9a-f]/.test(page.data)) throw new Error('抓包分段格式错误')
    const bytes = Uint8Array.from(page.data.match(/../g) || [], hex => parseInt(hex, 16))
    if (page.offset !== offset || page.next_offset !== offset + bytes.length || page.total_bytes !== metadata.size_bytes || (page.has_more && !bytes.length)) throw new Error('抓包分段位置不匹配')
    chunks.push(bytes); offset += bytes.length
    if (!page.has_more) break
  }
  const blob = new Blob(chunks, { type: 'application/x-tar' })
  const digest = Array.from(new Uint8Array(await crypto.subtle.digest('SHA-256', await blob.arrayBuffer())), b => b.toString(16).padStart(2, '0')).join('')
  if (offset !== metadata.size_bytes || digest !== metadata.sha256) throw new Error('抓包导出 SHA-256 校验失败')
  return { metadata, blob }
}
