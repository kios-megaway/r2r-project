/** Called by run_studio_runtime.py with an isolated authenticated Bridge. */
import { createRequire } from 'node:module'
import { writeFile, mkdir } from 'node:fs/promises'
const require = createRequire(new URL('../web/package.json', import.meta.url))
const { chromium } = require('@playwright/test')
const origin = process.env.STUDIO_SMOKE_ORIGIN
const token = process.env.STUDIO_SMOKE_TOKEN
const session = process.env.STUDIO_SMOKE_SESSION
const output = process.env.STUDIO_SMOKE_OUTPUT
if (!origin?.startsWith('http://127.0.0.1:') || !token || !session || !output) throw new Error('isolated smoke configuration required')
await mkdir(output, { recursive: true })
const browser = await chromium.launch({ executablePath: process.env.STUDIO_CHROME || '/usr/bin/google-chrome', args: ['--no-sandbox'] })
const context = await browser.newContext({ viewport: { width: 1560, height: 1000 } })
const page = await context.newPage()
const errors = []
const commands = []
page.on('pageerror', e => errors.push(String(e)))
page.on('request', request => { if (request.url().endsWith('/api/runtime')) commands.push(request.postDataJSON().command) })
page.on('dialog', dialog => dialog.accept())
try {
  await page.goto(origin)
  await page.getByRole('button', { name: '运行', exact: true }).click()
  await page.getByLabel('Studio 访问令牌').fill(token)
  await page.getByRole('button', { name: '连接运行时', exact: true }).click()
  await page.getByRole('button', { name: '断开连接', exact: true }).waitFor()
  await page.getByLabel('已有会话 ID').fill(session)
  await page.getByRole('button', { name: '关联会话', exact: true }).click()
  await page.waitForFunction(() => document.querySelector('.runtime-state')?.textContent === 'READY')
  await page.locator('#runtime-payload').fill('target: bottle\nforce_verdict: PASS')
  await page.getByRole('button', { name: '提交需求', exact: true }).click()
  await page.waitForFunction(() => document.querySelector('.runtime-receipt')?.textContent?.includes('成功'), null, { timeout: 30000 })
  const requestId = await page.locator('.runtime-receipt code').textContent()
  await page.getByRole('button', { name: '刷新请求记录', exact: true }).click()
  await page.waitForFunction(() => document.querySelectorAll('.runtime-episode').length === 3)
  await page.screenshot({ path: output+'/online-panel.png' })
  const episode = page.locator('.runtime-episode').filter({ hasText: requestId })
  await episode.getByRole('button', { name: '查看证据', exact: true }).click()
  await page.getByRole('dialog', { name: 'Milestone 证据' }).waitFor()
  const image = page.getByAltText('本次 Milestone 校验的相机图像')
  await image.waitFor()
  await page.waitForFunction(() => document.querySelector('.runtime-evidence img')?.naturalWidth > 0)
  await page.screenshot({ path: output+'/online-evidence.png' })
  await page.getByRole('button', { name: '关闭证据' }).click()
  await page.setViewportSize({ width: 740, height: 900 })
  await page.screenshot({ path: output+'/online-mobile.png' })
  const storage = await page.evaluate(() => JSON.stringify(localStorage))
  if (storage.includes(token) || storage.includes('bottle')) throw new Error('credential/payload persisted')
  await page.getByRole('button', { name: '断开连接', exact: true }).click()
  if (commands.filter(c => c === 'submit').length !== 1 || commands.includes('start') || commands.includes('cancel')) throw new Error('unexpected physical dispatch')
  if (errors.length) throw new Error(errors.join('\n'))
  await writeFile(output+'/summary.json', JSON.stringify({ status: 'PASSED', session_id: session, request_id: requestId,
    commands, browser_errors: errors, execution: 'real browser/HTTP Bridge/daemon/Worker; simulated camera/VLA/VLM' }, null, 2))
} finally { await browser.close() }
