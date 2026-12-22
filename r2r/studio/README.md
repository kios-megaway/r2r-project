# R2R Blueprint Studio

Studio 0.8.0 使用 Vue 3、TypeScript 和 Vue Flow 编辑 Task YAML。应用开发者按“启动编辑器 → 导入任务 → 编辑与检查 → 导出 → 运行时验证”的顺序使用；前端集成者再阅读[图与配置语义](../../docs/developer-guide/studio/README.md)。

## 环境与启动

需要 Node.js ≥22.12，依赖由 `package-lock.json` 固定。以下命令从完整工作区根目录执行：

```bash
cd r2r/studio/web
npm ci
npm run dev
```

浏览器打开 `http://127.0.0.1:5173`。开发服务绑定本机回环地址，端口占用时直接报错。首次安装依赖需要 npm registry 或离线缓存。

构建和本机预览在同一 `web/` 目录执行：

```bash
npm run build
npm run preview
```

预览地址为 `http://127.0.0.1:4173`。产物位于 `web/dist/`，使用相对 base，可部署到静态 HTTP 服务器。字体使用本地系统字体，图标和脚本随包提供。请通过 HTTP 打开构建产物。

## 任务编辑流程

1. 从文件菜单导入自己的 YAML，或选择内置示例。内置示例包括综合迎宾、契约驱动仲裁、VLA、前置仓单目标、常驻操作链及实验性 foreach，均为构建时快照。
2. 选择任务，先看业务步骤，再展开需要修改的子流程或服务。普通步骤使用 `action + params`，服务调用使用 `service + request`。
3. 在属性面板填写输入，或通过来源选择器绑定前序命名结果。数据引用、完成依赖和信号条件各有对应连线，选择与业务关系匹配的连接方式。
4. 检查本地问题列表，处理必填字段、类型、来源和依赖错误。编辑高级参数或 YAML 源码后，点击“应用”再继续操作。
5. 导出任务 YAML。需要保留画布位置时另外导出 `.layout.yaml`；需要保存 Python 草稿时单独导出 `.py`。
6. 在真实运行时执行 `r2r lint --config <节点配置>`，并按[应用测试与交付](../../docs/developer-guide/deployment.md)运行任务、检查结果和故障路径。

第一次理解服务与子流程时，可按[示例导航](../../docs/developer-guide/examples.md)选择源码对照。节点、连线、原语源码和旧任务升级的具体操作见[任务编辑说明](EDITING.md)。

保存采用浏览器下载，请将下载文件保存到目标工程。任务、布局和 Python 草稿分别导出。编辑状态保存在当前页面内存中，关闭或刷新前应完成导出。

## 运行与调试

静态编辑器提供导入、检查和导出。需要连接 Daemon 时，按 [Studio Bridge 运行指南](RUNTIME.md)启动本机 Bridge，再显式启用运行功能；Daemon 和模型密钥由服务端管理。

Bridge 的任务启动入口支持简洁 `operations` 任务，提供需求提交、查询、Episode 和绑定图像证据。分层 Task、服务和仲裁图仍按导出配置交给运行时执行，运行面板可以关联已有会话观察状态。具体命令能力及限制以 [RUNTIME.md](RUNTIME.md) 为准。

调试会话支持[数据通道抓包](../docs/developer/channel-capture.md)，可读取输出通道历史、按接收时间对齐样本并导出 TAR；抓取由 Daemon 限时、限速和限容量执行。网络诊断与 Harness 查询入口见[任务编辑说明](EDITING.md#调试查询)。

需要从请求记录创建 YAML 改进候选、比较不可变版本或测试候选时，阅读[候选管理](CANDIDATES.md)。

## 支持范围

| 内容 | 当前行为 |
| --- | --- |
| YAML 编辑与导出 | 无修改时导出原文；局部修改通过 AST 保留其他字段与注释，受影响节点可能重新排版 |
| 高级 YAML | anchor、alias、merge、自定义标签、多文档及非字符串键保留源文，拒绝图编辑 |
| 高级运行语义 | foreach、高级 role/loop/race 和部分信号表达式采用只读投影，可显式修改源码 |
| 数据连线 | 支持对象式 `inputs/outputs`；需要已知 spec 端口和明确类型 |
| 操作任务 | `operations.steps` 投影为顺序链，具体操作语义通过 YAML 编辑 |
| 文件规模 | 文档最大 1 MiB，单任务最多 250 个步骤，文件最多 50 个任务 |
| 界面与布局 | 大图可用节点定位和双击聚焦；宽度小于 740px 时隐藏属性面板，完整编辑使用桌面窗口 |

本地检查依据发布快照，最终有效性由目标 Daemon、实际原语和设备反馈确认。失败订阅与自动恢复关系尚无完整图编辑支持。复杂连线可能交叉，可用聚焦与筛选定位。键盘操作和大图性能范围以实际支持为准。

## 前端开发与验证

源码按以下职责划分：

```text
studio/
  scripts/sync_fixtures.py   # 从仓库静态提取原语契约与示例
  web/
    src/domain/             # YAML、编辑命令、图投影、布局与校验
    src/components/         # 画布、节点与属性面板
    src/data/               # 能力快照、来源与哈希
    public/examples/        # 示例 YAML 快照
    tests/                  # 语义测试
    e2e/                    # 浏览器交互测试
```

更新原语、spec 或示例后，在 `web/` 执行以下命令并重新构建：

```bash
npm run sync-fixtures
npm test
npm run build
npx playwright install --only-shell chromium
npm run test:e2e
```

同步脚本静态解析 Python 声明，动态 spec 标记为未解析，提取过程不加载模型或访问硬件。快照保留来源路径与 SHA。浏览器测试使用无头 Chromium，也可通过 `STUDIO_CHROME=/path/to/chrome` 指定浏览器，输出位于被 Git 忽略的 `web/test-results/`。

需要验证接待图的真实调度时，从 `r2r/` 目录使用已构建的运行时执行：

```bash
python3 -m unittest discover -s studio/tests -p test_task070_example.py -v
```

测试覆盖到访、澄清、业务切换、介绍恢复、展厅讲解与告别，并检查事件抑制和服务复用。完整任务和 Mock 原语见[接待示例](../examples/reception_arbitration/README.md)。

## 局域网预览

在 `web/` 目录构建后执行：

```bash
npm run build
npm run preview:lan
```

其他设备通过本机的局域网 IPv4 地址访问 4173 端口。需要开发热更新时使用 `npm run dev:lan`，端口为 5173；切换前停止占用同一端口的服务。可用 `ip -br -4 addr` 查询当前地址，访问故障时检查路由、AP 隔离和对应端口的防火墙规则。

局域网预览监听所有 IPv4 接口且没有登录鉴权，适用于可信网络。保持 Vite 默认 Host 校验和限定的 CORS 设置。访问者可下载静态站点包含的原语源码；各浏览器的编辑草稿独立保存于内存，运行权限由 Bridge 配置决定。

完成任务编辑后，回到[应用测试与交付](../../docs/developer-guide/deployment.md)验证导出的实际文件。Studio 集成者继续阅读[属性面板与流程接口](../../docs/developer-guide/studio/inspector.md)。
