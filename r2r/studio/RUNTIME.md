# Studio 在线运行

Studio 保留纯静态、离线编排模式。需要执行任务时，额外启动一个本机 Bridge，
由它提供构建后的网页和受限的运行接口。无需向浏览器提供 daemon 密钥，
也没有第二套执行引擎：所有动作、READY、结果与 Milestone 仍由现有运行时负责。

## 启动

从 R2R 子仓运行，先启动已有 daemon 并确认原语目录、任务配置及 Worker 正常。
Bridge 不自动启动 daemon，也不加载模型或部署原语。

```bash
python3 -m venv .local/studio
. .local/studio/bin/activate
python -m pip install websockets PyYAML

cd studio/web
npm ci                 # 已安装依赖时可省略
npm run build
cd ../..

# 使用与目标 daemon 对应的既有 local_auth token。不要写进项目、URL 或 YAML。
read -rsp 'Daemon token: ' R2R_DAEMON_TOKEN; echo
export R2R_DAEMON_TOKEN

# Studio 独立访问令牌。仅复制到网页连接框，不要共享到公共日志。
export R2R_STUDIO_TOKEN="$(python3 -c 'import secrets; print(secrets.token_urlsafe(32))')"
printf '%s\n' "$R2R_STUDIO_TOKEN"

python3 studio/runtime_bridge.py \
  --port 4186 \
  --daemon-url ws://127.0.0.1:30928 \
  --evidence-root /absolute/path/to/milestone/artifacts
```

浏览器打开 `http://127.0.0.1:4186`，点击 **运行**，输入 Studio 令牌，点击 **连接运行时**。
这里用 4186 避开已有的静态预览端口；Bridge 默认端口是 4180，可自行指定空闲端口。
Bridge 单独依赖 `websockets`；读取 YAML 格式的候选测试环境配置还需要 PyYAML。公共 SDK 的标准管理客户端不依赖这两个包。启动脚本从运行时源码中的 `llm_agent/` 读取客户端实现。
不提供 `--evidence-root` 仍可执行和查询，但图像证据标为不可用。

`--evidence-root` 必须与 **执行节点全局 Milestone 配置的 artifact_dir** 对应，不是
前端传入的目录。Bridge 应和 daemon、证据目录位于同一台可信主机。图像证据不读取远端 URL，
不在浏览器配置模型 API Key，不推测用户目录。

## 使用路径

1. 导入任务或选择“内置目标 · 简洁操作任务”。内置例子是模拟动作，生产环境须替换原语。
2. 点击运行面板的 **启动当前任务** 并确认。页面先调用 daemon validate，再启动一次。
3. 资源实际初始化后显示 READY。TaskService 已启动不等于动作资源已 READY。
4. 在“本次需求”写 YAML / JSON 对象，如 `target: bottle`。字段由所选业务原语约定。
5. **提交需求** 会再次确认，生成一个稳定 request_id，并且只提交一次。
6. 查看本单执行中/成功/失败/取消/结果待确认。session 仍可常驻处理后续需求。
7. 点击 **刷新请求记录**，查看本会话各请求的操作结果、Milestone 和 Flow revision。
8. 有有效证据时点击 **查看证据**：显示绑定本请求的图像、判据和模型标识。

只有简洁 `operations` 任务可以由此面板启动。有限 DAG、显式 OperationPipeline、
foreach 等仍保留原运行入口，不会被页面偷偷转换成 operations。

版本化任务可导入 `flow_assets.py plan` 生成的、含明确 task.id 的 JSON 快照；
版本化任务须保留这个单个 JSON plan 原文，不要先转 YAML 或包进 tasks 数组。
浏览器把原 JSON 文本交给 Bridge 解析，保留内容锁里的整数/浮点/负零类型；
Bridge 不替换或生成 Flow metadata，daemon 会独立核对。未版本化任务照常可运行，
不会虚构 revision。内容锁不是审批；是否允许真实动作仍由操作人员负责。

### 编辑和执行分离

- 未应用 YAML 修改或尚未部署的 Python 页面草稿会阻止“启动当前任务”，避免执行另一份代码。
- Python 编辑仍为本地草稿/下载，不提供写盘、热更新或部署 API。
- 启动后会话与当前画布独立。切换任务、修改 YAML 不会修改已运行的任务。
- 画布继续展示编排关系，不显示未经 runtime 事件确认的节点运行色。
- “运行”按钮仅打开面板；载入网页、导入配置和切换 tab 不会触发执行。

## 断线、重连和未知结果

启动 context_id 和提交 request_id **在请求发出之前**保存到浏览器 localStorage。
只保存最近 50 条身份，不保存令牌、需求内容、模型凭据或图像。存储不可用时阻止执行。
刷新后必须重新连接；恢复的记录先标 UNKNOWN，不把旧页面的“成功”当成当前查询结果。

- 启动响应丢失：点击 **查询启动结果**，按原 context_id 找会话；不会再发 start。
  暂时找不到或结果不唯一时继续保留未知，可由运维核对后手动关联 session_id。
- 提交响应丢失或查询超时：保留原 request_id，只查询，不换 ID 重发。
- NOT_FOUND、已关闭会话或 daemon 重启不证明动作没发生；需要人工核实。
- 存在未确认请求时，页面不允许自动进入下一单。
- 运行时返回 RECOVERY_REQUIRED 后，不开放页面“重试/恢复”。
- 关联已有会话可以查询状态及历史。历史结果从 daemon 审计读取，不从页面缓存伪造。
- **断开连接、解除关联、关闭页面都不停止机器人**。本面板不暴露全局 cancel，
  也不把浏览器取消网络请求解释成物理停止。

轮询为 1.5 秒间隔、同面板不重叠调用。页面不可见时暂停轮询；历史/证据按需手动读取。
关联其他会话或断开后，迟到的状态响应不能覆盖当前会话。

## 访问边界

Bridge 默认仅绑定 127.0.0.1，要求独立 Studio Bearer token（至少 24 字符）、精确 Host、
精确 Origin 和 JSON POST。无宽泛 CORS、无 cookie 自动认证、无任意 daemon 命令代理。
命令白名单不包括 cancel、文件写入、代码运行、任意路径或外部证据 URL。

局域网试用必须显式指定监听和网页来源，例如：

```bash
python3 studio/runtime_bridge.py --host 0.0.0.0 --port 4186 \
  --origin http://<本机局域网IP>:4186 \
  --daemon-url ws://127.0.0.1:30928 \
  --evidence-root /absolute/path/to/milestone/artifacts
```

这是本机开发/可信隔离网络工具，不是公网服务。HTTP 不提供传输加密；涉及跨网访问时
使用 SSH 隧道或受控 HTTPS 反向代理，不通过路由器映射到公网，不关闭防火墙。
反向代理须保留对应 Host，并将 `--origin` 配置为外部精确 HTTPS origin。
不同域名或端口的静态网页不能直接调用此 Bridge；应从 Bridge 或同源代理打开网页。

持有 Studio token 的人拥有此 daemon 的本面板执行权限；本轮不是多租户系统，没有
用户角色、分级审批、会话归属 ACL。令牌仅保留在页面内存，断开后清除。
认证失败后应检查配置，不自动降级成无认证。

证据回看先取得 daemon 登记的本会话请求 Episode，再核对 evaluation_id、动作关联、
报告/图像 SHA-256；拒绝路径穿越、符号链接、跨请求引用、缺失和内容不一致。
页面只获得必要判据、模型标识与图像，不获得磁盘路径、provider 原始 trace 或全局配置。
这些校验证明本地记录一致，不证明相机或模型硬件来源真实性。

## 测试

```bash
python3 -m unittest discover -s studio/tests -v
cd studio/web
npm test
npm run build
STUDIO_TEST_PORT=4397 CI=1 npm run test:e2e
cd ../..
python3 llm_agent/tests/e2e/run_studio_runtime.py --report-dir /absolute/new/studio-report
```

最后一条使用隔离 daemon/Worker、真实 HTTP Bridge 和 Chrome，验证 READY、
资源复用、单次提交、Episode、图像证据和失败门禁。机器人、相机、VLA/VLM 是模拟原语。
需要本机 Chrome、Studio 的 Playwright 开发依赖以及 E2E Python 依赖；不连接生产机器人。
截图、日志和结果见父仓 `test_reports/2026-09-21_studio-runtime/run-01/`。

## 可选候选验证

增加 `--candidate-db` 可启用改进候选；`--test-environments` 配置明确的模拟/实机测试目标。
详见 [CANDIDATES.md](CANDIDATES.md)。未配置测试环境时不回退到当前 daemon 自动执行。
