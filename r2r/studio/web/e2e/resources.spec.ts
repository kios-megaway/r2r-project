import { test, expect } from '@playwright/test'
import { readFileSync } from 'node:fs'

test('resources are opt-in, usable on narrow screens, and stop when closed', async ({ page }, testInfo) => {
  const calls: any[] = []
  const resources = { cpu_percent: 87.2, rss_bytes: 128 * 1048576, threads: 4, read_bytes_per_second: 1024, write_bytes_per_second: null, gpu_percent: null, gpu_memory_bytes: null }
  await page.route('**/api/runtime', async route => {
    const body = route.request().postDataJSON(); calls.push(body)
    const data = body.command === 'connect' ? { connected: true } : {
      node_uid: 'robot-01@lab', sequence: 3, age_ms: 0, sampled_at_us: Date.now() * 1000, collection_us: 187,
      node: { cpu_percent: 45, memory_available_bytes: 8192 * 1048576 }, gpu_status: 'NVML unavailable', gpus: [],
      workers: [{ worker_id: 0, pid: 1024, busy: true, session_id: 'session_running', step_id: 'recognize', resources }],
      steps: [{ session_id: 'session_running', step_id: 'recognize', state: 'RUNNING', resource_scope: 'worker_process', resources }],
    }
    await route.fulfill({ json: { data } })
  })
  await page.goto('/')
  await expect(page.locator('.blueprint-node')).toHaveCount(10)
  await page.getByTestId('yaml-upload').setInputFiles({ name: 'simple.yaml', mimeType: 'text/yaml', buffer: readFileSync('public/examples/simple.yaml') })
  await page.getByRole('button', { name: '运行', exact: true }).click()
  await page.getByLabel('Studio 访问令牌').fill('fixture-token')
  await page.getByRole('button', { name: '连接运行时', exact: true }).click()
  expect(calls.some(c => c.command === 'monitor')).toBe(false)
  await page.getByRole('button', { name: '资源监控', exact: true }).click()
  const panel = page.getByRole('region', { name: '运行资源监控', exact: true })
  await expect(panel.getByText('87.2', { exact: true })).toBeVisible()
  await expect(panel.getByText('128.0', { exact: true })).toBeVisible()
  await page.screenshot({ path: testInfo.outputPath('resources-desktop.png') })
  await page.setViewportSize({ width: 390, height: 844 })
  await panel.scrollIntoViewIfNeeded()
  await expect(panel.getByRole('button', { name: '应用筛选' })).toBeVisible()
  await page.screenshot({ path: testInfo.outputPath('resources-mobile.png') })
  await panel.getByLabel('监控会话 ID').fill('session_running')
  await panel.getByRole('button', { name: '应用筛选' }).click()
  await expect.poll(() => calls.filter(c => c.command === 'monitor').at(-1)?.params.session_id).toBe('session_running')
  await panel.getByRole('button', { name: '关闭资源监控' }).click()
  const count = calls.filter(c => c.command === 'monitor').length
  await page.waitForTimeout(1700)
  expect(calls.filter(c => c.command === 'monitor')).toHaveLength(count)
})
