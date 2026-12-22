import { test, expect } from '@playwright/test'
import { readFileSync } from 'node:fs'

async function open(page: any) {
  await page.goto('/')
  await expect(page.locator('.blueprint-node')).toHaveCount(10)
  await page.getByTestId('yaml-upload').setInputFiles({ name: 'simple.yaml', mimeType: 'text/yaml', buffer: readFileSync('public/examples/simple.yaml') })
  await page.getByRole('button', { name: '运行', exact: true }).click()
  await page.getByLabel('Studio 访问令牌').fill('browser-fixture-token-not-production')
  await page.getByRole('button', { name: '连接运行时', exact: true }).click()
  page.on('dialog', (dialog: any) => dialog.accept())
}

test('explicit start, readiness, scoped request result and evidence; token never persisted', async ({ page }, testInfo) => {
  const calls: any[] = []; let request = ''; let ready = false; let complete = false
  await page.route('**/api/runtime', async route => {
    const body = route.request().postDataJSON(); calls.push(body)
    let data: any = {}
    if (body.command === 'connect') data = { connected: true }
    if (body.command === 'validate') data = { valid: true }
    if (body.command === 'start') data = { session_id: 'studio_session' }
    if (body.command === 'status') data = { session_id: 'studio_session', ready, busy: !!request && !complete, state: ready ? 'READY' : 'INITIALIZING' }
    if (body.command === 'submit') { request = body.params.request_id; data = { accepted: true, session_id: 'studio_session', request_id: request } }
    if (body.command === 'result') data = { session_id: 'studio_session', request_id: request, scope: 'request', status: complete ? 'COMPLETED' : 'RUNNING' }
    if (body.command === 'report') data = { summary: { session_id: 'studio_session', task_name: 'simple_pick_pack', flow_ref: { id: 'locked-flow', revision: 'a'.repeat(64) } }, episodes: [{ episode_id: 'ep', identity: { request_id: request }, execution: { status: 'COMPLETED' }, operations: [], verification: { checks: [{ logical_step_id: 'pick', verdict: 'PASS', evidence: 'available', evaluation_id: 'eval_1' }] } }] }
    if (body.command === 'evidence') data = { evaluation_id: 'eval_1', verdict: 'PASS', mime_type: 'image/png', image_base64: 'iVBORw0KGgoAAAANSUhEUgAAAAEAAAABCAQAAAC1HAwCAAAAC0lEQVR42mP8/x8AAwMCAO+a8ncAAAAASUVORK5CYII=', model: { id: 'fixture-vlm' }, criteria: [{ description: 'object visibly held', verdict: 'PASS' }], evidence_ref: { image_sha256: 'b'.repeat(64) } }
    await route.fulfill({ json: { data } })
  })
  await open(page)
  expect(calls.map(c => c.command)).toEqual(['connect'])
  await page.getByRole('button', { name: '启动当前任务' }).click()
  await expect(page.locator('.runtime-state')).toHaveText('INITIALIZING')
  await expect(page.getByRole('button', { name: '提交需求', exact: true })).toBeDisabled()
  ready = true
  await expect(page.getByRole('button', { name: '提交需求', exact: true })).toBeEnabled({ timeout: 7000 })
  await page.getByRole('button', { name: '提交需求', exact: true }).click()
  await expect(page.locator('.runtime-receipt')).toContainText('执行中')
  complete = true
  await expect(page.locator('.runtime-receipt')).toContainText('成功', { timeout: 7000 })
  await page.getByRole('button', { name: '刷新请求记录' }).click()
  await expect(page.locator('.runtime-version')).toContainText('locked-flow')
  await page.getByRole('button', { name: '查看证据' }).click()
  await expect(page.getByRole('dialog', { name: 'Milestone 证据' })).toBeVisible()
  await expect(page.getByAltText('本次 Milestone 校验的相机图像')).toBeVisible()
  await page.screenshot({ path: testInfo.outputPath('runtime-evidence.png') })
  await page.getByRole('button', { name: '关闭证据' }).click()
  await page.screenshot({ path: testInfo.outputPath('runtime-panel.png') })
  expect(calls.filter(c => c.command === 'start')).toHaveLength(1)
  expect(calls.filter(c => c.command === 'submit')).toHaveLength(1)
  const storage = await page.evaluate(() => JSON.stringify(localStorage))
  expect(storage).not.toContain('browser-fixture-token'); expect(storage).not.toContain('bottle')
  await page.getByRole('button', { name: '断开连接' }).click()
  await expect(page.locator('.runtime-state')).toHaveText('未连接')
  expect(calls.some(c => c.command === 'cancel')).toBe(false)
})

test('lost start uses saved context discovery, no automatic restart on reload', async ({ page }) => {
  let context = ''; let starts = 0
  await page.route('**/api/runtime', async route => {
    const { command, params } = route.request().postDataJSON()
    if (command === 'start') { starts++; context = params.context_id; return route.abort() }
    const data = command === 'validate' ? { valid: true } : command === 'sessions' ? { sessions: [{ session_id: 'recovered', context_id: context }] } : { connected: true, session_id: 'recovered', ready: true, busy: false, state: 'READY' }
    await route.fulfill({ json: { data } })
  })
  await open(page); await page.getByRole('button', { name: '启动当前任务' }).click()
  await expect(page.getByRole('button', { name: '查询启动结果' })).toBeVisible()
  await expect(page.getByRole('button', { name: '启动当前任务' })).toBeDisabled()
  await page.getByRole('button', { name: '查询启动结果' }).click()
  await expect(page.locator('.runtime-session-id')).toHaveText('recovered')
  await page.reload(); await page.getByRole('button', { name: '运行', exact: true }).click()
  await expect(page.getByLabel('已有会话 ID')).toHaveValue('recovered')
  await expect(page.locator('.runtime-state')).toHaveText('未连接'); expect(starts).toBe(1)
})

test('offline static deployment cannot dispatch and reports missing bridge', async ({ page }) => {
  await page.route('**/api/runtime', route => route.fulfill({ status: 404, body: 'not found' }))
  await open(page)
  await expect(page.getByRole('alert')).toContainText('Studio Bridge 不可用')
  await expect(page.getByRole('button', { name: '启动当前任务' })).toHaveCount(0)
})

test('lost goal reply remains query-only; failure never automatically repeats', async ({ page }) => {
  let request = ''; let submits = 0; let phase = 'NOT_FOUND'
  await page.route('**/api/runtime', async route => {
    const { command, params } = route.request().postDataJSON()
    if (command === 'submit') { submits++; request = params.request_id; return route.abort() }
    const data = command === 'validate' ? { valid: true } : command === 'start' ? { session_id: 'uncertain' }
      : command === 'result' ? { session_id: 'uncertain', request_id: request, scope: 'request', status: phase }
      : { connected: true, session_id: 'uncertain', ready: phase !== 'FAILED', busy: false, state: phase === 'FAILED' ? 'RECOVERY_REQUIRED' : 'READY' }
    await route.fulfill({ json: { data } })
  })
  await open(page); await page.getByRole('button', { name: '启动当前任务' }).click()
  await expect(page.getByRole('button', { name: '提交需求', exact: true })).toBeEnabled()
  await page.getByRole('button', { name: '提交需求', exact: true }).click()
  await expect(page.locator('.runtime-receipt')).toContainText('结果待确认')
  await expect(page.getByRole('button', { name: '提交需求', exact: true })).toBeDisabled()
  phase = 'FAILED'
  await expect(page.locator('.runtime-receipt')).toContainText('失败', { timeout: 7000 })
  await expect(page.locator('.runtime-state')).toHaveText('RECOVERY_REQUIRED')
  await expect(page.getByRole('button', { name: '提交需求', exact: true })).toBeDisabled()
  expect(submits).toBe(1)
})

test('unapplied YAML blocks startup rather than executing a different draft', async ({ page }) => {
  const calls: string[] = []
  await page.route('**/api/runtime', route => { calls.push(route.request().postDataJSON().command); return route.fulfill({ json: { data: { connected: true } } }) })
  await open(page)
  await page.getByRole('button', { name: 'YAML', exact: true }).click()
  const text = page.getByLabel('任务 YAML 源码')
  await text.fill((await text.inputValue())+'\n# unapplied\n')
  await expect(page.getByRole('button', { name: '启动当前任务' })).toBeDisabled()
  await expect(page.locator('.runtime-note')).toContainText('YAML 有未应用修改')
  expect(calls).toEqual(['connect'])
})

test('locked JSON snapshot is forwarded verbatim for validation and startup', async ({ page }) => {
  const raw = '{"id":"locked","operations":{"steps":["pick"]},"steps":[{"step_id":"pick","action":"R2R.Test.ManualResidentAction"}],"metadata":{"flow_lock":{"typed_number":1.0,"negative_zero":-0.0}}}'
  const plans: any[] = []
  await page.route('**/api/runtime', route => {
    const { command, params } = route.request().postDataJSON()
    if (command === 'validate' || command === 'start') plans.push(params.plan)
    const data = command === 'validate' ? { valid: true } : command === 'start' ? { session_id: 'locked_session' } : { connected: true, session_id: 'locked_session', ready: true, state: 'READY' }
    return route.fulfill({ json: { data } })
  })
  await open(page)
  await page.getByTestId('yaml-upload').setInputFiles({ name: 'locked-plan.json', mimeType: 'application/json', buffer: Buffer.from(raw) })
  await page.getByRole('button', { name: '启动当前任务' }).click()
  await expect(page.locator('.runtime-session-id')).toHaveText('locked_session')
  expect(plans).toEqual([raw, raw])
})
