import { test, expect, type Page } from '@playwright/test'
import { parse, stringify } from 'yaml'
import { readFileSync } from 'node:fs'
async function ready(page:Page,id='reception'){
 await page.goto('/?example='+id)
 await expect(page.getByTestId('task-workspace-070')).toBeVisible()
 await expect(page.locator('.step070')).not.toHaveCount(0)
}
async function yaml(page:Page){await page.getByRole('button',{name:'YAML',exact:true}).click();return page.getByRole('textbox',{name:'任务 YAML 源码'})}
async function current(page:Page){const text=await (await yaml(page)).inputValue();await page.getByRole('button',{name:'任务图',exact:true}).click();return parse(text)}
const detail=(page:Page)=>page.getByRole('region',{name:'组件放大图'})
async function services(page:Page){await page.getByRole('navigation',{name:'任务构建视图'}).getByRole('button',{name:/^服务/}).click()}
async function sources(page:Page){await page.getByRole('navigation',{name:'任务构建视图'}).getByRole('button',{name:/^数据/}).click()}
async function process(page:Page){await page.getByRole('navigation',{name:'任务构建视图'}).getByRole('button',{name:'流程',exact:true}).click()}
async function chooseTree(page:Page,control:import('@playwright/test').Locator,label:string,value:string){
 await control.getByRole('combobox',{name:label,exact:true}).click()
 await page.getByRole('textbox',{name:label+'搜索',exact:true}).fill(value)
 await page.getByRole('tree',{name:label+'选项',exact:true}).getByRole('treeitem',{name:value,exact:true}).click()
}
const uuidId=/^(task|step|service|source)_[0-9a-f]{8}-[0-9a-f]{4}-4[0-9a-f]{3}-[89ab][0-9a-f]{3}-[0-9a-f]{12}$/
async function createdId(page:Page){const inspector=page.locator('.inspector070');await expect(inspector).toBeVisible();const id=(await inspector.getAttribute('data-entity-id'))!;expect(id).toMatch(uuidId);return id}
async function createNamed(page:Page,name:string){await page.getByRole('textbox',{name:'组件名称',exact:true}).fill(name);await expect(page.getByRole('textbox',{name:'组件 ID',exact:true})).toHaveCount(0);await page.getByRole('button',{name:'创建组件',exact:true}).click();return createdId(page)}
async function newTask(page:Page){await page.getByRole('button',{name:'打开文件菜单'}).click();await page.getByRole('button',{name:'新建任务',exact:true}).click()}

test('overview contains only arbiter and five connected processes, without resource or wait edges',async({page},info)=>{
 await ready(page)
 await expect(page.locator('.step070')).toHaveCount(6)
 await expect(page.locator('.vue-flow__edge')).toHaveCount(5)
 await expect(page.locator('.component-node070')).toHaveCount(0)
 await expect(page.locator('.palette-group070').nth(2).locator('.primitive-item070')).toHaveCount(JSON.parse(readFileSync('src/data/catalog.json','utf8')).specs.length)
 await expect(page.locator('.service-shelf070')).toHaveCount(0)
 await expect(page.locator('.mini070')).toHaveCount(0)
 await page.getByLabel('连线说明',{exact:true}).uncheck()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(5)
 await expect(page.locator('.vue-flow__edge-text')).toHaveCount(0)
 await page.getByLabel('连线说明',{exact:true}).check()
 await page.screenshot({path:info.outputPath('reception-layered-overview.png')})
 expect(await current(page)).toEqual(parse(readFileSync('public/examples/reception.yaml','utf8')))
})

test('display names edit steps and intent groups without changing identifiers',async({page},info)=>{
 await ready(page)
 const drink=page.locator('.step070[data-node-id="drink"]')
 await drink.click()
 const inspector=page.locator('.inspector070')
 const name=inspector.getByRole('textbox',{name:'显示名称',exact:true})
 await expect(name).toHaveValue('饮品服务')
 await name.fill('访客饮品')
 await name.press('Tab')
 await expect(drink).toContainText('访客饮品')
 let task=(await current(page)).tasks[0]
 expect(task.steps.find((s:any)=>s.step_id==='drink')).toMatchObject({name:'访客饮品',on_intent:['drink']})
 await page.getByRole('button',{name:'展开子流程 访客饮品',exact:true}).click()
 await expect(detail(page).locator('header').first()).toContainText('访客饮品')
 const plan=detail(page).locator('.step070[data-node-id="plan"]')
 await plan.click()
 await expect(name).toHaveValue('VLA 饮品规划')
 await name.fill('规划取饮品动作')
 await name.press('Tab')
 await expect(plan).toContainText('规划取饮品动作')
 task=(await current(page)).tasks[0]
 expect(task.steps.find((s:any)=>s.step_id==='drink').steps.find((s:any)=>s.step_id==='plan')).toMatchObject({name:'规划取饮品动作',service:'vla'})
 await page.getByRole('button',{name:'展开子流程 访客饮品',exact:true}).click()
 await plan.click()
 await name.fill('')
 await name.press('Tab')
 await expect(plan.locator('strong')).toContainText('plan')
 task=(await current(page)).tasks[0]
 expect(task.steps.find((s:any)=>s.step_id==='drink').steps.find((s:any)=>s.step_id==='plan').name).toBeUndefined()
 await page.getByRole('button',{name:'展开子流程 访客饮品',exact:true}).click()
 await plan.click()
 await page.screenshot({path:info.outputPath('inspector-display-name.png')})
})

test('service definitions live in a separate view and expand inside the same workspace',async({page},info)=>{
 await ready(page)
 const location=page.url()
 await services(page)
 await expect(page.getByRole('region',{name:'常驻服务目录'})).toBeVisible()
 await expect(page.getByRole('region',{name:'常驻服务目录'}).locator('article')).toHaveCount(7)
 await expect(page.locator('.diagram070-viewport')).toBeHidden()
 await page.getByRole('button',{name:'展开服务 asr',exact:true}).click()
 await expect(detail(page)).toHaveAttribute('data-scope-key','task/service:asr')
 await expect(detail(page).locator('.step070')).toHaveCount(3)
 await expect(detail(page).locator('.scope-dock070.output')).toContainText('text')
 await expect(detail(page).locator('.scope-dock070.input')).toContainText('输入')
 await expect(detail(page).locator('.component-node070.service')).toHaveCount(0)
 await page.screenshot({path:info.outputPath('service-internals.png')})
 expect(page.url()).toBe(location)
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await expect(page.getByRole('region',{name:'常驻服务目录'})).toBeVisible()
 await page.getByRole('button',{name:'展开服务 speaker',exact:true}).click()
 await expect(detail(page).locator('.component-node070.implementation')).toContainText('serve(request, context)')
})

test('arbiter first explains trigger, decision and routes; preparation is optional and finite',async({page},info)=>{
 await ready(page)
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 const contract=page.getByRole('region',{name:'仲裁配置说明'})
 await expect(contract).toBeVisible()
 await expect(detail(page).locator('.vue-flow')).toHaveCount(0)
 await expect(contract.getByRole('heading',{name:'触发输入',exact:true})).toBeVisible()
 await expect(contract.getByRole('heading',{name:'判断器',exact:true})).toBeVisible()
 await expect(contract.locator('.arb070-route')).toHaveCount(5)
 await expect(contract.getByRole('checkbox',{name:/visitor_speech/})).toBeChecked()
 await page.screenshot({path:info.outputPath('arbitration-contract.png')})
 await contract.getByRole('checkbox',{name:/visitor_presence/}).uncheck()
 await contract.getByRole('checkbox',{name:/visitor_presence/}).check()
 await page.getByRole('button',{name:/展开数据准备/}).click()
 await expect(detail(page).locator('.step070')).toHaveCount(2)
 await expect(detail(page).locator('.component-node070.source')).toHaveCount(0)
 await expect(detail(page).locator('.component-node070.implementation')).toHaveCount(0)
 await expect(detail(page).locator('.scope-dock070.output')).toContainText('image')
 await page.getByRole('button',{name:/返回仲裁配置/}).click()
 await expect(contract).toBeVisible()
 const baseline=parse(readFileSync('public/examples/reception.yaml','utf8'))
 expect(await current(page)).toEqual(baseline)
})

test('data view shows producer, scoped sources and exact consumers without drawing cross-layer edges',async({page},info)=>{
 await ready(page)
 await sources(page)
 const speech=page.locator('[data-resource-id="visitor_speech"]')
 await expect(speech).toContainText('触发判断')
 await expect(speech).toContainText('循环等待')
 await expect(speech).toContainText('服务返回结果 · asr')
 const frame=page.locator('[data-resource-id="frame"]')
 await expect(frame).toContainText('按需快照')
 await frame.getByRole('button',{name:'配置数据源 frame',exact:true}).click()
 await expect(page.locator('.inspector070').getByLabel('消费模型')).toHaveValue('snapshot')
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.screenshot({path:info.outputPath('data-contracts.png')})
 await speech.getByRole('button',{name:/触发判断/}).click()
 await expect(page.getByRole('region',{name:'仲裁配置说明'})).toBeVisible()
})

test('child flows expand, nested loops stay local and service calls navigate back to the calling flow',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await expect(detail(page)).toHaveAttribute('data-scope-key','task/step:drink')
 await expect(detail(page).locator('.step070')).toHaveCount(3)
 await expect(detail(page).locator('.step070[data-node-id="choose"]')).toContainText('未满足时等待 visitor_speech 新事件')
 await detail(page).getByRole('button',{name:'展开子流程 确认饮品选择',exact:true}).click()
 await page.getByRole('button',{name:'当前作用域设置',exact:true}).click()
 await expect(page.locator('.inspector070').getByLabel('重复方式')).toHaveValue('until')
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.getByRole('button',{name:'放大图返回上层',exact:true}).click()
 await detail(page).getByRole('button',{name:'查看调用服务 vla',exact:true}).click()
 await expect(detail(page)).toHaveAttribute('data-scope-key','task/service:vla')
 await page.getByRole('button',{name:'放大图返回上层',exact:true}).click()
 await expect(detail(page)).toHaveAttribute('data-scope-key','task/step:drink')
})

test('named inputs and source rename preserve runtime YAML references and scoped consumers',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="plan"] header').click()
 await chooseTree(page,page.locator('.inspector070'),'引用路径','context.intent.slots')
 await page.getByRole('button',{name:'应用请求输入',exact:true}).click()
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await sources(page)
 await page.getByRole('button',{name:'配置数据源 visitor_speech',exact:true}).click()
 await page.locator('.inspector070').getByText('内部标识（自动生成）',{exact:true}).click()
 await page.getByRole('textbox',{name:'组件标识'}).fill('utterances')
 await page.locator('.inspector070').getByRole('button',{name:'更新标识',exact:true}).click()
 const plan=(await current(page)).tasks[0]
 expect(plan.steps[1].steps[1].request.slots).toBe('${context.intent.slots}')
 expect(plan.arbitration.event_sources).toContain('utterances')
 expect(plan.steps[1].steps[0].repeat.wait_for).toBe('utterances')
 expect(JSON.stringify(plan)).not.toContain('position')
})

test('same VLA primitives remain usable in ordinary and service modes',async({page})=>{
 await ready(page,'vla')
 await expect(page.locator('.step070')).toHaveCount(3)
 await page.locator('.step070[data-node-id="infer"] header').click()
 await expect(page.locator('.inspector070').getByLabel('调用方式')).toHaveValue('action')
 await expect(page.locator('.step070[data-node-id="capture"]')).toContainText('front_image')
 await page.getByLabel('当前任务').selectOption('1')
 await page.locator('.step070[data-node-id="grasp"] header').dblclick()
 await detail(page).locator('.step070[data-node-id="infer"] header').click()
 await expect(page.locator('.inspector070').getByLabel('调用方式')).toHaveValue('service')
 await expect(page.locator('.inspector070').getByRole('group',{name:'绑定服务选择',exact:true})).toContainText('policy')
})

test('bottom-up creation defines a service before selecting it for a call step',async({page})=>{
 await ready(page);await newTask(page);await services(page)
 await page.getByRole('button',{name:'新增服务',exact:true}).click()
 await chooseTree(page,page.getByRole('dialog',{name:'创建任务组件'}),'组件原语','R2R.Example.Observation')
 const service=await createNamed(page,'相机服务')
 await expect(page.locator(`[data-resource-id="${service}"]`)).toContainText('相机服务（'+service+'）')
 await process(page)
 await page.locator('.diagram070-options').getByRole('button',{name:'步骤',exact:true}).click()
 await expect(page.getByLabel('调用服务',{exact:true})).toHaveValue(service)
 const step=await createNamed(page,'采集画面')
 await expect(page.locator(`.step070[data-node-id="${step}"]`)).toContainText('采集画面')
 const task=(await current(page)).tasks[0]
 expect(task.id).toMatch(uuidId)
 expect(task.services[service].primitive).toBe('R2R.Example.Observation')
 expect(task.steps[0]).toMatchObject({step_id:step,name:'采集画面',service})
})

test('top-down construction adds an empty intent process then fills its internal steps',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 await page.getByRole('button',{name:'添加处理流程',exact:true}).click()
 await page.getByRole('button',{name:'定义新意图',exact:true}).click()
 await page.getByRole('textbox',{name:'绑定意图手动输入',exact:true}).fill('help')
 const group=await createNamed(page,'咨询帮助')
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await expect(page.locator(`.vue-flow__edge[data-id="intent:${group}"]`)).toHaveCount(1)
 await page.getByRole('button',{name:'展开子流程 咨询帮助',exact:true}).click()
 await page.locator('.diagram070-options').getByRole('button',{name:'步骤',exact:true}).click()
 await page.getByLabel('调用服务',{exact:true}).selectOption('dialogue')
 const step=await createNamed(page,'回答问题')
 await expect(detail(page).locator(`.step070[data-node-id="${step}"]`)).toContainText('回答问题')
 const task=(await current(page)).tasks[0]
 expect(task.steps.at(-1)).toMatchObject({step_id:group,name:'咨询帮助',on_intent:['help']})
 expect(task.steps.at(-1).steps[0].service).toBe('dialogue')
})

test('unused source is explicitly unbound in data view, and never becomes a floating process node',async({page})=>{
 await ready(page);await sources(page)
 await page.getByRole('button',{name:'新增数据源',exact:true}).click()
 const id=await createNamed(page,'环境温度')
 await expect(page.locator(`[data-resource-id="${id}"]`)).toContainText('环境温度（'+id+'）')
 await expect(page.locator(`[data-resource-id="${id}"]`)).toContainText('尚未绑定消费者')
 await process(page)
 await expect(page.locator('.component-node070.source')).toHaveCount(0)
 expect((await current(page)).tasks[0].data_sources[id].name).toBe('环境温度')
})

test('narrow viewport keeps overview, arbitration explanation and data navigation accessible',async({page},info)=>{
 await ready(page)
 await page.setViewportSize({width:740,height:900})
 await page.getByRole('button',{name:'关闭素材栏',exact:true}).click()
 await page.getByRole('button',{name:'适应画布',exact:true}).click()
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 await expect(page.getByRole('region',{name:'仲裁配置说明'})).toBeVisible()
 await page.screenshot({path:info.outputPath('narrow-arbitration.png')})
 expect(await page.evaluate(()=>document.documentElement.scrollWidth<=window.innerWidth)).toBe(true)
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await sources(page)
 await expect(page.locator('[data-resource-id="visitor_speech"]')).toBeVisible()
})

test('palette exposes primitive, service-call and scoped data assets with search',async({page})=>{
 await ready(page)
 const palette=page.getByRole('complementary',{name:'可用素材库'})
 await expect(palette.getByRole('button',{name:'添加服务调用 dialogue',exact:true})).toBeVisible()
 await expect(palette.getByRole('button',{name:'使用数据源 visitor_speech',exact:true})).toHaveCount(1)
 await expect(palette.getByRole('button',{name:'使用数据源 frame',exact:true})).toHaveCount(0)
 await palette.getByLabel('搜索可用素材').fill('visitor_speech')
 await expect(palette.locator('.source-item070')).toHaveCount(1)
 await expect(palette.locator('.service-call-item070')).toHaveCount(0)
 await palette.getByLabel('搜索可用素材').fill('')
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 await expect(palette.getByRole('button',{name:'使用数据源 frame',exact:true})).toHaveCount(1)
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await expect(palette.getByRole('button',{name:'使用数据源 frame',exact:true})).toHaveCount(0)
})

test('service palette adds a reference to the existing instance and supports drag',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 const palette=page.getByRole('complementary',{name:'可用素材库'})
 await palette.getByRole('button',{name:'添加服务调用 dialogue',exact:true}).click()
 await expect(page.getByLabel('调用服务',{exact:true})).toHaveValue('dialogue')
 await page.getByRole('button',{name:'创建组件',exact:true}).click()
 const first=await createdId(page)
 await expect(detail(page).locator(`.step070[data-node-id="${first}"]`)).toHaveCount(1)
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 const payload=await page.evaluateHandle(()=>{const d=new DataTransfer();d.setData('application/r2r-service-call','dialogue');return d})
 await page.locator('.diagram070-viewport').dispatchEvent('drop',{dataTransfer:payload})
 await expect(page.getByRole('textbox',{name:'组件 ID'})).toHaveCount(0)
 await page.getByRole('button',{name:'创建组件',exact:true}).click()
 const task=(await current(page)).tasks[0]
 expect(Object.keys(task.services)).toHaveLength(7)
 expect(task.steps[1].steps.at(-1).service).toBe('dialogue')
 expect(task.steps[1].steps.at(-1).step_id).not.toBe(first)
})

test('source palette binds one input without adding a floating node or replacing other fields',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="plan"] header').click()
 await page.getByRole('complementary',{name:'可用素材库'}).getByRole('button',{name:'使用数据源 visitor_speech',exact:true}).click()
 await page.getByLabel('数据源目标字段',{exact:true}).selectOption('goal')
 await page.getByLabel('数据源字段',{exact:true}).selectOption('text')
 await page.getByRole('button',{name:'绑定到步骤输入',exact:true}).click()
 const task=(await current(page)).tasks[0]
 expect(task.steps[1].steps[1].request.goal).toEqual({from:'sources.visitor_speech.data.text'})
 expect(task.steps[1].steps[1].request.slots).toEqual({from:'context.intent.slots'})
 expect(task.steps[1].steps).toHaveLength(3)
 await expect(page.locator('.component-node070.source')).toHaveCount(0)
})

test('source palette subscribes to arbiter and workflow never projects context as bypass execution',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await expect(detail(page).locator('.vue-flow__edge[data-id="context:@entry:plan"]')).toHaveCount(0)
 await expect(detail(page).locator('.step070[data-node-id="plan"]')).toContainText('当前意图参数')
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 await page.getByRole('complementary',{name:'可用素材库'}).getByRole('button',{name:'使用数据源 frame',exact:true}).click()
 await page.getByRole('button',{name:'订阅为仲裁触发事件',exact:true}).click()
 expect((await current(page)).tasks[0].arbitration.event_sources).toContain('frame')
})

test('mock dialogue and VLA services expand to executable finite graphs',async({page})=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'展开服务 dialogue',exact:true}).click()
 await expect(detail(page).locator('.step070')).toHaveCount(2)
 await expect(detail(page).locator('.step070[data-node-id="respond"]')).toContainText('R2R.Mock.Reception.Dialogue')
 await expect(detail(page).locator('.vue-flow__edge[data-id="ref:respond:speak:0"]')).toHaveCount(1)
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await page.getByRole('button',{name:'展开服务 vla',exact:true}).click()
 await expect(detail(page).locator('.step070')).toHaveCount(3)
 await expect(detail(page).locator('.scope-dock070.output')).toContainText('command')
 await expect(detail(page).locator('.vue-flow__edge[data-id="ref:joints:infer:0"]')).toHaveCount(1)
})


test('inspector explains loop completion, service contracts and published source results',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await expect(detail(page).locator('.vue-flow__edge-text')).not.toContainText(['子流程边界'])
 await detail(page).locator('.step070[data-node-id="choose"] header').click()
 await expect(page.locator('.inspector070')).toContainText('这是一个重复组')
 await expect(page.locator('.inspector070').getByRole('combobox',{name:'完成条件',exact:true})).toHaveText('等待访客回答（ask）.result.ready')
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await services(page)
 await page.getByRole('button',{name:'配置服务 speaker',exact:true}).click()
 await expect(page.locator('.inspector070')).toContainText('原语服务：启动时')
 await expect(page.locator('.inspector070')).toContainText('返回通道（原语声明）')
 await expect(page.locator('.inspector070')).toContainText('spoken · bool')
 await expect(page.locator('.inspector070').getByRole('button',{name:'应用初始化参数',exact:true})).toBeVisible()
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.getByRole('button',{name:'配置服务 dialogue',exact:true}).click()
 await expect(page.locator('.inspector070').getByLabel('事件触发源')).toBeVisible()
 await expect(page.locator('.inspector070').getByRole('button',{name:'应用返回通道',exact:true})).toBeVisible()
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await sources(page)
 await page.getByRole('button',{name:'配置数据源 visitor_speech',exact:true}).click()
 await expect(page.locator('.inspector070').getByLabel('结果发布服务')).toHaveValue('asr')
 await expect(page.locator('.inspector070')).toContainText('asr 返回的 text 写入 visitor_speech')
})

test('output channel drag creates an input reference in the service DAG',async({page},info)=>{
 await ready(page)
 await services(page)
 await page.getByRole('button',{name:'展开服务 vla',exact:true}).click()
 const start=detail(page).locator('.step070[data-node-id="capture"] [data-handleid="result:sample_id"]')
 const end=detail(page).locator('.step070[data-node-id="infer"] [data-handleid="in"]')
 await expect(start).toBeVisible()
 // Wait for the 180ms fit animation and its scheduled frames before pointer coordinates.
 await page.waitForTimeout(350)
 const a=await start.boundingBox(),b=await end.boundingBox()
 if(!a||!b)throw new Error('missing channel handles')
 await page.mouse.move(a.x+a.width/2,a.y+a.height/2)
 await page.mouse.down()
 await page.mouse.move(b.x+b.width/2,b.y+b.height/2,{steps:12})
 await page.mouse.up()
 await expect(page.getByRole('form',{name:'连接输出到输入'})).toBeVisible()
 await page.getByLabel('目标输入字段',{exact:true}).selectOption('sample_id')
 await page.getByRole('button',{name:'建立数据连接',exact:true}).click()
 await expect(page.getByRole('form',{name:'连接输出到输入'})).toHaveCount(0)
 await detail(page).locator('.step070[data-node-id="infer"] header').click()
 await expect(page.locator('.binding070-hints').last()).toContainText('goal')
 await page.screenshot({path:info.outputPath('service-dag-input-contract.png')})
 const task=(await current(page)).tasks[0]
 expect(task.services.vla.steps[2].params.sample_id).toBe('${steps.capture.result.sample_id}')
 expect(task.services.vla.steps.some((s:any)=>s.step_id==='sample')).toBe(false)
 expect(task.services.vla.steps[2].depends_on).toBeUndefined()
})


test('data and control visibility preserve parallel VLA dependencies and exported YAML',async({page})=>{
 await ready(page)
 const before=await current(page)
 await services(page)
 await page.getByRole('button',{name:'展开服务 vla',exact:true}).click()
 const graph=detail(page)
 await expect(graph.locator('.step070')).toHaveCount(3)
 await expect(graph.locator('.vue-flow__edge[data-id^="ref:capture:joints"]')).toHaveCount(0)
 await expect(graph.locator('.vue-flow__edge[data-id^="ref:capture:infer"]')).toHaveCount(3)
 await expect(graph.locator('.vue-flow__edge[data-id^="ref:joints:infer"]')).toHaveCount(1)
 await page.getByLabel('数据流',{exact:true}).uncheck()
 await expect(graph.locator('.vue-flow__edge[data-id^="ref:"]')).toHaveCount(0)
 await expect(graph.locator('.step070')).toHaveCount(3)
 await page.getByLabel('数据流',{exact:true}).check()
 await page.getByLabel('控制流',{exact:true}).uncheck()
 await expect(graph.locator('.vue-flow__edge[data-id^="entry:"]')).toHaveCount(0)
 await expect(graph.locator('.vue-flow__edge[data-id^="ref:joints:infer"]')).toHaveCount(1)
 expect(await current(page)).toEqual(before)
})

test('formal request inputs expose typed fields and preserve source bindings',async({page},info)=>{
 await ready(page)
 await services(page)
 await page.getByRole('button',{name:'展开服务 asr',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="recognize"] header').click()
 const inspector=page.locator('.inspector070')
 await expect(inspector).toContainText('输入已声明类型、必填项与默认值')
 await inspector.getByRole('button',{name:'report_path · string',exact:true}).click()
 await inspector.getByRole('textbox',{name:'report_path 固定值',exact:true}).fill('/tmp/studio-init.log')
 await inspector.getByRole('button',{name:'应用初始化参数',exact:true}).click()
 await inspector.getByRole('button',{name:'delay_ms · integer',exact:true}).click()
 await inspector.getByRole('button',{name:'fail · boolean',exact:true}).click()
 await inspector.getByLabel('delay_ms 固定值',{exact:true}).fill('25')
 await inspector.getByLabel('fail 固定值',{exact:true}).selectOption('false')
 await inspector.getByRole('button',{name:'应用请求输入',exact:true}).click()
 await page.screenshot({path:info.outputPath('request-contract-typed-inputs.png')})
 const plan=(await current(page)).tasks[0]
 const request=plan.services.asr.steps.find((s:any)=>s.step_id==='recognize').params
 expect(request.audio).toBe('${steps.preprocess.result.audio}')
 expect(request.delay_ms).toBe(25)
 expect(request.fail).toBe(false)
 expect(plan.services.asr.steps.find((s:any)=>s.step_id==='recognize').params.report_path).toBe('/tmp/studio-init.log')
})

test('legacy task migration preserves the visible chain and supports undo',async({page},info)=>{
 await ready(page)
 const editor=await yaml(page)
 await editor.fill(`# migration comment
tasks:
  - id: legacy
    arbitration: {primitive: R2R.Example.ReceptionArbiter}
    steps:
      - step_id: run
        on_intent: [run]
        steps:
          - step_id: before
            action: R2R.Mock.Reception.Text
            params: {text: hello}
          - step_id: group
            steps:
              - step_id: work
                action: R2R.Mock.Reception.Text
                params: {text: inside}
          - step_id: after
            action: R2R.Mock.Reception.Text
            params: {text: after}
`)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await page.getByRole('button',{name:'任务图',exact:true}).click()
 await page.getByRole('button',{name:'当前作用域设置',exact:true}).click()
 await page.getByRole('button',{name:'升级并保留原顺序',exact:true}).click()
 await expect(page.locator('.inspector070')).toContainText('独立步骤并行')
 const upgraded=(await current(page)).tasks[0]
 expect(upgraded.graph_version).toBe(2)
 expect(upgraded.steps[0].steps[1].depends_on).toEqual(['before.__settled__'])
 expect(upgraded.steps[0].steps[2].depends_on).toEqual(['group.__settled__'])
 await page.getByRole('button',{name:'撤销',exact:true}).click()
 expect((await current(page)).tasks[0].graph_version).toBeUndefined()
 await page.getByRole('button',{name:'重做',exact:true}).click()
 expect((await current(page)).tasks[0].graph_version).toBe(2)
 await page.screenshot({path:info.outputPath('graph-v2-migration.png')})
})

test('v2 named group inputs and outputs appear on the graph and retain typed edges',async({page},info)=>{
 await ready(page)
 const editor=await yaml(page)
 await editor.fill(`tasks:
  - id: named_group
    graph_version: 2
    steps:
      - step_id: seed
        action: R2R.Mock.Reception.Text
        params: {text: hello}
      - step_id: group
        context:
          text: {from: steps.seed.result.text}
        result:
          text: {from: steps.work.result.text}
        steps:
          - step_id: work
            action: R2R.Mock.Reception.Text
            params:
              text: {from: context.text}
      - step_id: consume
        action: R2R.Mock.Reception.Text
        params:
          text: {from: steps.group.result.text}
`)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await page.getByRole('button',{name:'任务图',exact:true}).click()
 const group=page.locator('.step070[data-node-id="group"]')
 await expect(group.locator('[data-handleid="input:context.text"]')).toBeVisible()
 await expect(group.locator('[data-handleid="result:text"]')).toBeVisible()
 await expect(page.locator('.vue-flow__edge[data-id^="ref:"]')).toHaveCount(2)
 await group.locator('header').click()
 await expect(page.locator('.inspector070')).toContainText('流程输入')
 await expect(page.locator('.inspector070')).toContainText('返回通道')
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.screenshot({path:info.outputPath('graph-v2-named-group.png')})
})


test('primitive service configures event requests and publication without a wrapper graph',async({page},info)=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'新增服务',exact:true}).click()
 await page.getByRole('textbox',{name:'组件名称'}).fill('语音识别')
 await chooseTree(page,page.getByRole('dialog',{name:'创建任务组件'}),'组件原语','R2R.Mock.Reception.ASR')
 await page.getByRole('button',{name:'创建组件',exact:true}).click()
 const recognizer=await createdId(page)
 const inspector=page.locator('.inspector070')
 await expect(inspector.getByLabel('事件触发源',{exact:true})).toBeVisible()
 await inspector.getByLabel('事件触发源',{exact:true}).selectOption('audio_segments')
 await inspector.getByRole('button',{name:'audio · object *',exact:true}).click()
 await inspector.getByLabel('输入方式',{exact:true}).selectOption('from')
 await inspector.getByRole('button',{name:'手动输入路径',exact:true}).click()
 await inspector.getByLabel('引用路径手动输入',{exact:true}).fill('event.data.audio')
 await inspector.getByRole('button',{name:'应用事件请求',exact:true}).click()
 await inspector.getByLabel('结果发布到',{exact:true}).selectOption('visitor_speech')
 await page.screenshot({path:info.outputPath('primitive-service-trigger.png')})
 const task=(await current(page)).tasks[0]
 expect(task.services[recognizer].primitive).toBe('R2R.Mock.Reception.ASR')
 expect(task.services[recognizer].steps).toBeUndefined()
 expect(task.services[recognizer].on_event).toEqual({trigger:'audio_segments',request:{audio:'${event.data.audio}'}})
 expect(task.services[recognizer].publish).toEqual({source:'visitor_speech'})
 await sources(page)
 await page.getByRole('button',{name:'配置数据源 visitor_speech',exact:true}).click()
 await expect(inspector.getByLabel('结果发布服务',{exact:true})).toHaveValue(recognizer)
 await inspector.getByLabel('结果发布服务',{exact:true}).selectOption('asr')
 const changed=(await current(page)).tasks[0]
 expect(changed.services[recognizer].publish).toBeUndefined()
 expect(changed.data_sources.visitor_speech.producer).toEqual({service:'asr'})
})

test('inspector narrows references by category, owner and channel and explains request parameters',async({page},info)=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="plan"] header').click()
 const inspector=page.locator('.inspector070'),binding=inspector.locator('.binding070').filter({has:page.getByRole('button',{name:'应用请求输入',exact:true})})
 await expect(binding).toContainText('本次动作的目标')
 await expect(binding).toContainText('目标相关的动态参数')
 await expect(binding).not.toContainText('可用字段')
 // One existing reference is the slots object; other fields remain fixed values.
 await chooseTree(page,inspector,'引用路径','steps.choose.result.value')
 await expect(inspector.getByRole('combobox',{name:'引用路径',exact:true})).toHaveText('确认饮品选择（choose）.result.value')
 await expect(inspector.locator('.reference-picker070 select')).toHaveCount(0)
 await inspector.getByRole('button',{name:'应用请求输入',exact:true}).click()
 const bounds=await binding.locator('.reference-picker070').evaluateAll(elements=>elements.map(element=>({width:element.getBoundingClientRect().width,parentWidth:element.parentElement!.getBoundingClientRect().width,display:getComputedStyle(element).display})))
 expect(bounds.every(b=>b.width<=b.parentWidth&&b.display==='grid')).toBe(true)
 await page.screenshot({path:info.outputPath('inspector-layered-inputs.png')})
 expect((await current(page)).tasks[0].steps[1].steps[1].request.slots).toBe('${steps.choose.result.value}')
})

test('adding a call leaves its wires empty and control connections are authored by the user',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await page.getByRole('button',{name:'添加服务调用 camera',exact:true}).click()
 await page.getByRole('button',{name:'创建组件',exact:true}).click()
 const id=await createdId(page)
 const node=detail(page).locator(`.step070[data-node-id="${id}"]`)
 await expect(node).toBeVisible()
 await expect(detail(page).locator('.vue-flow__edge').filter({has:page.locator(`[data-target="${id}"]`)})).toHaveCount(0)
 expect(await detail(page).locator('.vue-flow__edge').evaluateAll((edges,id)=>edges.filter(e=>e.getAttribute('data-id')?.includes(id)).map(e=>e.getAttribute('data-id')),id)).toEqual([])
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 const start=detail(page).locator('.step070[data-node-id="plan"] [data-handleid="out"]'),end=node.locator('[data-handleid="in"]')
 await page.waitForTimeout(350)
 const a=(await start.boundingBox())!,b=(await end.boundingBox())!
 await page.mouse.move(a.x+a.width/2,a.y+a.height/2);await page.mouse.down()
 await page.mouse.move(b.x+b.width/2,b.y+b.height/2,{steps:12});await page.mouse.up()
 await expect(detail(page).locator(`.vue-flow__edge[data-id="dep:plan:${id}"]`)).toHaveCount(1)
 const task=(await current(page)).tasks[0]
 expect(task.steps[1].steps.at(-1).depends_on).toEqual(['plan'])
 expect(task.steps[1].steps.at(-1).request).toEqual({})
})

test('signals and placement use structured forms and keep unrelated component fields',async({page},info)=>{
 await ready(page,'vla')
 await page.locator('.step070[data-node-id="infer"] header').click()
 const inspector=page.locator('.inspector070')
 await inspector.getByText('信号条件',{exact:true}).click()
 await inspector.getByRole('button',{name:'添加启动条件',exact:true}).click()
 await inspector.getByLabel('信号逻辑',{exact:true}).selectOption('or')
 const signals=inspector.locator('.signal-child070')
 for(const [i,port] of ['__success__','__failure__'].entries()){
  await chooseTree(page,signals.nth(i),'信号来源','capture.'+port)
 }
 await inspector.getByRole('button',{name:'应用信号条件',exact:true}).click()
 await inspector.getByText('Worker 放置与 CPU',{exact:true}).click()
 await inspector.getByRole('button',{name:'添加节点约束',exact:true}).click()
 await inspector.getByLabel('节点属性',{exact:true}).selectOption('type')
 await inspector.getByLabel('节点属性值',{exact:true}).fill('Humanoid')
 await inspector.getByRole('button',{name:'应用节点约束',exact:true}).click()
 const cpu=inspector.getByRole('region',{name:'CPU 核心白名单',exact:true})
 for(const value of ['2','3']){await cpu.getByRole('button',{name:'补充 CPU 核心编号',exact:true}).click();await cpu.getByLabel('新增CPU 核心白名单',{exact:true}).fill(value);await cpu.getByRole('button',{name:'添加',exact:true}).click()}
 await expect(inspector.getByRole('textbox',{name:'组件 YAML',exact:true})).toHaveCount(0)
 await page.screenshot({path:info.outputPath('inspector-signal-placement.png')})
 const infer=(await current(page)).tasks[0].steps.find((s:any)=>s.step_id==='infer')
 expect(infer.waits.start).toEqual({or:['capture.__success__','capture.__failure__']})
 expect(infer.requirements).toEqual({type:'Humanoid'})
 expect(infer.cpu_cores).toEqual([2,3])
 expect(infer.params).toBeDefined()
})

test('intent subprocess exposes named inputs and public outputs in the same inspector as ordinary groups',async({page},info)=>{
 await ready(page)
 await page.locator('.step070[data-node-id="company_intro"] header').click()
 const inspector=page.locator('.inspector070')
 await expect(inspector).toContainText('流程输入')
 await expect(inspector).toContainText('返回通道')
 await expect(inspector).toContainText('event.data.result.通道名')
 const outputs=inspector.locator('.binding070').filter({has:page.getByRole('button',{name:'应用返回通道',exact:true})})
 await chooseTree(page,outputs,'引用路径','steps.speak.result.spoken')
 await outputs.getByRole('button',{name:'应用返回通道',exact:true}).click()
 await page.screenshot({path:info.outputPath('inspector-subprocess-contract.png')})
 expect((await current(page)).tasks[0].steps[2].result.spoken).toBe('${steps.speak.result.spoken}')
})

test('composite service input definitions update the parameter controls of every call',async({page},info)=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'配置服务 vla',exact:true}).click()
 const inspector=page.locator('.inspector070')
 await inspector.getByText('输入接口定义 · 2 个字段',{exact:true}).click()
 const field=inspector.locator('.contract-field070').first()
 await field.getByLabel('接口字段说明',{exact:true}).fill('动作目标：填写开门或取饮品')
 await field.getByLabel('接口字段必填',{exact:true}).check()
 await inspector.getByRole('button',{name:'应用输入接口',exact:true}).click()
 await expect(inspector.getByLabel('接口字段必填',{exact:true}).first()).toBeChecked()
 await page.screenshot({path:info.outputPath('inspector-service-contract.png')})
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click();await process(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="plan"] header').click()
 await expect(inspector).toContainText('动作目标：填写开门或取饮品')
 await expect(inspector.getByRole('button',{name:'goal · string *',exact:true})).toBeVisible()
 const task=(await current(page)).tasks[0]
 expect(task.services.vla.request_schema.required).toEqual(['goal'])
 expect(task.services.vla.request_schema.properties.slots.type).toBe('object')
 expect(task.services.vla.steps).toHaveLength(3)
})

test('scope input ports create field bindings without adding activation dependencies',async({page})=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'展开服务 asr',exact:true}).click()
 await page.getByRole('button',{name:'添加服务调用 camera',exact:true}).click()
 await page.getByRole('button',{name:'创建组件',exact:true}).click()
 const id=await createdId(page)
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.waitForTimeout(350)
 await detail(page).locator('.vue-flow__controls-zoomin').click()
 await page.waitForTimeout(300)
 const a=(await detail(page).locator('.scope-dock070.input [data-handleid="reference:request.audio"]').boundingBox())!
 const b=(await detail(page).locator(`.step070[data-node-id="${id}"] [data-handleid="in"]`).boundingBox())!
 await page.mouse.move(a.x+a.width/2,a.y+a.height/2);await page.mouse.down()
 await page.mouse.move(b.x+b.width/2,b.y+b.height/2,{steps:12});await page.mouse.up()
 const form=page.getByRole('form',{name:'连接输出到输入'})
 await expect(form).toBeVisible()
 await form.getByLabel('目标输入字段',{exact:true}).selectOption('image')
 await form.getByRole('button',{name:'建立数据连接',exact:true}).click()
 const task=(await current(page)).tasks[0],call=task.services.asr.steps.at(-1)
 expect(call.request.image).toBe('${request.audio}')
 expect(call.depends_on).toBeUndefined()
})

test('one tree dropdown expands a complete result path and supports keyboard selection',async({page},info)=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="choose"] header').click()
 const control=page.locator('.inspector070').getByRole('combobox',{name:'完成条件',exact:true})
 await expect(control).toHaveText('等待访客回答（ask）.result.ready')
 await control.click()
 const tree=page.getByRole('tree',{name:'完成条件选项',exact:true})
 await expect(tree.getByRole('treeitem',{name:'steps.ask.result.ready',exact:true})).toHaveAttribute('aria-selected','true')
 await expect(tree.getByRole('treeitem',{name:'steps.ask.result.ready',exact:true})).toHaveAttribute('aria-level','4')
 await tree.getByRole('button',{name:'收起 等待访客回答（ask）',exact:true}).click()
 await expect(tree.getByRole('treeitem',{name:'steps.ask.result.ready',exact:true})).toHaveCount(0)
 await tree.getByRole('button',{name:'展开 等待访客回答（ask）',exact:true}).click()
 await expect(tree.getByRole('treeitem',{name:'steps.ask.result.ready',exact:true})).toBeVisible()
 await page.screenshot({path:info.outputPath('single-reference-tree.png')})
 const search=page.getByRole('textbox',{name:'完成条件搜索',exact:true})
 await search.fill('ask.result.ready')
 await search.press('ArrowDown');await tree.press('End');await tree.press('Enter')
 await expect(tree).toHaveCount(0)
 await expect(control).toBeFocused()
 await expect(control).toHaveText('等待访客回答（ask）.result.ready')
 await control.press('ArrowDown')
 await expect(page.getByRole('tree',{name:'完成条件选项',exact:true})).toBeVisible()
 await page.getByRole('textbox',{name:'完成条件搜索',exact:true}).press('Escape')
 await expect(control).toHaveAttribute('aria-expanded','false')
 expect((await current(page)).tasks[0].steps[1].steps[0].repeat.until.from).toBe('steps.ask.result.ready')
})

test('tree popup stays inside a narrow viewport and search empty state preserves the current value',async({page},info)=>{
 await ready(page)
 await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="choose"] header').click()
 await page.setViewportSize({width:700,height:720})
 const control=page.locator('.inspector070').getByRole('combobox',{name:'完成条件',exact:true})
 await control.click()
 const popup=page.locator('.reference-tree070-popup')
 const bounds=(await popup.boundingBox())!
 expect(bounds.x).toBeGreaterThanOrEqual(0);expect(bounds.y).toBeGreaterThanOrEqual(0)
 expect(bounds.x+bounds.width).toBeLessThanOrEqual(700);expect(bounds.y+bounds.height).toBeLessThanOrEqual(720)
 await page.screenshot({path:info.outputPath('single-reference-tree-narrow.png')})
 await page.getByRole('textbox',{name:'完成条件搜索',exact:true}).fill('missing-channel-xyz')
 await expect(popup).toContainText('没有匹配项')
 await page.locator('.inspector070>header').click()
 await expect(popup).toHaveCount(0)
 await expect(control).toHaveText('等待访客回答（ask）.result.ready')
})

test('tree dropdown can select an object that also has child fields',async({page})=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'展开服务 asr',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="recognize"] header').click()
 const inspector=page.locator('.inspector070')
 await chooseTree(page,inspector,'引用路径','steps.preprocess.result')
 await expect(inspector.getByRole('combobox',{name:'引用路径',exact:true})).toHaveText('音频预处理（preprocess）.result')
 await inspector.getByRole('button',{name:'应用请求输入',exact:true}).click()
 expect((await current(page)).tasks[0].services.asr.steps[2].params.audio).toBe('${steps.preprocess.result}')
})

test('renaming a service preserves publication selections and named source references',async({page},info)=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'配置服务 asr',exact:true}).click()
 const inspector=page.locator('.inspector070')
 await inspector.getByRole('textbox',{name:'显示名称',exact:true}).fill('访客语音识别');await inspector.getByRole('textbox',{name:'显示名称',exact:true}).press('Tab')
 await sources(page)
 await page.getByRole('button',{name:'配置数据源 visitor_speech',exact:true}).click()
 await expect(inspector.getByLabel('结果发布服务',{exact:true})).toHaveValue('asr')
 await expect(inspector.getByLabel('结果发布服务',{exact:true}).locator('option:checked')).toHaveText('访客语音识别（asr）')
 await inspector.getByRole('textbox',{name:'显示名称',exact:true}).fill('访客话语');await inspector.getByRole('textbox',{name:'显示名称',exact:true}).press('Tab')
 await process(page);await page.getByRole('button',{name:'展开子流程 饮品服务',exact:true}).click()
 await detail(page).locator('.step070[data-node-id="plan"] header').click()
 const picker=inspector.getByRole('combobox',{name:'引用路径',exact:true})
 await picker.click();await page.getByRole('textbox',{name:'引用路径搜索',exact:true}).fill('访客话语')
 const tree=page.getByRole('tree',{name:'引用路径选项',exact:true})
 await expect(tree).toContainText('访客话语（visitor_speech）')
 await page.screenshot({path:info.outputPath('named-reference-source.png')})
 await tree.getByRole('treeitem',{name:'data_sources.visitor_speech.text',exact:true}).click()
 await expect(picker).toHaveText('访客话语（visitor_speech）.text')
 const task=(await current(page)).tasks[0]
 expect(task.data_sources.visitor_speech.producer.service).toBe('asr')
 expect(task.services.asr.name).toBe('访客语音识别')
})

test('new composite services, groups and duplicated names keep unique stable UUIDs',async({page},info)=>{
 await ready(page);await newTask(page);await services(page)
 await page.getByRole('button',{name:'新增组合服务',exact:true}).click()
 const service=await createNamed(page,'语音处理')
 await page.getByRole('button',{name:'展开服务 '+service,exact:true}).click()
 const detailScope=detail(page)
 await page.locator('.diagram070-options').getByRole('button',{name:'步骤',exact:true}).click()
 await page.getByLabel('调用方式',{exact:true}).selectOption('action')
 await chooseTree(page,page.getByRole('dialog',{name:'创建任务组件'}),'组件原语','R2R.Mock.Reception.Text')
 const first=await createNamed(page,'说话')
 await page.locator('.diagram070-options').getByRole('button',{name:'步骤',exact:true}).click()
 await page.getByLabel('调用方式',{exact:true}).selectOption('action')
 await chooseTree(page,page.getByRole('dialog',{name:'创建任务组件'}),'组件原语','R2R.Mock.Reception.Text')
 const second=await createNamed(page,'说话')
 expect(second).not.toBe(first)
 const inspector=page.locator('.inspector070')
 await inspector.getByRole('button',{name:'text · string',exact:true}).click()
 await inspector.getByLabel('输入方式',{exact:true}).selectOption('from')
 await inspector.getByRole('combobox',{name:'引用路径',exact:true}).click()
 await page.getByRole('textbox',{name:'引用路径搜索',exact:true}).fill('说话')
 const tree=page.getByRole('tree',{name:'引用路径选项',exact:true})
 await expect(tree).toContainText('说话（'+first+'）')
 await page.screenshot({path:info.outputPath('uuid-reference.png')})
 await tree.getByRole('treeitem',{name:`steps.${first}.result.text`,exact:true}).click()
 await inspector.getByRole('button',{name:'应用请求输入',exact:true}).click()
 await expect(detailScope.locator(`.vue-flow__edge[data-id="ref:${first}:${second}:0"]`)).toHaveCount(1)
 const task=(await current(page)).tasks[0]
 expect(task.services[service].steps[1].params.text).toBe(`\${steps.${first}.result.text}`)
 await page.getByRole('button',{name:'撤销',exact:true}).click();await page.getByRole('button',{name:'重做',exact:true}).click()
 expect((await current(page)).tasks[0].services[service].steps[1].step_id).toBe(second)
 await process(page)
 await page.locator('.diagram070-options').getByRole('button',{name:'新增步骤组',exact:true}).click()
 const group=await createNamed(page,'接待阶段')
 expect((await current(page)).tasks[0].steps[0]).toMatchObject({step_id:group,name:'接待阶段',steps:[]})
})

test('scope docks remain attached while zooming and panning and do not change YAML',async({page},info)=>{
 await ready(page);const before=await current(page);await services(page)
 await page.getByRole('button',{name:'展开服务 vla',exact:true}).click()
 const graph=detail(page),input=graph.getByRole('region',{name:'输入 Dock',exact:true}),output=graph.getByRole('region',{name:'输出 Dock',exact:true})
 await expect(input).toBeVisible();await expect(output).toBeVisible()
 await expect(input).toContainText('goal');await expect(output).toContainText('command')
 await page.waitForTimeout(250)
 const a=(await input.boundingBox())!,b=(await output.boundingBox())!
 await graph.locator('.vue-flow__controls-zoomin').click()
 await page.waitForTimeout(300)
 const viewport=(await graph.locator('.detail-canvas070').boundingBox())!
 await page.mouse.move(viewport.x+viewport.width/2,viewport.y+viewport.height-55)
 await page.mouse.down();await page.mouse.move(viewport.x+viewport.width/2+45,viewport.y+viewport.height-80,{steps:8});await page.mouse.up()
 await expect.poll(async()=>Math.abs((await input.boundingBox())!.x-a.x)).toBeLessThan(1)
 const moved=(await output.boundingBox())!
 expect(Math.abs(moved.x-b.x)).toBeLessThan(1);expect(Math.abs(moved.width-b.width)).toBeLessThan(1)
 await page.screenshot({path:info.outputPath('scope-docks-vla.png')})
 expect(await current(page)).toEqual(before)
})

test('dock input contracts and explicitly exported outputs update from internal definitions',async({page})=>{
 await ready(page);await services(page)
 await page.getByRole('button',{name:'展开服务 vla',exact:true}).click()
 await detail(page).getByRole('button',{name:'配置输入',exact:true}).first().click()
 const inspector=page.locator('.inspector070')
 await expect(inspector.getByRole('region',{name:'输入接口配置'})).toBeVisible()
 await inspector.getByText('输入接口定义 · 2 个字段',{exact:true}).click()
 await inspector.getByRole('button',{name:'添加接口字段',exact:true}).click()
 const field=inspector.locator('.contract-field070').last()
 await field.getByLabel('接口字段名',{exact:true}).fill('temperature')
 await field.getByLabel('接口字段类型',{exact:true}).selectOption('number')
 await inspector.getByRole('button',{name:'应用输入接口',exact:true}).click()
 await expect(detail(page).getByRole('region',{name:'输入 Dock'})).toContainText('temperature')
 await detail(page).getByRole('button',{name:'配置输出',exact:true}).click()
 const exportButton=inspector.getByRole('button',{name:'导出 获取三路相机画面（capture） · front_image',exact:true})
 await exportButton.click();await expect(exportButton).toBeDisabled()
 await expect(detail(page).getByRole('region',{name:'输出 Dock'})).toContainText('front_image')
 const task=(await current(page)).tasks[0]
 expect(task.services.vla.request_schema.properties.temperature.type).toBe('number')
 expect(task.services.vla.result.front_image).toEqual({from:'steps.capture.result.front_image'})
 expect(task.services.vla.result.left_wrist_image).toBeUndefined()
})

test('empty subprocess always has configurable docks and accepts named input and constant output',async({page},info)=>{
 await ready(page)
 const editor=await yaml(page)
 await editor.fill('tasks:\n- id: dock_demo\n  graph_version: 2\n  steps:\n  - step_id: group\n    name: 空流程\n    steps: []\n')
 await page.getByRole('button',{name:'应用到画布',exact:true}).click();await page.getByRole('button',{name:'任务图',exact:true}).click()
 await page.getByRole('button',{name:'展开子流程 空流程',exact:true}).click()
 const graph=detail(page),inspector=page.locator('.inspector070')
 await expect(graph.getByRole('region',{name:'输入 Dock'})).toContainText('尚未定义输入')
 await expect(graph.getByRole('region',{name:'输出 Dock'})).toContainText('尚未定义输出')
 await graph.getByRole('button',{name:'配置输入',exact:true}).first().click()
 const mapping=inspector.locator('.binding070')
 await mapping.getByRole('button',{name:'添加输入字段',exact:true}).click()
 await mapping.getByLabel('输入字段名',{exact:true}).fill('greeting')
 await mapping.getByLabel('固定值 YAML',{exact:true}).fill('hello')
 await mapping.getByRole('button',{name:'应用流程输入',exact:true}).click()
 await expect(graph.getByRole('region',{name:'输入 Dock'})).toContainText('greeting')
 await graph.getByRole('button',{name:'配置输出',exact:true}).click()
 await mapping.getByRole('button',{name:'添加输出通道',exact:true}).click()
 await mapping.getByLabel('输出通道名',{exact:true}).fill('ready')
 await mapping.getByLabel('固定值 YAML',{exact:true}).fill('true')
 await mapping.getByRole('button',{name:'应用返回通道',exact:true}).click()
 await expect(graph.getByRole('region',{name:'输出 Dock'})).toContainText('ready')
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.screenshot({path:info.outputPath('scope-docks-empty.png')})
 const task=(await current(page)).tasks[0]
 expect(task.steps[0].context).toEqual({greeting:'hello'});expect(task.steps[0].result).toEqual({ready:true})
 expect(task.steps[0].steps).toEqual([])
})

test('internal output can bind to a fixed output dock channel after zooming',async({page})=>{
 await ready(page)
 const editor=await yaml(page)
 await editor.fill(`tasks:
- id: dock_wiring
  graph_version: 2
  steps:
  - step_id: group
    name: 欢迎语
    steps:
    - step_id: first
      name: 第一种欢迎语
      action: R2R.Mock.Reception.Text
      params: {text: hello}
    - step_id: second
      name: 第二种欢迎语
      action: R2R.Mock.Reception.Text
      params: {text: welcome}
    result:
      text: {from: steps.first.result.text}
`)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click();await page.getByRole('button',{name:'任务图',exact:true}).click()
 await page.getByRole('button',{name:'展开子流程 欢迎语',exact:true}).click()
 const graph=detail(page)
 await graph.locator('.vue-flow__controls-zoomout').click();await page.waitForTimeout(300)
 const start=graph.locator('.step070[data-node-id="second"] [data-handleid="result:text"]'),end=graph.locator('.scope-dock070.output [data-handleid="output:text"]')
 const a=(await start.boundingBox())!,b=(await end.boundingBox())!
 await page.mouse.move(a.x+a.width/2,a.y+a.height/2);await page.mouse.down()
 await page.mouse.move(b.x+b.width/2,b.y+b.height/2,{steps:14});await page.mouse.up()
 await expect(graph.locator('.vue-flow__edge[data-id="dock-output:text:steps.second.result.text"]')).toHaveCount(1)
 const group=(await current(page)).tasks[0].steps[0]
 expect(group.result.text).toEqual({from:'steps.second.result.text'})
 expect(group.steps.every((s:any)=>!s.depends_on)).toBe(true)
})

async function loadParameterExample(page:Page){
 await ready(page)
 const editor=await yaml(page)
 await editor.fill(`tasks:
- id: parameter_choices
  graph_version: 2
  services:
    format:
      request_schema:
        type: object
        additionalProperties: false
        properties:
          mode: {type: string, enum: ['true', 'false']}
          active: {type: boolean}
          count: {type: integer}
          config:
            type: object
            required: [language]
            additionalProperties: false
            properties:
              language: {type: string, enum: [zh, en]}
              enabled: {type: boolean}
          tags: {type: array, items: {type: string, enum: [coffee, water]}}
      steps:
      - step_id: text
        action: R2R.Mock.Reception.Text
        params: {text: {from: request.mode}}
      result: {text: {from: steps.text.result.text}}
  steps:
  - step_id: seed
    name: 已配置设备
    action: R2R.Mock.Reception.Text
    devices: [robot01.arm, robot02.base]
    requirements: {type: Humanoid}
    cpu_cores: [2, 3]
    params: {text: seed}
  - step_id: check
    name: 检查访客
    action: R2R.Mock.Reception.Dialogue
    params: {}
  - step_id: call
    name: 格式化请求
    service: format
    request: {}
`)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click();await page.getByRole('button',{name:'任务图',exact:true}).click()
}

test('known request fields use selectors and literals retain boolean number string and nested types',async({page},info)=>{
 await loadParameterExample(page)
 await page.locator('.step070[data-node-id="call"] header').click()
 const inspector=page.locator('.inspector070'),mapping=inspector.locator('.binding070')
 for(const name of ['mode','active','count','config','tags']){
  await mapping.getByRole('button',{name:'添加输入字段',exact:true}).click()
  await mapping.getByRole('combobox',{name:'输入字段名',exact:true}).last().selectOption(name)
 }
 await expect(mapping.getByRole('textbox',{name:'输入字段名',exact:true})).toHaveCount(0)
 await expect(mapping.getByRole('option',{name:'定义新字段…',exact:true})).toHaveCount(0)
 await mapping.getByLabel('mode 固定值',{exact:true}).selectOption('"false"')
 await mapping.getByLabel('active 固定值',{exact:true}).selectOption('false')
 await mapping.getByLabel('count 固定值',{exact:true}).fill('0')
 await mapping.getByLabel('config 固定值.language',{exact:true}).selectOption('"zh"')
 await mapping.getByLabel('config 固定值.enabled',{exact:true}).selectOption('true')
 await mapping.getByRole('button',{name:'添加tags 固定值项',exact:true}).click()
 await mapping.getByLabel('tags 固定值[0]',{exact:true}).selectOption('"water"')
 await mapping.getByRole('button',{name:'应用请求输入',exact:true}).click()
 await page.screenshot({path:info.outputPath('typed-parameter-choices.png')})
 const task=(await current(page)).tasks[0]
 expect(task.steps.find((s:any)=>s.step_id==='call').request).toEqual({mode:'false',active:false,count:0,config:{language:'zh',enabled:true},tags:['water']})
})

test('result branches select declared fields and bool aliases without entering true or false',async({page})=>{
 await loadParameterExample(page)
 await page.locator('.step070[data-node-id="check"] header').click()
 const inspector=page.locator('.inspector070')
 await inspector.getByText('结果分支',{exact:true}).click()
 await chooseTree(page,inspector,'分支结果字段','ready')
 for(const [name,value] of [['yes','true'],['no','false']]){
  await inspector.getByRole('button',{name:'添加分支',exact:true}).click()
  const row=inspector.locator('.branch070-row').last()
  await row.getByLabel('分支名称',{exact:true}).fill(name!)
  await row.getByRole('combobox',{name:'分支匹配值',exact:true}).selectOption(value!)
 }
 await inspector.getByRole('button',{name:'应用结果分支',exact:true}).click()
 const check=(await current(page)).tasks[0].steps.find((s:any)=>s.step_id==='check')
 expect(check.branches).toEqual({field:'ready',cases:{yes:true,no:false}})
})

test('devices CPU and deployment values can be reused from document candidates',async({page},info)=>{
 await loadParameterExample(page)
 await page.locator('.step070[data-node-id="check"] header').click()
 const inspector=page.locator('.inspector070'),devices=inspector.getByRole('region',{name:'设备权限',exact:true})
 await chooseTree(page,devices,'选择设备权限','robot02.base')
 await expect(devices.getByRole('textbox')).toHaveCount(0)
 await inspector.getByText('Worker 放置与 CPU',{exact:true}).click()
 const cpu=inspector.getByRole('region',{name:'CPU 核心白名单',exact:true})
 await chooseTree(page,cpu,'选择CPU 核心白名单','3')
 await inspector.getByRole('button',{name:'添加节点约束',exact:true}).click()
 await chooseTree(page,inspector,'节点属性值','Humanoid')
 await inspector.getByRole('button',{name:'应用节点约束',exact:true}).click()
 await inspector.getByRole('button',{name:'添加节点约束',exact:true}).click()
 const row=inspector.locator('.requirement-row070').last()
 await row.getByLabel('节点属性',{exact:true}).selectOption('preference')
 await row.getByLabel('节点属性值',{exact:true}).selectOption('ENERGY')
 await inspector.getByRole('button',{name:'应用节点约束',exact:true}).click()
 await page.screenshot({path:info.outputPath('device-and-placement-choices.png')})
 const check=(await current(page)).tasks[0].steps.find((s:any)=>s.step_id==='check')
 expect(check.devices).toEqual(['robot02.base']);expect(check.cpu_cores).toEqual([3])
 expect(check.requirements).toEqual({type:'Humanoid',preference:'ENERGY'})
})

test('intent bindings and completion intent are selected from this scope and keep semantic ids',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'当前作用域设置',exact:true}).click()
 const inspector=page.locator('.inspector070')
 await chooseTree(page,inspector,'完成意图','goodbye')
 await expect(inspector.getByRole('textbox',{name:'完成意图',exact:true})).toHaveCount(0)
 await page.getByRole('button',{name:'关闭属性面板',exact:true}).click()
 await page.locator('.step070[data-node-id="drink"] header').click()
 const intents=inspector.getByRole('region',{name:'绑定意图',exact:true})
 await chooseTree(page,intents,'选择绑定意图','company_intro')
 await expect(intents.getByRole('textbox')).toHaveCount(0)
 const task=(await current(page)).tasks[0]
 expect(task.finish_when.intent).toBe('goodbye')
 expect(task.steps.find((s:any)=>s.step_id==='drink').on_intent).toEqual(['drink','company_intro'])
})

test('boolean interface defaults are selected and preserved in the shared request contract',async({page})=>{
 await loadParameterExample(page);await services(page)
 await page.getByRole('button',{name:'配置服务 format',exact:true}).click()
 const inspector=page.locator('.inspector070')
 await inspector.getByText('输入接口定义 · 5 个字段',{exact:true}).click()
 const boolField=inspector.locator('.contract-field070').nth(1)
 await boolField.getByLabel('接口字段使用默认值',{exact:true}).check()
 await boolField.getByLabel('接口字段默认值',{exact:true}).selectOption('false')
 await inspector.getByRole('button',{name:'应用输入接口',exact:true}).click()
 expect((await current(page)).tasks[0].services.format.request_schema.properties.active.default).toBe(false)
})

test('reference fallbacks use the declared type selector and preserve falsy defaults',async({page})=>{
 await loadParameterExample(page)
 await page.locator('.step070[data-node-id="call"] header').click()
 const mapping=page.locator('.inspector070 .binding070')
 await mapping.getByRole('button',{name:'active · boolean',exact:true}).click()
 const row=mapping.locator('.binding070-row')
 await row.getByLabel('输入方式',{exact:true}).selectOption('from')
 await chooseTree(page,row,'引用路径','steps.check.result.ready')
 await row.getByText('默认值',{exact:true}).click()
 await row.getByRole('checkbox',{name:'缺少来源时使用默认值',exact:true}).check()
 await row.getByRole('combobox',{name:'引用默认值',exact:true}).selectOption('false')
 await mapping.getByRole('button',{name:'应用请求输入',exact:true}).click()
 const call=(await current(page)).tasks[0].steps.find((s:any)=>s.step_id==='call')
 expect(call.request.active).toEqual({from:'steps.check.result.ready',default:false})
})

test('recursive groups configure the same typed input and output contracts as services',async({page},info)=>{
 await ready(page)
 const editor=await yaml(page)
 await editor.fill(`tasks:
- id: recursive_contract
  graph_version: 2
  steps:
  - step_id: wrapper
    name: 文本规整流程
    request_schema:
      type: object
      properties:
        text: {type: string, default: hello}
    context: {}
    steps:
    - step_id: work
      action: R2R.Mock.Reception.Text
      params:
        text: {from: context.text}
    result:
      text: {from: steps.work.result.text}
`)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await page.getByRole('button',{name:'任务图',exact:true}).click()
 await page.locator('.step070[data-node-id="wrapper"]').click()
 const inspector=page.locator('.inspector070')
 await expect(inspector.getByText('输入接口定义 · 1 个字段',{exact:true})).toBeVisible()
 await inspector.getByText('输出接口定义 · 1 个通道',{exact:true}).click()
 await inspector.getByLabel('text 通道类型',{exact:true}).selectOption('string')
 await inspector.getByRole('button',{name:'应用输出接口',exact:true}).click()
 let task=(await current(page)).tasks[0]
 expect(task.steps[0].result_channels).toEqual([{name:'text',type:'string',required:true}])
 await page.getByRole('button',{name:'展开子流程 文本规整流程',exact:true}).click()
 await expect(detail(page).getByRole('region',{name:'输入 Dock'})).toContainText('text')
 await detail(page).getByRole('button',{name:'配置输入',exact:true}).first().click()
 await inspector.getByText('输入接口定义 · 1 个字段',{exact:true}).click()
 await expect(inspector).toContainText('context.字段名读取')
 await inspector.getByLabel('接口字段类型',{exact:true}).selectOption('string')
 await inspector.getByRole('button',{name:'应用输入接口',exact:true}).click()
 await detail(page).getByRole('button',{name:'配置输出',exact:true}).click()
 await inspector.getByText('输出接口定义 · 1 个通道',{exact:true}).click()
 await expect(inspector.getByLabel('text 通道类型',{exact:true})).toHaveValue('string')
 await page.screenshot({path:info.outputPath('recursive-interface-contract.png')})
 task=(await current(page)).tasks[0]
 expect(task.steps[0].request_schema.properties.text.default).toBe('hello')
 expect(task.steps[0].context).toEqual({})
})


test('compact arbitration opens, routes and edits without preparation boilerplate',async({page},info)=>{
 const errors:string[]=[]
 page.on('pageerror',error=>errors.push(error.message))
 await ready(page)
 const source=readFileSync('../../examples/reception_arbitration/compact.yaml','utf8')
 await (await yaml(page)).fill(source)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await page.getByRole('button',{name:'任务图',exact:true}).click()
 await expect(page.locator('.step070')).toHaveCount(2)
 await expect(page.locator('.step070[data-node-id="drink"]')).toContainText('drink')
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 const contract=page.getByRole('region',{name:'仲裁配置说明'})
 await expect(contract).toContainText('R2R.Core.ConversationalArbiter')
 await expect(contract.getByRole('checkbox',{name:/speech/})).toBeChecked()
 await expect(contract.locator('.arb070-route')).toHaveCount(1)
 await expect(contract.locator('.arb070-route')).toContainText('drink')
 await expect(contract.getByText(/兼容准备输入/)).toHaveCount(0)
 await expect(page.getByRole('button',{name:/展开数据准备/})).toHaveCount(0)
 await page.screenshot({path:info.outputPath('compact-arbitration.png')})
 expect(await current(page)).toEqual(parse(source))
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 await contract.getByRole('checkbox',{name:/speech/}).uncheck()
 const updated=(await current(page)).tasks[0]
 expect(updated.arbitrators.reception.event_sources).toEqual([])
 expect(updated.steps[0]).not.toHaveProperty('on_intent')
 expect(updated.arbitrators.reception).not.toHaveProperty('inputs')
 expect(updated.arbitrators.reception).not.toHaveProperty('steps')
 expect(errors).toEqual([])
})

test('peer arbiters show separate routes and allow reassigning a workflow',async({page},info)=>{
 const errors:string[]=[];page.on('pageerror',error=>errors.push(error.message))
 await ready(page)
 const source=readFileSync('../../examples/reception_arbitration/peers.yaml','utf8')
 await (await yaml(page)).fill(source)
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await page.getByRole('button',{name:'任务图',exact:true}).click()
 await expect(page.locator('.step070')).toHaveCount(4)
 await expect(page.locator('.vue-flow__edge')).toHaveCount(2)
 const reception=page.locator('.step070[data-node-id="@arbiter:reception"]')
 await reception.getByRole('button',{name:'展开仲裁',exact:true}).click()
 const contract=page.getByRole('region',{name:'仲裁配置说明'})
 await expect(contract.locator('.arb070-route')).toHaveCount(1)
 await expect(contract.locator('.arb070-route')).toContainText('drink')
 await expect(contract.getByRole('checkbox',{name:/speech/})).toBeChecked()
 await page.screenshot({path:info.outputPath('peer-contract.png')})
 await page.getByRole('button',{name:'收起放大图',exact:true}).click()
 await page.locator('.step070[data-node-id="drink"] header').click()
 await page.getByRole('combobox',{name:'所属仲裁器',exact:true}).selectOption('guide')
 const edited=(await current(page)).tasks[0]
 expect(edited.steps[0].arbiter).toBe('guide')
 expect(edited.steps[0]).not.toHaveProperty('on_intent')
 expect(edited).not.toHaveProperty('arbitration')
 expect(errors).toEqual([])
})

test('adding a second arbiter migrates the singleton and keeps its intent connection',async({page},info)=>{
 const errors:string[]=[];page.on('pageerror',error=>errors.push(error.message))
 await ready(page)
 const legacy=parse(readFileSync('../../examples/reception_arbitration/compact.yaml','utf8'))
 const singleton=legacy.tasks[0]
 singleton.arbitration=singleton.arbitrators.reception
 delete singleton.arbitrators
 delete singleton.steps[0].arbiter
 singleton.steps[0].on_intent=true
 singleton.data_sources.speech.target='arbitration'
 await (await yaml(page)).fill(stringify(legacy))
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await page.getByRole('button',{name:'任务图',exact:true}).click()
 await page.getByRole('button',{name:'添加仲裁',exact:true}).click()
 const dialog=page.getByRole('dialog',{name:'创建任务组件'})
 await dialog.getByRole('textbox',{name:'组件名称',exact:true}).fill('导览仲裁器')
 await dialog.getByRole('button',{name:'创建组件',exact:true}).click()
 await expect(dialog).toHaveCount(0)
 const updated=(await current(page)).tasks[0]
 expect(updated.arbitration).toBeUndefined()
 expect(Object.keys(updated.arbitrators)).toHaveLength(2)
 expect(updated.arbitrators.main.event_sources).toEqual(['speech'])
 expect(updated.steps[0].arbiter).toBe('main')
 expect(updated.steps[0].on_intent).toBe(true)
 await expect(page.locator('.step070')).toHaveCount(3)
 await expect(page.locator('.vue-flow__edge')).toHaveCount(1)
 await page.screenshot({path:info.outputPath('peer-creation.png')})
 expect(errors).toEqual([])
})


test('schema-driven arbitration previews parameters and edits params.model without expanding YAML',async({page},info)=>{
 await ready(page,'schema-arbitration')
 await page.locator('.step070[data-node-id="order_drink"]').click()
 const preview=page.getByRole('region',{name:'自动仲裁参数'})
 await expect(preview).toBeVisible()
 await expect(preview).toContainText('beverage')
 await expect(preview).toContainText('quantity')
 await expect(preview).toContainText('默认 1')
 const before=(await current(page)).tasks[0]
 expect(before.steps[0]).not.toHaveProperty('request')
 expect(before.steps[0]).not.toHaveProperty('slots')
 await page.locator('.step070[data-node-id="@arbiter:reception"]').click()
 const settings=page.getByRole('region',{name:'仲裁原语模型参数'})
 await expect(settings).toBeVisible()
 await settings.getByRole('textbox',{name:'仲裁模型名称'}).fill('local-test-model')
 await settings.getByRole('button',{name:'应用模型参数',exact:true}).click()
 const after=(await current(page)).tasks[0]
 expect(after.arbitrators.reception.params.model.model).toBe('local-test-model')
 expect(after.arbitrators.reception).not.toHaveProperty('model')
 expect(after.steps[0]).not.toHaveProperty('request')
 await page.locator('.step070[data-node-id="order_drink"]').click()
 await preview.scrollIntoViewIfNeeded()
 await page.screenshot({path:info.outputPath('schema-arbitration-desktop.png')})
 await page.setViewportSize({width:1100,height:800})
 await expect(page.getByRole('region',{name:'自动仲裁参数'})).toBeVisible()
 await page.getByRole('button',{name:'适应画布',exact:true}).click()
 await expect.poll(()=>page.locator('.diagram070-viewport').evaluate(container=>{
  const frame=container.getBoundingClientRect()
  return [...container.querySelectorAll('.step070')].every(node=>{
   const box=node.getBoundingClientRect()
   return box.left>=frame.left-2&&box.right<=frame.right+2&&box.top>=frame.top-2&&box.bottom<=frame.bottom+2
  })
 })).toBe(true)
 await preview.scrollIntoViewIfNeeded()
 await page.screenshot({path:info.outputPath('schema-arbitration-compact.png')})
})


test('new compact service intents bind the named arbiter and retain the public intent after rename',async({page})=>{
 await ready(page,'schema-arbitration')
 await page.getByRole('button',{name:'展开仲裁',exact:true}).click()
 await page.getByRole('button',{name:'添加处理流程',exact:true}).click()
 await page.getByLabel('意图处理服务',{exact:true}).selectOption('drinks')
 const id=await createNamed(page,'新增点单入口')
 let task=(await current(page)).tasks[0]
 expect(task.steps.at(-1)).toEqual({step_id:id,name:'新增点单入口',arbiter:'reception',service:'drinks'})
 await page.locator(`.step070[data-node-id="${id}"]`).click()
 await expect(page.getByRole('region',{name:'自动仲裁参数'})).toContainText('beverage')
 const inspector=page.locator('.inspector070')
 await inspector.getByText('内部标识（自动生成）',{exact:true}).click()
 await inspector.getByRole('textbox',{name:'步骤 ID',exact:true}).fill('second_order')
 await inspector.getByRole('button',{name:'更新标识',exact:true}).click()
 task=(await current(page)).tasks[0]
 expect(task.steps.at(-1)).toMatchObject({step_id:'second_order',arbiter:'reception',service:'drinks',on_intent:[id]})
 expect(task.steps.at(-1)).not.toHaveProperty('request')
 expect(task.steps.at(-1)).not.toHaveProperty('slots')
})


test('multi-step service intent previews its public contract and preserves compact export',async({page},info)=>{
 await ready(page,'schema-arbitration-composed')
 await page.locator('.step070[data-node-id="order_drink"]').click()
 const preview=page.getByRole('region',{name:'自动仲裁参数'})
 await expect(preview).toContainText('beverage')
 await expect(preview).toContainText('quantity')
 const task=(await current(page)).tasks[0]
 expect(task.services.drinks.steps.map((step:any)=>step.step_id)).toEqual(['normalize','create_order'])
 expect(task.steps[0]).not.toHaveProperty('request')
 expect(task.steps[0]).not.toHaveProperty('slots')
 await page.screenshot({path:info.outputPath('schema-arbitration-composed.png')})
})

test('comprehensive reception preserves arbitration services streams and nested graphs', async ({page})=>{
 await ready(page,'comprehensive-reception')
 const expected=parse(readFileSync('public/examples/comprehensive-reception.yaml','utf8'))
 const actual=await current(page)
 expect(actual).toEqual(expected)
 const task=actual.tasks[0]
 expect(task.arbitrators.reception.primitive).toBe('R2R.Demo.ReceptionArbiter@0.1.0')
 expect(task.arbitrators.reception.params.model.stream).toBe(true)
 expect(task.steps.find((s:any)=>s.step_id==='order_drink')).toEqual(expect.objectContaining({arbiter:'reception',service:'drinks'}))
 expect(task.services.greet.steps[0].steps).toHaveLength(2)
 expect(task.services.guide.steps[1].steps).toHaveLength(2)
 expect(task.data_sources.camera_frames.delivery).toBe('latest')
 expect(task.services.drinks.on_event.request.beverage).toBe('${data_sources.drink_orders}')
 expect(task.services.drinks.on_event.trigger).toBeUndefined()
 await services(page)
 await expect(page.getByRole('button',{name:/drinks/}).first()).toBeVisible()
 await expect(page.locator('[data-resource-id=drinks]')).toContainText('由数据通道 drink_orders 触发')
 await page.getByRole('button',{name:'配置服务 drinks',exact:true}).click()
 await expect(page.getByLabel('事件触发源')).toHaveValue('@infer')
 await sources(page)
 await expect(page.getByRole('button',{name:/camera_frames/}).first()).toBeVisible()
})


test('comprehensive reception edits logical event triggers without losing their structure',async({page})=>{
 await ready(page,'comprehensive-reception')
 await services(page)
 await page.getByRole('button',{name:'配置服务 drinks',exact:true}).click()
 await page.getByRole('button',{name:'编辑触发逻辑',exact:true}).click()
 const editor=page.getByRole('textbox',{name:'组件 YAML',exact:true})
 const service=parse(await editor.inputValue())
 service.on_event.trigger={and:['drink_orders',{or:['camera_control','guide_requests']}]}
 await editor.fill((await import('yaml')).stringify(service))
 await page.getByRole('button',{name:'应用配置',exact:true}).click()
 await expect(page.getByLabel('事件触发源')).toHaveValue('@logic')
 await expect(page.locator('[data-resource-id=drinks]')).toContainText('(drink_orders 且 (camera_control 或 guide_requests))')
 const task=(await current(page)).tasks[0]
 expect(task.services.drinks.on_event.trigger).toEqual(service.on_event.trigger)
 expect(task.services.drinks.on_event).not.toHaveProperty('source')
 expect(task.services.drinks.publish).toEqual({source:'order_receipts'})
})
