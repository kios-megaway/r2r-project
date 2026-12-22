import { test, expect } from '@playwright/test'
import { readFileSync } from 'node:fs'

const origin = { episode_id: 'ep_r1', identity: { session_id: 'source', request_id: 'r1' }, flow_ref: { id: 'flow', revision: 'a'.repeat(64) }, execution: { status: 'COMPLETED' }, verification: { checks: [] }, operations: [] }
const initial = () => ({ candidate: { id: 'candidate_one', name: 'flow 改进候选', created_at: '2026-09-21', source_flow_ref: origin.flow_ref, origins: [origin] }, versions: [{ id: 'version_one', lock: { revision: 'a'.repeat(64) }, plan_text: 'operations:\n  steps: [pick]\nsteps:\n  - step_id: pick\n    action: Test.Pick\n    params:\n      speed: 1.0\n', diff_base: '', diff_parent: '' }], attempts: [] as any[] })

async function setup(page: any) {
  const calls: any[] = [], state = { detail: initial(), exists: false, unknown: false }
  await page.route('**/api/runtime', async (route: any) => {
    const { command, params } = route.request().postDataJSON(); calls.push({ command, params })
    let data: any = {}
    if (command === 'connect') data = { connected: true }
    if (command === 'status') data = { session_id: 'source', ready: true, busy: false, state: 'READY' }
    if (command === 'report') data = { summary: { session_id: 'source', flow_ref: origin.flow_ref }, episodes: [origin] }
    if (command === 'candidate_list') data = { candidates: state.exists ? [state.detail.candidate] : [], environments: [{ id: 'sim', label: '隔离模拟环境', kind: 'simulation' }] }
    if (command === 'candidate_create') { state.exists = true; data = state.detail }
    if (command === 'candidate_get') data = state.detail
    if (command === 'candidate_export') data = { filename: 'candidate_one-report.json', content: JSON.stringify(state.detail) }
    if (command === 'candidate_save') {
      state.detail.versions.push({ id: 'version_two', lock: { revision: 'b'.repeat(64) }, plan_text: params.plan_text, diff_base: '- speed: 1.0\n+ speed: 2.0', diff_parent: '- speed: 1.0\n+ speed: 2.0' }); data = state.detail
    }
    if (command === 'candidate_check') { state.detail.attempts.push({ id: 'static_one', kind: 'static', version_id: params.version_id, environment_id: 'sim', environment: { label: '隔离模拟环境', kind: 'simulation' }, created_at: '2026-09-21', status: 'PASSED', validation: { valid: true } }); data = state.detail }
    if (command === 'candidate_run') { state.detail.attempts.push({ id: 'test_one', kind: 'runtime', version_id: params.version_id, environment_id: 'sim', environment: { label: '隔离模拟环境', kind: 'simulation' }, created_at: '2026-09-21', status: 'RUNNING', phase: 'WAIT_READY', submitted: false, request_id: 'test_request', session_id: 'test_session' }); data = state.detail }
    if (command === 'candidate_refresh') { const a = state.detail.attempts.at(-1); a.phase = a.submitted ? 'COMPLETED' : 'READY'; a.status = a.submitted ? 'PASSED' : 'RUNNING'; data = state.detail }
    if (command === 'candidate_submit') { const a = state.detail.attempts.at(-1); a.submitted = true; a.status = state.unknown ? 'UNKNOWN' : 'RUNNING'; a.phase = state.unknown ? 'SUBMIT_UNKNOWN' : 'EXECUTING'; data = state.detail }
    await route.fulfill({ json: { data } })
  })
  await page.goto('/')
  await page.getByTestId('yaml-upload').setInputFiles({ name: 'simple.yaml', mimeType: 'text/yaml', buffer: readFileSync('public/examples/simple.yaml') })
  await page.getByRole('button', { name: '运行', exact: true }).click()
  await page.getByLabel('Studio 访问令牌').fill('candidate-browser-fixture-token')
  await page.getByRole('button', { name: '连接运行时', exact: true }).click()
  await page.getByLabel('已有会话 ID').fill('source')
  await page.getByRole('button', { name: '关联会话', exact: true }).click()
  await page.getByRole('button', { name: '刷新请求记录', exact: true }).click()
  await expect(page.locator('.runtime-episode')).toHaveCount(1)
  await page.getByRole('button', { name: '改进候选', exact: true }).click()
  await page.locator('.candidate-origin input').check()
  await page.getByRole('button', { name: '创建改进候选', exact: true }).click()
  return { calls, state }
}

test('candidate source selection, immutable edit, explicit environment and separate test results', async ({ page }, info) => {
  const { calls } = await setup(page)
  expect(calls.find(c => c.command === 'candidate_create').params.request_ids).toEqual(['r1'])
  expect(calls.filter(c => ['start', 'submit', 'candidate_run'].includes(c.command))).toHaveLength(0)
  await expect(page.getByText('运行测试：未测试。静态检查通过不代表任务执行通过')).toBeVisible()
  await expect(page.getByRole('button', { name: '静态检查', exact: true })).toBeDisabled()
  const editor = page.getByLabel('候选任务配置')
  await editor.fill((await editor.inputValue()).replace('1.0', '2.0'))
  await editor.press('Control+s')
  await expect(page.getByLabel('候选版本').locator('option')).toHaveCount(2)
  await expect(page.locator('.candidate-editors pre')).toContainText('+ speed: 2.0')
  await page.getByLabel('测试环境', { exact: true }).selectOption('sim')
  await page.getByRole('button', { name: '静态检查', exact: true }).click()
  await expect(page.locator('.candidate-attempt')).toContainText('静态检查 · 隔离模拟环境')
  await expect(page.getByText('运行测试：未测试。静态检查通过不代表任务执行通过')).toBeVisible()
  page.once('dialog', dialog => dialog.dismiss())
  await page.getByRole('button', { name: '启动测试环境中的任务' }).click()
  expect(calls.some(c => c.command === 'candidate_run')).toBe(false)
  page.once('dialog', dialog => dialog.accept())
  await page.getByRole('button', { name: '启动测试环境中的任务' }).click()
  await page.getByRole('button', { name: '查询测试结果', exact: true }).click()
  await expect(page.getByRole('button', { name: '提交一次测试需求' })).toBeVisible()
  expect(calls.some(c => c.command === 'candidate_submit')).toBe(false)
  page.once('dialog', dialog => dialog.accept())
  await page.getByRole('button', { name: '提交一次测试需求' }).click()
  await page.getByRole('button', { name: '查询测试结果', exact: true }).click()
  await expect(page.locator('.candidate-attempt').first()).toContainText('通过')
  const downloadPromise = page.waitForEvent('download')
  await page.getByRole('button', { name: '导出验证报告' }).click()
  expect((await downloadPromise).suggestedFilename()).toBe('candidate_one-report.json')
  await page.screenshot({ path: info.outputPath('candidate-report.png'), fullPage: true })
  await editor.fill((await editor.inputValue()) + '\n# unsaved')
  await expect(page.getByRole('button', { name: '启动测试环境中的任务' })).toBeDisabled()
})

test('unknown candidate submission is query-only and editing does not inherit a pass', async ({ page }) => {
  const { calls, state } = await setup(page); state.unknown = true
  await page.getByLabel('测试环境', { exact: true }).selectOption('sim')
  await page.getByRole('button', { name: '静态检查', exact: true }).click()
  page.on('dialog', dialog => dialog.accept())
  await page.getByRole('button', { name: '启动测试环境中的任务' }).click()
  await page.getByRole('button', { name: '查询测试结果', exact: true }).click()
  await page.getByRole('button', { name: '提交一次测试需求' }).click()
  await expect(page.locator('.candidate-attempt').first()).toContainText('结果待确认')
  await expect(page.getByRole('button', { name: '提交一次测试需求' })).toHaveCount(0)
  expect(calls.filter(c => c.command === 'candidate_submit')).toHaveLength(1)
  const editor = page.getByLabel('候选任务配置')
  await editor.fill((await editor.inputValue()).replace('1.0', '2.0'))
  await page.getByRole('button', { name: '保存为新 revision' }).click()
  await expect(page.locator('.candidate-attempt')).toHaveCount(0)
  await expect(page.getByText('运行测试：未测试。静态检查通过不代表任务执行通过')).toBeVisible()
  await expect(page.getByRole('button', { name: '启动测试环境中的任务' })).toBeDisabled()
})
