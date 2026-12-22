import { test, expect } from '@playwright/test'
import { readFileSync } from 'node:fs'
import { parse } from 'yaml'

async function ready(page: any) {
  await page.goto('/')
  await expect(page.locator('.blueprint-node')).toHaveCount(10)
  await page.getByRole('button',{name:'适应全图',exact:true}).click()
  await page.waitForTimeout(450) // Wait for deliberate viewport transition, not network.
}
async function source(page: any) {
  await page.getByRole('button',{name:'YAML',exact:true}).click()
  return page.getByRole('textbox',{name:'任务 YAML 源码'})
}

test('loads actual YAML offline, view projections and screenshot',async({page},testInfo)=>{
 const errors:string[]=[];page.on('pageerror',e=>errors.push(e.message))
 await ready(page)
 await expect(page.getByRole('button',{name:'运行',exact:true})).toBeEnabled()
 await expect(page.locator('.graph-stats')).toContainText('10 节点')
 await page.screenshot({path:testInfo.outputPath('resources.png')})
 await page.getByRole('button',{name:'执行',exact:true}).click()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(9)
 await page.screenshot({path:testInfo.outputPath('execution.png')})
 const textarea=await source(page)
 await expect(textarea).toHaveValue(readFileSync('public/examples/fulfillment.yaml','utf8'))
 expect(errors).toEqual([])
})

test('real node inspection, edit, undo/redo and YAML export',async({page})=>{
 await ready(page)
 await page.locator('[data-node-id="grasp"]').locator('.node-title').click()
 await page.locator('.inspector').getByText('内部标识（自动生成）',{exact:true}).click()
 await expect(page.locator('#step-id')).toHaveValue('grasp')
 await page.locator('#step-id').fill('pick_item')
 await page.getByRole('button',{name:'更新标识',exact:true}).click()
 await expect(page.locator('[data-node-id="pick_item"]')).toHaveCount(1)
 await page.getByRole('button',{name:'撤销',exact:true}).click()
 await expect(page.locator('[data-node-id="grasp"]')).toHaveCount(1)
 await page.getByRole('button',{name:'重做',exact:true}).click()
 const textarea=await source(page)
 const yaml=await textarea.inputValue()
 expect(parse(yaml).tasks[0].steps.find((s:any)=>s.step_id==='pack').waits.start).toBe('pick_item')
 const downloadPromise=page.waitForEvent('download')
 await page.getByRole('button',{name:'导出 YAML',exact:true}).click()
 const download=await downloadPromise
 expect(readFileSync((await download.path())!,'utf8')).toBe(yaml)
})

test('import custom YAML preserves comments/unknown data and safely rejects advanced syntax',async({page})=>{
 await ready(page)
 const input=page.getByTestId('yaml-upload')
 const yaml='# 我的任务\ntasks:\n  - id: custom\n    future: keep-me\n    steps:\n      - step_id: unknown\n        action: Custom.Actor\n        params:\n          label: "false"\n'
 await input.setInputFiles({name:'custom.yaml',mimeType:'application/yaml',buffer:Buffer.from(yaml)})
 await expect(page.locator('[data-node-id="unknown"]')).toHaveCount(1)
 const textarea=await source(page)
 await expect(textarea).toHaveValue(yaml)
 await textarea.fill('tasks: []\ntasks: []')
 await page.getByRole('button',{name:'应用到画布',exact:true}).click()
 await expect(page.getByRole('status')).toContainText('Map keys')
 await page.getByRole('button',{name:'还原文本',exact:true}).click()
 await expect(textarea).toHaveValue(yaml)
 await input.setInputFiles({name:'advanced.yaml',mimeType:'application/yaml',buffer:Buffer.from('tasks: &tasks []\ncopy: *tasks\n')})
 await expect(page.getByRole('textbox',{name:'任务 YAML 源码'})).toHaveValue('tasks: &tasks []\ncopy: *tasks\n')
})

test('resident and foreach examples do not pretend to support arbitrary flow editing',async({page})=>{
 await ready(page)
 await page.getByRole('button',{name:'打开文件菜单'}).click()
 await page.getByRole('button',{name:'常驻操作 · 结果驱动',exact:false}).click()
 await expect(page.locator('.blueprint-node')).toHaveCount(6)
 await page.getByRole('button',{name:'执行',exact:true}).click()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(2)
 await page.getByRole('button',{name:'打开文件菜单'}).click()
 await page.getByRole('button',{name:'有界 foreach · 实验',exact:false}).click()
 await expect(page.locator('.canvas-lock')).toContainText('只读')
 await expect(page.getByRole('button',{name:'添加 R2R.FC.Joint.Read',exact:true})).toBeDisabled()
})

test('adds catalog node; layout export never alters task source',async({page})=>{
 await ready(page)
 const initial=readFileSync('public/examples/fulfillment.yaml','utf8')
 await page.getByRole('button',{name:'自动布局',exact:true}).click()
 await expect(await source(page)).toHaveValue(initial)
 await page.getByRole('button',{name:'资源',exact:true}).click()
 await page.getByRole('textbox',{name:'搜索原语',exact:true}).fill('R2R.FC.Joint.Read')
 await page.getByRole('button',{name:'添加 R2R.FC.Joint.Read',exact:true}).click()
 await expect(page.locator('.blueprint-node')).toHaveCount(11)
 expect(parse(await (await source(page)).inputValue()).tasks[0].steps.at(-1).action).toBe('R2R.FC.Joint.Read')
 await page.getByRole('button',{name:'打开文件菜单'}).click()
 const downloading=page.waitForEvent('download')
 await page.getByRole('button',{name:'导出布局',exact:true}).click()
 const file=await downloading
 expect(parse(readFileSync((await file.path())!,'utf8')).version).toBe(1)
})

test('connects real output/input handles, inspects and removes one shared data edge',async({page})=>{
 await ready(page)
 const yaml=`tasks:
  - id: wiring
    steps:
      - step_id: camera
        action: R2R.Test.CameraStream
        background: true
        params: {evidence_dir: /tmp/test}
        outputs: {frames: image_stream}
      - step_id: action
        action: R2R.Test.StreamAction
        params: {evidence_dir: /tmp/test}
`
 await page.getByTestId('yaml-upload').setInputFiles({name:'wiring.yaml',mimeType:'application/yaml',buffer:Buffer.from(yaml)})
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await page.waitForTimeout(400)
 const start=page.locator('[data-node-id="camera"] [data-handleid="out:frames"]')
 const end=page.locator('[data-node-id="action"] [data-handleid="in:image"]')
 const a=await start.boundingBox(),b=await end.boundingBox()
 expect(a).toBeTruthy();expect(b).toBeTruthy()
 await page.mouse.move(a!.x+a!.width/2,a!.y+a!.height/2);await page.mouse.down()
 await page.mouse.move(b!.x+b!.width/2,b!.y+b!.height/2,{steps:20});await page.mouse.up()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(1)
 const text=await (await source(page)).inputValue()
 expect(parse(text).tasks[0].steps[1].inputs.image).toBe('image_stream')
 expect(parse(text).tasks[0].steps[1].waits).toBeUndefined()
 await page.getByRole('button',{name:'资源',exact:true}).click()
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await page.waitForTimeout(350)
 const point=await page.locator('.vue-flow__edge .vue-flow__edge-path').evaluate((node)=>{
   const path=node as SVGPathElement, point=path.getPointAtLength(path.getTotalLength()*.45)
   const screen=new DOMPoint(point.x,point.y).matrixTransform(path.getScreenCTM()!)
   return {x:screen.x,y:screen.y}
 })
 await page.mouse.click(point.x,point.y)
 await page.getByRole('button',{name:'断开连接',exact:true}).click()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(0)
 const after=parse(await (await source(page)).inputValue()).tasks[0].steps
 expect(after[0].outputs.frames).toBe('image_stream')
 expect(after[1].inputs.image).toBeUndefined()
})

test('task outline focuses node, edits Milestone and keeps imported layout outside task',async({page},testInfo)=>{
 await ready(page)
 await page.getByRole('button',{name:'任务节点',exact:true}).click()
 await page.locator('.task-outline button').filter({hasText:'grasp'}).click()
 await page.locator('.inspector').getByText('内部标识（自动生成）',{exact:true}).click()
 await expect(page.locator('#step-id')).toHaveValue('grasp')
 await page.waitForTimeout(300)
 await page.screenshot({path:testInfo.outputPath('blueprint-focused.png')})
 const milestone=page.getByRole('textbox',{name:'Milestone YAML'})
 await milestone.fill((await milestone.inputValue()).replace('冻结目标指定的商品','测试判据：当前目标商品'))
 await page.getByRole('button',{name:'应用校验配置',exact:true}).click()
 const text=await (await source(page)).inputValue()
 expect(parse(text).tasks[0].steps.find((s:any)=>s.step_id==='grasp').milestone.criteria[0].description).toContain('测试判据')
 await page.getByTestId('layout-upload').setInputFiles({name:'task.layout.yaml',mimeType:'application/yaml',buffer:Buffer.from('version: 1\ntasks:\n  fc_dynamic_pick_and_pack:\n    resources:\n      grasp: {x: 640, y: 240}\n')})
 await expect(page.getByRole('textbox',{name:'任务 YAML 源码'})).toHaveValue(text)
})

test('pending YAML text cannot be silently overwritten by graph edits; compact viewport remains usable',async({page})=>{
 await ready(page)
 const area=await source(page);const draft=(await area.inputValue())+'\n# unapplied draft\n'
 await area.fill(draft)
 await page.getByRole('button',{name:'资源',exact:true}).click()
 await page.getByRole('textbox',{name:'搜索原语',exact:true}).fill('R2R.FC.Joint.Read')
 await page.getByRole('button',{name:'添加 R2R.FC.Joint.Read',exact:true}).click()
 await expect(page.getByRole('status')).toContainText('未应用修改')
 await expect(page.locator('.blueprint-node')).toHaveCount(10)
 await expect(await source(page)).toHaveValue(draft)
 await page.getByRole('button',{name:'还原文本',exact:true}).click()
 await page.setViewportSize({width:900,height:800})
 await page.getByRole('button',{name:'显示原语库'}).click()
 await expect(page.getByRole('textbox',{name:'搜索原语',exact:true})).toBeVisible()
})

test('wire focus, labels and tunnel filters are reversible presentation controls',async({page},testInfo)=>{
 await ready(page)
 const original=readFileSync('public/examples/fulfillment.yaml','utf8')
 await expect(page.locator('.vue-flow__edge-text')).toHaveCount(0)
 const all=await page.locator('.vue-flow__edge').count()
 await page.getByRole('checkbox',{name:'全部标签',exact:true}).check()
 await expect(page.locator('.vue-flow__edge-text')).toHaveCount(all)
 await page.getByRole('checkbox',{name:'全部标签',exact:true}).uncheck()
 await page.getByRole('combobox',{name:'筛选隧道'}).selectOption('head_frames')
 expect(await page.locator('.vue-flow__edge:visible').count()).toBeLessThan(all)
 await page.getByRole('combobox',{name:'筛选隧道'}).selectOption('')
 await page.getByRole('button',{name:'任务节点',exact:true}).click()
 await page.locator('.task-outline button').filter({hasText:'grasp'}).click()
 await page.getByRole('checkbox',{name:'仅相关连线',exact:true}).check()
 await page.waitForTimeout(350)
 expect(await page.locator('.vue-flow__edge:visible').count()).toBeLessThan(all)
 await page.screenshot({path:testInfo.outputPath('wiring-focus.png')})
 await page.getByRole('combobox',{name:'连线路径'}).selectOption('curve')
 await expect(await source(page)).toHaveValue(original)
})

test('execution dependency summary names join semantics and task scope',async({page},testInfo)=>{
 await ready(page)
 await page.getByRole('button',{name:'查看步骤依赖 →',exact:true}).click()
 await expect(page.locator('[data-node-id="ready"] .exec-row')).toContainText('AND 汇合')
 await page.getByRole('button',{name:'依赖作用域 ?',exact:true}).click()
 await expect(page.getByRole('note')).toContainText('不同 task 或 session')
 await page.getByRole('button',{name:'任务节点',exact:true}).click()
 await page.locator('.task-outline button').filter({hasText:/^05.*关节姿态控制/s}).click()
 await expect(page.locator('.dependency-summary')).toContainText('AND')
 await expect(page.locator('.dependency-summary')).toContainText('等待启动，不是 READY')
 await page.getByRole('button',{name:'依赖作用域 ?',exact:true}).click()
 await page.screenshot({path:testInfo.outputPath('dependency-join.png')})
})

test('only actual shared junctions are marked; unrelated crossings have no bridge',async({page},testInfo)=>{
 await ready(page)
 const yaml=`tasks:
  - id: crossings
    steps:
      - step_id: source_a
        action: R2R.Test.CameraStream
        background: true
        params: {evidence_dir: /tmp/a}
        outputs: {frames: stream_a}
      - step_id: source_b
        action: R2R.Test.CameraStream
        background: true
        params: {evidence_dir: /tmp/b}
        outputs: {frames: stream_b}
      - step_id: sink_a
        action: R2R.Test.StreamAction
        params: {evidence_dir: /tmp/a}
        inputs: {image: stream_a}
      - step_id: sink_b
        action: R2R.Test.StreamAction
        params: {evidence_dir: /tmp/b}
        inputs: {image: stream_b}
      - step_id: sink_c
        action: R2R.Test.StreamAction
        params: {evidence_dir: /tmp/c}
        inputs: {image: stream_a}
`
 await page.getByTestId('yaml-upload').setInputFiles({name:'crossings.yaml',mimeType:'application/yaml',buffer:Buffer.from(yaml)})
 const layout='version: 1\ntasks:\n  crossings:\n    resources:\n      source_a: {x: 0, y: 0}\n      source_b: {x: 200, y: -220}\n      sink_a: {x: 700, y: 0}\n      sink_b: {x: 700, y: 200}\n      sink_c: {x: 700, y: 400}\n'
 await page.getByTestId('layout-upload').setInputFiles({name:'crossings.layout.yaml',mimeType:'application/yaml',buffer:Buffer.from(layout)})
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await expect(page.locator('[data-intersection="junction"]').first()).toBeVisible()
 await expect(page.locator('[data-intersection="crossing"]')).toHaveCount(0)
 await expect(page.locator('.wire-intersection-overlay path')).toHaveCount(0)
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await page.waitForTimeout(600)
 await page.screenshot({path:testInfo.outputPath('junctions-only.png')})
 await page.getByRole('checkbox',{name:'连接点',exact:true}).uncheck()
 await expect(page.locator('[data-intersection]')).toHaveCount(0)
 await page.getByRole('checkbox',{name:'连接点',exact:true}).check()
 await page.getByRole('combobox',{name:'筛选隧道'}).selectOption('stream_a')
 await expect(page.locator('[data-intersection="crossing"]')).toHaveCount(0)
 await expect(page.locator('[data-intersection="junction"]').first()).toBeVisible()
 expect(await (await source(page)).inputValue()).toBe(yaml)
})

test('real VLA outputs connect to joint controller while attached Milestone remains on VLA',async({page},testInfo)=>{
 await ready(page)
 await expect(page.locator('[data-node-id="grasp"] [data-handleid="out:commands"]')).toHaveCount(1)
 await expect(page.locator('[data-node-id="grasp"] .node-milestone')).toHaveCount(1)
 await expect(page.locator('[data-node-id="joint_controller"] .node-milestone')).toHaveCount(0)
 await page.getByRole('combobox',{name:'筛选隧道'}).selectOption('grasp_joint_commands')
 await expect(page.locator('.vue-flow__edge')).toHaveCount(1)
 const edge=page.locator('.vue-flow__edge')
 await expect(edge).toHaveAttribute('data-id',/grasp:commands:joint_controller:in:grasp_commands/)
 await page.getByRole('button',{name:'任务节点',exact:true}).click()
 await page.locator('.task-outline button').filter({hasText:'joint_controller'}).click()
 await page.waitForTimeout(350)
 await page.screenshot({path:testInfo.outputPath('vla-joint-control.png')})
 const obj=parse(await (await source(page)).inputValue()).tasks[0]
 expect(obj.steps.find((s:any)=>s.step_id==='pack').waits.start).toBe('grasp')
})

test('canvas toolbar and dependency notices occupy layout space above the graph at all widths',async({page},testInfo)=>{
 await ready(page)
 async function assertNoOverlay(){
   const toolbar=await page.getByLabel('连线显示选项').boundingBox()
   const viewport=await page.getByTestId('graph-viewport').boundingBox()
   const heading=await page.getByLabel('画布工具区').boundingBox()
   expect(toolbar).toBeTruthy();expect(viewport).toBeTruthy();expect(heading).toBeTruthy()
   expect(toolbar!.y+toolbar!.height).toBeLessThanOrEqual(viewport!.y+1)
   expect(heading!.y+heading!.height).toBeLessThanOrEqual(viewport!.y+1)
   expect(viewport!.height).toBeGreaterThan(150)
   // The first usable strip of canvas must not hit the controls or notice.
   const hit=await page.evaluate(({x,y})=>{
     const element=document.elementFromPoint(x,y)
     return !!element?.closest('.graph-viewport') && !element?.closest('.graph-chrome')
   },{x:viewport!.x+viewport!.width/2,y:viewport!.y+8})
   expect(hit).toBe(true)
 }
 await assertNoOverlay()
 await page.screenshot({path:testInfo.outputPath('toolbar-outside-canvas.png')})
 await page.getByRole('button',{name:'查看步骤依赖 →',exact:true}).click()
 await page.getByRole('button',{name:'依赖作用域 ?',exact:true}).click()
 await expect(page.getByRole('note')).toBeVisible()
 await assertNoOverlay()
 for(const width of [900,640]){
   await page.setViewportSize({width,height:800})
   await assertNoOverlay()
 }
})

test('palette HTML drag lands at release coordinates after pan/zoom, keeps viewport and undoes layout atomically',async({page},testInfo)=>{
 await ready(page)
 const yaml='tasks:\n  - id: drop_demo\n    steps:\n      - step_id: existing\n        action: R2R.Test.StreamAction\n        params: {evidence_dir: /tmp/demo}\n'
 await page.getByTestId('yaml-upload').setInputFiles({name:'drop.yaml',mimeType:'application/yaml',buffer:Buffer.from(yaml)})
 await expect(page.locator('.blueprint-node')).toHaveCount(1)
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await page.waitForTimeout(450)
 const viewport=page.getByTestId('graph-viewport')
 const transform=()=>page.locator('.vue-flow__transformationpane').evaluate(el=>{
   const matrix=new DOMMatrix(getComputedStyle(el).transform)
   return {x:matrix.e,y:matrix.f,zoom:matrix.a}
 })
 const bounds=await viewport.boundingBox()
 // Pan from an empty strip, then zoom at a different location.
 await page.mouse.move(bounds!.x+30,bounds!.y+25);await page.mouse.down()
 await page.mouse.move(bounds!.x+120,bounds!.y+80,{steps:10});await page.mouse.up()
 await page.mouse.move(bounds!.x+bounds!.width*.75,bounds!.y+bounds!.height*.65)
 await page.mouse.wheel(0,-240)
 await page.waitForTimeout(450)
 const before=await transform()
 await page.getByRole('textbox',{name:'搜索原语',exact:true}).fill('R2R.FC.Joint.Read')
 const card=page.locator('.library-item').filter({hasText:'R2R.FC.Joint.Read'})
 const release={x:bounds!.width*.65,y:bounds!.height*.42}
 await card.dragTo(viewport,{targetPosition:release})
 await expect(page.locator('.blueprint-node[data-node-id^="step_"]')).toHaveCount(1)
 const generated=(await page.locator('.blueprint-node[data-node-id^="step_"]').getAttribute('data-node-id'))!
 // Wait longer than the former post-add focus timer to catch viewport jumps.
 await page.waitForTimeout(400)
 const box=await page.locator(`[data-node-id="${generated}"]`).boundingBox()
 expect(Math.abs(box!.x-(bounds!.x+release.x))).toBeLessThan(2)
 expect(Math.abs(box!.y-(bounds!.y+release.y))).toBeLessThan(2)
 const after=await transform()
 expect(after.x).toBeCloseTo(before.x);expect(after.y).toBeCloseTo(before.y);expect(after.zoom).toBeCloseTo(before.zoom)
 await page.screenshot({path:testInfo.outputPath('drop-at-pointer.png')})
 await page.getByRole('button',{name:'撤销',exact:true}).click()
 await expect(page.locator(`[data-node-id="${generated}"]`)).toHaveCount(0)
 await page.getByRole('button',{name:'重做',exact:true}).click()
 await expect(page.locator(`[data-node-id="${generated}"]`)).toHaveCount(1)
 const restored=await page.locator(`[data-node-id="${generated}"]`).boundingBox()
 expect(restored!.x).toBeCloseTo(box!.x,0);expect(restored!.y).toBeCloseTo(box!.y,0)
 await page.getByRole('button',{name:'打开文件菜单'}).click()
 const download=page.waitForEvent('download')
 await page.getByRole('button',{name:'导出布局',exact:true}).click()
 const layout=parse(readFileSync((await (await download).path())!,'utf8'))
 const placed=layout.tasks.drop_demo.resources[generated]
 expect(placed.x*before.zoom+before.x+bounds!.x).toBeCloseTo(box!.x,0)
 expect(placed.y*before.zoom+before.y+bounds!.y).toBeCloseTo(box!.y,0)
 const data=parse(await (await source(page)).inputValue())
 expect(data.tasks[0].steps.at(-1)).not.toHaveProperty('position')
 expect(data.tasks[0].steps.at(-1).action).toBe('R2R.FC.Joint.Read')
})

test('dropping on toolbar does not create a node; execution-view drop uses its own layout',async({page})=>{
 await ready(page)
 await page.getByRole('textbox',{name:'搜索原语',exact:true}).fill('R2R.FC.Joint.Read')
 const card=page.locator('.library-item').filter({hasText:'R2R.FC.Joint.Read'})
 await card.dragTo(page.getByLabel('画布工具区'),{targetPosition:{x:90,y:15}})
 await expect(page.locator('.blueprint-node')).toHaveCount(10)
 await page.getByRole('button',{name:'执行',exact:true}).click()
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await page.waitForTimeout(400)
 const viewport=page.getByTestId('graph-viewport'),bounds=await viewport.boundingBox()
 const at={x:bounds!.width*.6,y:bounds!.height*.6}
 await card.dragTo(viewport,{targetPosition:at})
 await expect(page.locator('.blueprint-node[data-node-id^="step_"]')).toHaveCount(1)
 const generated=(await page.locator('.blueprint-node[data-node-id^="step_"]').getAttribute('data-node-id'))!
 await page.waitForTimeout(400)
 const node=await page.locator(`[data-node-id="${generated}"]`).boundingBox()
 expect(Math.abs(node!.x-bounds!.x-at.x)).toBeLessThan(2)
 expect(Math.abs(node!.y-bounds!.y-at.y)).toBeLessThan(2)
 await page.getByRole('button',{name:'打开文件菜单'}).click()
 const download=page.waitForEvent('download')
 await page.getByRole('button',{name:'导出布局',exact:true}).click()
 const layout=parse(readFileSync((await (await download).path())!,'utf8'))
 expect(layout.tasks.fc_dynamic_pick_and_pack.execution[generated]).toBeDefined()
 expect(layout.tasks.fc_dynamic_pick_and_pack.resources?.[generated]).toBeUndefined()
})

test('nearby execution ports connect directly without a false return loop',async({page},testInfo)=>{
 await ready(page)
 await page.getByRole('button',{name:'执行',exact:true}).click()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(9)
 await page.getByRole('button',{name:'适应全图',exact:true}).click()
 await page.waitForTimeout(450)
 const geometry=()=>page.locator('.vue-flow__edge-path').evaluateAll(paths=>paths.map(element=>{
   const path=element as SVGPathElement,length=path.getTotalLength()
   const points=Array.from({length:101},(_,i)=>{const p=path.getPointAtLength(length*i/100);return {x:p.x,y:p.y}})
   return {id:path.id,points}
 }))
 const assertForward=(routes:Awaited<ReturnType<typeof geometry>>)=>{
   for(const {points} of routes){
     const a=points[0],b=points.at(-1)!
     expect(b.x).toBeGreaterThan(a.x)
     for(let i=0;i<points.length;i++){
       expect(points[i].y).toBeGreaterThanOrEqual(Math.min(a.y,b.y)-.05)
       expect(points[i].y).toBeLessThanOrEqual(Math.max(a.y,b.y)+.05)
       if(i)expect(points[i].x).toBeGreaterThanOrEqual(points[i-1].x-.05)
     }
   }
 }
 const initial=await geometry()
 expect(initial.some(({points:p})=>p.at(-1)!.x-p[0].x<100)).toBe(true)
 assertForward(initial)
 await page.screenshot({path:testInfo.outputPath('execution-direct.png')})
 // Bring one target even closer and vertically offset it; route must update after dragging.
 const from=await page.locator('[data-node-id="grasp"]').boundingBox()
 const target=page.locator('[data-node-id="pack"] .node-title'),box=await target.boundingBox()
 await page.mouse.move(box!.x+box!.width/2,box!.y+12);await page.mouse.down()
 await page.mouse.move(from!.x+from!.width+12+box!.width/2,from!.y+55,{steps:12});await page.mouse.up()
 await expect.poll(async()=>{
   const route=(await geometry()).find(r=>r.id==='dep:grasp:pack')!,p=route.points
   return p.at(-1)!.x-p[0].x
 }).toBeLessThan(50)
 assertForward((await geometry()).filter(r=>r.id==='dep:grasp:pack'))
 await page.screenshot({path:testInfo.outputPath('execution-close-offset.png')})
 await expect(await source(page)).toHaveValue(readFileSync('public/examples/fulfillment.yaml','utf8'))
})

test('Python source opens read-only from canvas and editable from palette with themed syntax highlighting',async({page},testInfo)=>{
 await ready(page)
 const original=readFileSync('public/examples/fulfillment.yaml','utf8')
 await page.locator('[data-node-id="grasp"] .node-title').click()
 const transform=await page.locator('.vue-flow__transformationpane').getAttribute('style')
 await page.getByRole('button',{name:'查看 Python 源码',exact:true}).click()
 const dialog=page.getByRole('dialog',{name:'VLA 抓取 Python'})
 await expect(dialog).toBeVisible()
 await expect(dialog.locator('.primitive-source-notice')).toContainText('离线源码快照')
 const code=dialog.getByTestId('python-source-text')
 await expect(code).toHaveText(readFileSync('../../primitives/python/R2R_FC_VLA_Grasp.py','utf8'),{useInnerText:false})
 for(const kind of ['keyword','string','number','definition'])expect(await code.locator(`.py-${kind}`).count()).toBeGreaterThan(0)
 expect(await code.locator('.py-keyword').first().evaluate(el=>getComputedStyle(el).color)).not.toBe(await code.locator('.py-string').first().evaluate(el=>getComputedStyle(el).color))
 await expect(dialog.locator('textarea,input,[contenteditable="true"]')).toHaveCount(0)
 const nums=dialog.locator('.python-line-numbers span')
 const one=await nums.nth(0).boundingBox(),two=await nums.nth(1).boundingBox()
 expect(two!.y-one!.y).toBe(21)
 const scroller=dialog.getByRole('region',{name:'只读 Python 源码'})
 expect(await scroller.evaluate(el=>el.scrollWidth>el.clientWidth)).toBe(true)
 await page.screenshot({path:testInfo.outputPath('python-source.png')})
 await scroller.focus();await page.keyboard.press('Control+s')
 await page.keyboard.press('Escape')
 await expect(dialog).toHaveCount(0)
 await expect(page.getByRole('button',{name:'查看 Python 源码',exact:true})).toBeFocused()
 expect(await page.locator('.vue-flow__transformationpane').getAttribute('style')).toBe(transform)
 await page.getByRole('button',{name:'编辑源码 R2R.FC.VLA.Pack',exact:true}).click()
 await expect(page.getByRole('textbox',{name:'编辑 Python 源码'})).toContainText('R2R_FC_VLA_Pack')
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 await expect(page.locator('.blueprint-node')).toHaveCount(10)
 await expect(await source(page)).toHaveValue(original)
 // Opening/closing the viewer does not reset an unapplied YAML draft.
 const draft=original+'\n# 未应用草稿\n'
 await page.getByRole('textbox',{name:'任务 YAML 源码'}).fill(draft)
 await page.getByRole('button',{name:'编辑源码 R2R.FC.VLA.Pack',exact:true}).click()
 await expect(page.getByRole('textbox',{name:'编辑 Python 源码'})).toBeVisible()
 await page.setViewportSize({width:640,height:800})
 const bounds=await page.getByRole('dialog').boundingBox()
 expect(bounds!.x).toBeGreaterThanOrEqual(0);expect(bounds!.x+bounds!.width).toBeLessThanOrEqual(640)
 await page.screenshot({path:testInfo.outputPath('python-source-narrow.png')})
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 await expect(page.getByRole('textbox',{name:'任务 YAML 源码'})).toHaveValue(draft)
})

test('source snapshots handle missing files, retry and unknown primitives without executing HTML',async({page})=>{
 await ready(page)
 await page.locator('[data-node-id="grasp"] .node-title').click()
 await page.route('**/primitive-sources/*.json',route=>route.fulfill({status:404,body:'missing'}))
 await page.getByRole('button',{name:'查看 Python 源码',exact:true}).click()
 await expect(page.getByRole('alert')).toContainText('源码快照加载失败')
 await expect(page.getByTestId('python-source-text')).toHaveCount(0)
 await page.unroute('**/primitive-sources/*.json')
 await page.getByRole('button',{name:'重新加载',exact:true}).click()
 await expect(page.getByTestId('python-source-text')).toBeVisible()
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 // Vue text nodes, never v-html: even HTML inside a Python string stays inert.
 await page.route('**/primitive-sources/*.json',async route=>{
   const response=await route.fetch(),snapshot=await response.json()
   snapshot.segments=[{kind:'string',text:'"<img src=x onerror=alert(1)>"'}]
   await route.fulfill({json:snapshot})
 })
 await page.getByRole('button',{name:'查看 Python 源码',exact:true}).click()
 await expect(page.getByTestId('python-source-text')).toHaveText('"<img src=x onerror=alert(1)>"')
 await expect(page.getByRole('dialog').locator('img')).toHaveCount(0)
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 const yaml='tasks:\n  - id: unknown_source\n    steps:\n      - step_id: custom\n        action: Custom.Unknown\n'
 await page.getByTestId('yaml-upload').setInputFiles({name:'unknown.yaml',mimeType:'application/yaml',buffer:Buffer.from(yaml)})
 await page.locator('[data-node-id="custom"] .node-title').click()
 await page.getByRole('button',{name:'查看 Python 源码',exact:true}).click()
 await expect(page.getByRole('alert')).toContainText('没有随工作台发布的源码快照')
 await expect(page.getByRole('button',{name:'重新加载',exact:true})).toHaveCount(0)
})

test('palette Python drafts highlight live, export and share a strictly read-only canvas preview',async({page},testInfo)=>{
 await ready(page)
 const originalYaml=readFileSync('public/examples/fulfillment.yaml','utf8')
 const originalPython=readFileSync('../../primitives/python/R2R_FC_VLA_Grasp.py','utf8')
 await page.getByRole('button',{name:'编辑源码 R2R.FC.VLA.Grasp',exact:true}).click()
 const editor=page.getByRole('textbox',{name:'编辑 Python 源码'})
 await expect(editor).toBeVisible()
 await expect(page.getByRole('dialog')).toContainText('原语库 · 可编辑')
 await editor.click();await page.keyboard.press('Control+End')
 const addition='\n# 本地源码草稿\nanswer = 42\nlabel = "<img src=x onerror=alert(1)>"\n'
 await editor.evaluate((el,text)=>{
  const clipboardData=new DataTransfer();clipboardData.setData('text/plain',text)
  el.dispatchEvent(new ClipboardEvent('paste',{clipboardData,bubbles:true,cancelable:true}))
 },addition)
 await expect(page.getByRole('dialog').locator('.cm-line .py-comment')).toContainText('# 本地源码草稿')
 await expect(page.getByRole('dialog').locator('.cm-line .py-number').last()).toHaveText('42')
 await expect(page.getByRole('dialog').locator('img')).toHaveCount(0)
 // Editor history must stay local instead of undoing task/graph operations.
 await page.keyboard.press('Control+z')
 await expect(editor).not.toContainText('# 本地源码草稿')
 await page.keyboard.press('Control+Shift+z')
 await expect(editor).toContainText('# 本地源码草稿')
 await page.screenshot({path:testInfo.outputPath('python-library-edit.png')})
 const downloadEvent=page.waitForEvent('download')
 await page.keyboard.press('Control+s')
 const download=await downloadEvent
 expect(download.suggestedFilename()).toBe('R2R_FC_VLA_Grasp.py')
 expect(readFileSync((await download.path())!,'utf8')).toBe(originalPython+addition)
 expect(readFileSync('../../primitives/python/R2R_FC_VLA_Grasp.py','utf8')).toBe(originalPython)
 expect(await page.evaluate(()=>{const event=new Event('beforeunload',{cancelable:true});window.dispatchEvent(event);return event.defaultPrevented})).toBe(true)
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 await page.locator('[data-node-id="grasp"] .node-title').click()
 await page.getByRole('button',{name:'查看 Python 源码',exact:true}).click()
 const dialog=page.getByRole('dialog')
 await expect(dialog).toContainText('画布 · 只读')
 expect(await page.getByTestId('python-source-text').textContent()).toBe(originalPython+addition)
 await expect(dialog.locator('[contenteditable="true"],textarea')).toHaveCount(0)
 await expect(dialog.getByRole('button',{name:'导出 .py',exact:true})).toHaveCount(0)
 await expect(dialog.getByRole('button',{name:'恢复快照',exact:true})).toHaveCount(0)
 await page.screenshot({path:testInfo.outputPath('python-canvas-readonly.png')})
 await page.getByRole('region',{name:'只读 Python 源码'}).focus()
 await page.keyboard.press('Control+z');await page.keyboard.insertText('cannot edit')
 expect(await page.getByTestId('python-source-text').textContent()).toBe(originalPython+addition)
 await page.keyboard.press('Escape')
 await expect(await source(page)).toHaveValue(originalYaml)
 // Reopening another primitive must not leak or discard this file's draft.
 await page.getByRole('button',{name:'编辑源码 R2R.FC.VLA.Pack',exact:true}).click()
 await expect(editor).not.toContainText('# 本地源码草稿')
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 await page.getByRole('button',{name:'编辑源码 R2R.FC.VLA.Grasp',exact:true}).click()
 await expect(editor).toContainText('# 本地源码草稿')
 page.once('dialog',d=>d.dismiss())
 await page.getByRole('button',{name:'恢复快照',exact:true}).click()
 await expect(editor).toContainText('# 本地源码草稿')
 page.once('dialog',d=>d.accept())
 await page.getByRole('button',{name:'恢复快照',exact:true}).click()
 await expect(editor).not.toContainText('# 本地源码草稿')
 await expect(page.getByRole('button',{name:'恢复快照',exact:true})).toBeDisabled()
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 await page.getByRole('button',{name:'查看 Python 源码',exact:true}).click()
 await expect(page.getByTestId('python-source-text')).toHaveText(originalPython,{useInnerText:false})
 expect(await page.evaluate(()=>{const event=new Event('beforeunload',{cancelable:true});window.dispatchEvent(event);return event.defaultPrevented})).toBe(false)
})

test('simple task goals show the operation sequence without author control wiring',async({page})=>{
 await ready(page)
 const yaml=readFileSync(new URL('../public/examples/simple.yaml',import.meta.url),'utf8')
 await page.locator('input[type="file"]').first().setInputFiles({name:'simple.yaml',mimeType:'text/yaml',buffer:Buffer.from(yaml)})
 await expect(page.locator('.blueprint-node')).toHaveCount(4)
 await page.getByRole('button',{name:'执行',exact:true}).click()
 await expect(page.locator('.vue-flow__edge')).toHaveCount(2)
 await expect(page.locator('.canvas-caption')).toContainText('常驻操作结果链')
 await expect(page.locator('.blueprint-node').filter({has:page.locator('.node-id',{hasText:/^pick$/})})).toContainText('常驻')
 const editor=await source(page)
 expect(await editor.inputValue()).toContain('operations:')
 expect(await editor.inputValue()).not.toContain('R2R.Core.OperationPipeline')
 expect(await editor.inputValue()).not.toContain('channel:')
})


test('single-file and package sources share the editor with clear distribution hints',async({page},info)=>{
 await ready(page)
 await page.getByRole('button',{name:'编辑源码 R2R.Example.Text__demo',exact:true}).click()
 await expect(page.getByRole('heading',{name:/Python · 单文件/})).toBeVisible()
 await expect(page.getByRole('textbox',{name:'编辑 Python 源码'})).toContainText('def serve(')
 await expect(page.getByRole('dialog')).not.toContainText('导出 .py 仅包含当前模块')
 await page.screenshot({path:info.outputPath('single-file-source.png')})
 await page.getByRole('button',{name:'关闭原语源码'}).click()
 await page.getByRole('button',{name:'编辑源码 R2R.Perception.Inference',exact:true}).click()
 await expect(page.getByRole('heading',{name:/Python · 目录包/})).toBeVisible()
 await expect(page.getByRole('dialog')).toContainText('导出 .py 仅包含当前模块')
 await expect(page.getByRole('textbox',{name:'编辑 Python 源码'})).toBeVisible()
 await page.screenshot({path:info.outputPath('package-source.png')})
 await page.setViewportSize({width:1050,height:800})
 await expect(page.getByRole('button',{name:'导出 .py',exact:true})).toBeVisible()
 await page.screenshot({path:info.outputPath('package-source-compact.png')})
})
