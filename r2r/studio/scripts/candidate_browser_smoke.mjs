/** Read actual candidate reports from an isolated test Bridge, no route mocks. */
import { createRequire } from 'node:module'
import { mkdir, writeFile } from 'node:fs/promises'
const require = createRequire(new URL('../web/package.json', import.meta.url))
const { chromium, expect } = require('@playwright/test')
const origin = process.env.STUDIO_SMOKE_ORIGIN, token = process.env.STUDIO_SMOKE_TOKEN, output = process.env.STUDIO_SMOKE_OUTPUT
if (!origin?.startsWith('http://127.0.0.1:') || !token || !output) throw new Error('isolated smoke configuration required')
await mkdir(output, { recursive: true })
const browser = await chromium.launch({ executablePath: process.env.STUDIO_CHROME || '/usr/bin/google-chrome', args: ['--no-sandbox'] })
const page = await browser.newPage({ viewport: { width: 1560, height: 1000 } })
const errors = [], commands = []
page.on('pageerror', e => errors.push(String(e)))
page.on('request', r => { if (r.url().endsWith('/api/runtime')) commands.push(r.postDataJSON().command) })
try {
  await page.goto(origin)
  await page.getByRole('button', { name: '运行', exact: true }).click()
  await page.getByLabel('Studio 访问令牌').fill(token)
  await page.getByRole('button', { name: '连接运行时', exact: true }).click()
  await page.getByRole('button', { name: '改进候选', exact: true }).click()
  await page.locator('.candidate-item').click()
  await expect(page.getByLabel('候选版本').locator('option')).toHaveCount(2)
  await expect(page.locator('.candidate-attempt')).toHaveCount(3)
  await expect(page.locator('.candidate-attempt').filter({ hasText: '运行测试' }).filter({ hasText: '失败' })).toHaveCount(1)
  await expect(page.locator('.candidate-attempt').filter({ hasText: '运行测试' }).filter({ hasText: '通过' })).toHaveCount(1)
  await expect(page.locator('.candidate-editors pre')).toContainText('operation_timeout_ms')
  await page.screenshot({ path: output + '/candidate-desktop.png' })
  await page.setViewportSize({ width: 740, height: 900 })
  await page.screenshot({ path: output + '/candidate-narrow.png' })
  const download = page.waitForEvent('download')
  await page.getByRole('button', { name: '导出验证报告' }).click()
  await (await download).saveAs(output + '/downloaded-report.json')
  await page.keyboard.press('Escape')
  await expect(page.getByRole('dialog', { name: 'Flow 改进候选' })).toHaveCount(0)
  if (commands.some(c => ['start', 'submit', 'candidate_run', 'candidate_submit'].includes(c))) throw new Error('report view caused execution')
  if (errors.length) throw new Error(errors.join('\n'))
  await writeFile(output + '/summary.json', JSON.stringify({ status: 'PASSED', commands, errors, mocked_network: false }, null, 2))
} finally { await browser.close() }
