import { test, expect } from '@playwright/test'
import { readFileSync } from 'node:fs'
import { createHash } from 'node:crypto'
test('capture selects multiple channels, aligns, previews and exports on desktop and mobile', async ({ page }, testInfo) => {
  const calls: any[] = [], id = 'a'.repeat(32), bytes = Buffer.from('archive'), sha256 = createHash('sha256').update(bytes).digest('hex')
  const manifest = { capture_id: id, state: 'RUNNING', frames: 2, storage_bytes: 100, channels: [{ step_id: 'camera', port: 'frames' }, { step_id: 'detect', port: 'objects' }], channel_stats: [{ recorded: 1 }, { recorded: 1 }] }
  await page.route('**/api/runtime', async route => {
    const body = route.request().postDataJSON(); calls.push(body)
    let data: any = { connected: true }
    if (body.command === 'capture') {
      const action = body.params.action
      if (action === 'stop') manifest.state = 'STOPPED'
      data = action === 'channels' ? { debug_enabled: true, channels: manifest.channels.map(c => ({ ...c, transport: 'shm' })) }
        : action === 'read' ? { records: [{ cursor: 1, channel: 0, received_offset_ns: 1000000, size_bytes: 2, offset: 0 }, { cursor: 2, channel: 1, received_offset_ns: 1200000, size_bytes: 2, offset: 2 }], next_cursor: 2, has_more: false }
        : action === 'data' ? { data: '6162' }
        : action === 'export' ? { size_bytes: bytes.length, sha256, filename: `capture-${id}.tar` }
        : action === 'download' ? { data: bytes.toString('hex'), offset: 0, next_offset: bytes.length, total_bytes: bytes.length, has_more: false }
        : manifest
    }
    await route.fulfill({ json: { data } })
  })
  await page.goto('/')
  await page.getByTestId('yaml-upload').setInputFiles({ name: 'simple.yaml', mimeType: 'text/yaml', buffer: readFileSync('public/examples/simple.yaml') })
  await page.getByRole('button', { name: '运行', exact: true }).click()
  await page.getByLabel('Studio 访问令牌').fill('fixture-token')
  await page.getByRole('button', { name: '连接运行时', exact: true }).click()
  await page.getByRole('button', { name: '通道抓包', exact: true }).click()
  const panel = page.getByRole('region', { name: '数据通道抓包', exact: true })
  expect(calls.some(c => c.command === 'capture')).toBe(false)
  await panel.getByLabel('抓包会话 ID').fill('session_debug')
  await panel.getByRole('button', { name: '加载可用通道', exact: true }).click()
  await panel.getByRole('checkbox', { name: 'camera:frames · shm' }).check()
  await panel.getByRole('checkbox', { name: 'detect:objects · shm' }).check()
  await expect(panel.getByLabel('抓包输出通道')).toHaveValue('camera:frames\ndetect:objects')
  await panel.getByRole('button', { name: '开始抓取', exact: true }).click()
  await expect(panel.getByLabel('抓取记录 ID')).toHaveValue(id)
  expect(calls.find(c => c.params.action === 'start').params.channels).toHaveLength(2)
  await panel.getByRole('button', { name: '停止并落盘', exact: true }).click()
  await expect(panel.getByRole('button', { name: '预览', exact: true })).toHaveCount(2)
  await panel.getByRole('button', { name: '预览', exact: true }).first().click()
  await expect(panel.getByText('61 62', { exact: true })).toBeVisible()
  await panel.getByText('时间对齐预览（当前页，参考通道 #0）', { exact: true }).click()
  await expect(panel.locator('.aligned')).toContainText('#1 0.200 ms')
  await panel.getByRole('button', { name: '准备导出', exact: true }).click()
  await expect(panel.getByRole('link', { name: '下载 TAR', exact: true })).toBeVisible()
  await page.screenshot({ path: testInfo.outputPath('capture-desktop.png') })
  await page.setViewportSize({ width: 390, height: 844 }); await panel.scrollIntoViewIfNeeded()
  await expect(panel.getByLabel('抓包输出通道')).toBeVisible()
  await page.screenshot({ path: testInfo.outputPath('capture-mobile.png') })
  await panel.getByRole('button', { name: '关闭通道抓包' }).click()
  const count = calls.length; await page.waitForTimeout(1200); expect(calls.length).toBe(count)
})
