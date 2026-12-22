import { describe, expect, it, vi } from 'vitest'
import { captureAlignment, captureChannels, captureDownload } from '../src/domain/capture'
import { createHash, webcrypto } from 'node:crypto'
describe('channel capture', () => {
  it('validates explicit channel selection', () => {
    expect(captureChannels('a:frames\nb:objects')).toEqual([{ step_id: 'a', port: 'frames' }, { step_id: 'b', port: 'objects' }])
    for (const value of ['', 'missing', 'a:x\na:x']) expect(() => captureChannels(value)).toThrow()
  })
  it('aligns nearest unused frames and leaves missing channels explicit', () => {
    const rows = [{ cursor: 1, channel: 0, received_offset_ns: 100 }, { cursor: 2, channel: 1, received_offset_ns: 105 }, { cursor: 3, channel: 0, received_offset_ns: 110 }]
    const groups = captureAlignment(rows, 0, 6, [0, 1, 2])
    expect(groups[0]?.matches[1]?.delta_ns).toBe(5)
    expect(groups[0]?.matches[2]?.frame).toBeNull()
    expect(groups[1]?.matches[1]?.frame).toBeNull()
  })
  it('downloads bounded chunks, verifies checksum and refuses huge browser exports', async () => {
    vi.stubGlobal('crypto', webcrypto)
    const bytes = Buffer.from('test archive'), sha256 = createHash('sha256').update(bytes).digest('hex')
    const call = vi.fn(async (_command: string, params: any = {}) => params.action === 'export'
      ? { size_bytes: bytes.length, sha256, filename: 'capture.tar' }
      : { offset: 0, next_offset: bytes.length, total_bytes: bytes.length, has_more: false, data: bytes.toString('hex') })
    expect((await captureDownload({ call }, 'id')).blob.size).toBe(bytes.length)
    call.mockResolvedValue({ size_bytes: 65 * 1048576, sha256, filename: 'capture.tar' } as any)
    await expect(captureDownload({ call }, 'id')).rejects.toThrow('64 MiB')
    vi.unstubAllGlobals()
  })
})
