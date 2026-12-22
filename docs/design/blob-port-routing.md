# 设计方案：Blob 按端口路由（与 Stream 对称）

> 状态：**待评审**（设计阶段，未动代码）
> 日期：2026-09-09
> 背景：当前 blob 传输绕开端口系统，靠依赖边全量传 + 下标取，脆弱且语义模糊。
> 本方案让 blob 与 stream 对称——同一套端口/隧道声明，只是选择"实时流"还是"完成产物"两种传输语义。

---

## 1. 现状机制全貌（已核实，附代码位置）

### 1.1 生产端：blob 以「步骤」为粒度存储，无端口维度

原语 `execute` 返回后，`res.blobs` 被写入**两处冗余存储**（`task_scheduler.cpp:2437-2463`）：

| 存储 | key/结构 | 用途 |
|---|---|---|
| `global_blob_store_` | `<session_id>_<step_id>` → `vector<Blob>` | 跨节点 RPC 拉取响应 |
| `StepInfo.output_blobs` | `vector<Blob>`（按 step_id 索引） | 本地步骤间传递 |

两者都是**步骤粒度的扁平列表**，不含任何端口标签。`r2r::Blob` 结构体（`types.hpp:56-63`）六字段 `name/data/mime_type/shape/timestamp_us/checksum`——**没有端口字段**。

### 1.2 消费端：靠依赖边全量收集 + 下标取

消费者执行前收集 `input_blobs`（`task_scheduler.cpp:2315-2380`）：

```
for dep_uuid in wait_for_uuids():          # 遍历所有等待信号
    dep_step = 反查 emit_success_uuid / emit_start_uuid == dep_uuid 的步骤
    input_blobs.insert(dep_step.output_blobs)   # 全量拼接，无端口/name 过滤
```

然后整个列表原样下发给 Worker（`task_scheduler.cpp:3053` `req.input_blobs = input_blobs`），Python 侧 `get_blob(index)` **按下标**取（`r2r_worker_stream.py:344-387`）。

### 1.3 三个已确认的缺陷

1. **下标脆弱**：多上游的 blob 按依赖遍历顺序首尾拼接成一个扁平列表。上游改一下产出数量，下游 `get_blob(下标)` 的含义全部错位。语义完全依赖调度器合并顺序，而非声明。

2. **`method: "rpc"` 名不副实**：它唯一的作用是让 scheduler `continue` 掉、**不建 stream 隧道**（`task_scheduler.cpp:1008-1033`）。blob 收集路径（2315-2380）**完全不读 `port_method_of`**——rpc 端口名在 blob 传输中从未被用到。

3. **`emit_start_uuid` 分支是废的**：收集时匹配 `emit_success_uuid || emit_start_uuid`（2329-2330），但步骤的 `output_blobs` 只在**执行完成后**才填（2458）。等 `__start__` 时上游还没跑完，`output_blobs` 必为空 → 该依赖边贡献 0 个 blob。

4. **`name` 全程保留却无人使用**：`add_return_blob(data, name=...)` 的 name 一路保留到消费端 `get_blob_meta(i)["name"]`，但**没有任何路由逻辑按 name 匹配**。它只是可选元数据。

### 1.4 blob 的真实定位（澄清"存在意义"）

blob 与 stream 的本质区别**不是数据大小，是生命周期与时间耦合**：

| | Stream | Blob |
|---|---|---|
| 本质 | 两端**同时在世**的活通道 | 步骤**完成后的产物** |
| 生命周期 | 生产/消费必须并发存活，边产边消费 | 生产者跑完退出，产物留存，下游之后再取 |
| 触发 | 建隧道，pub/sub 推 | 挂 DAG 依赖，消费者惰性拉 |
| 跨节点 | push | pull（消费端节点按需向生产端节点要）|

blob 不可替代的价值：**一次性大产物 + 生产消费生命周期解耦 + 惰性跨节点拉取**。典型场景——`加载模型→部署`、`采集→存盘→后处理`、`推理一次→交下一步`：生产者是算完就退的计算步骤而非常驻数据源，用 stream 硬做会被迫 `background` 常驻、承担丢首帧风险、且生产者一退数据就没。**概念是对的，是实现拉低了它。**

---

## 2. 参照：Stream 已有的端口路由（改造模板）

stream 已经把"按端口/隧道路由"这套做通了，blob 直接对称复用：

1. **归一化**（`task_scheduler.cpp:954-984` `index_io`）：把三种写法（数组/对象/显式数组）统一成 `map<隧道变量名, [{step, primitive_port}]>`。
2. **撮合**（`:991-1005`）：`producers`/`consumers` 两张表靠**相同隧道变量名**配对。
3. **带端口下发**（`:3058-3134`）：从 `__tunnels` 提取 `端口名→topic`，按方向建 `output_topics`/`input_topics` 两张表，塞进 `stream_context` 随 `PythonTaskRequest` 下发。端口名用 `primitive_port` 字段承载，map key 加 `in:`/`out:` 前缀防同名碰撞。
4. **校验**（`plan_validator.cpp:480-535`）：`unknown-port`（端口名必须在 spec 声明）、`unconnected-input`（input 隧道必须有生产者）。producers/consumers 两表已覆盖，blob 注册进同一机制即自动获得校验。

---

## 3. 目标设计：Blob 按端口路由

### 3.1 核心原则

**同一套 `inputs`/`outputs` 端口声明 + 隧道名撮合，`method` 只决定传输语义（stream=活通道 / rpc=完成产物），端口名/type/隧道匹配全部复用。**

改造后 blob 与 stream 完全对称：

```yaml
# 生产者
outputs: { model: "model_link" }        # 端口 model → 隧道 model_link
# spec: outputs:[{name:model, type:bytes, method:rpc}]

# 消费者
inputs:  { weights: "model_link" }       # 端口 weights ← 隧道 model_link
# spec: inputs:[{name:weights, type:bytes, method:rpc}]
```

```python
# 生产者：产出绑定到输出端口
self.add_return_blob(data, port="model")      # 新增 port 参数
# 消费者：按输入端口取，而非按全局下标
blob = self.get_blob(port="weights")          # 按端口取
```

### 3.2 路由载体：给 blob 打「源端口」标签

blob 从生产到消费全程**携带它属于哪个输出端口**。最省改动的载体是复用 `Blob.name` ——但 name 是用户可填的自由字段，不能挪用。**新增一个专用字段 `source_port`** 到 `r2r::Blob`（或包一层 `{port, blob}`），在 `add_return_blob(port=...)` 时写入。

消费端收集时不再全量拼接，而是：
1. 按依赖边找到上游步骤的 output_blobs（沿用现有依赖收集，但只认 `__success__`，废掉 start 分支）；
2. 按 `source_port` + 隧道映射，把 blob 分派到消费者对应的**输入端口桶**；
3. Worker 侧 `get_blob(port="weights")` 从对应桶取。

### 3.3 端口→隧道映射的建立（复用 stream 的 Pass 4）

当前 Pass 4 撮合到 rpc 连接时直接 `continue`（`:1028-1033`）。改为：**记录 blob 连接映射**，与 stream 对称地写进 `__tunnels`（用 `in_blob:`/`out_blob:` 前缀 key，value 含 `primitive_port` + 源步骤 + 源端口），供消费端下发时构建 `blob_context`（对称于 `stream_context`）。

### 3.4 消费端下发：新增 `blob_context`

对称于 `stream_context`（`:3058-3134`），在同一处构建 `blob_context`：
- `input_blobs_by_port`: `{输入端口名: [Blob]}` —— 按端口分好桶，而非扁平列表；
- 下发给 Worker，Python 侧 `get_blob(port=...)` 按端口取；
- **向后兼容**：保留 `get_blob(index)` 的下标取法（不带 port 参数时=旧行为，全量扁平），只是不再推荐。

### 3.5 跨节点

跨节点请求 `request_step_blobs(node, session, step)`（`transport_manager.cpp:332`）目前只带 `session_id + step_id`、响应也无端口信息。改造：
- 响应体 blob 项**增加 `source_port` 字段**（`zenoh_transport.cpp:417-455` 的 JSON 序列化处加一字段）；
- 请求侧不变（仍按 step 拉全部），拉回后在消费端本地按 `source_port` 分桶。
- 这样跨节点只加一个可选字段，协议向后兼容。

---

## 4. 改动点清单（影响面）

| 层 | 文件 | 改动 | 风险 |
|---|---|---|---|
| 数据结构 | `types.hpp:56` | `Blob` 加 `source_port` 字段 | 低（加字段，默认空=旧行为）|
| 管道帧 | `worker_pipe_codec.cpp:48-58` | blob meta JSON 加 `source_port` | 低（加键，读侧 value-or-default）|
| Python 产出 | `r2r_worker_stream.py:390` | `add_return_blob(port=...)` 参数 | 低（可选参数，默认空）|
| Python 消费 | `r2r_worker_stream.py:344-387` | `get_blob(port=...)` 按端口取；保留下标兜底 | 中（新签名 + 旧兼容）|
| 撮合 | `task_scheduler.cpp:1008-1033` | rpc 连接不再 `continue`，记录 blob 端口映射 | 中（改控制流，需回归 stream）|
| 下发 | `task_scheduler.cpp:3058-3134` | 构建 `blob_context`（端口分桶）| 中 |
| 收集 | `task_scheduler.cpp:2315-2380` | 按 source_port 分桶；废 start 分支 | 中 |
| 跨节点 | `zenoh_transport.cpp:417-455` | 响应 blob 加 `source_port` | 低 |
| 校验 | `plan_validator.cpp` / `type_checker.cpp` | rpc 端口纳入 unknown-port / type 检查 | 低（复用现有）|

### 向后兼容策略

- `Blob.source_port` 默认空；空=旧的"步骤级扁平"行为。
- `get_blob(index)` 不带 port 时=旧下标语义，现存原语零改动。
- 跨节点新增字段是**加法**，老节点忽略未知字段。
- 混合集群（新旧节点并存）：新生产者填 source_port、老消费者忽略走下标；新消费者遇老生产者（无 source_port）回落下标。**降级安全**。

---

## 5. 分阶段落地

**阶段 0（本方案）**：设计评审 + 文档如实描述现状（把"依赖边全量传+下标取"写清，标注按端口路由为改进方向）。

**阶段 1（数据结构打通，不改语义）**：`Blob.source_port` 字段 + 管道帧 + `add_return_blob(port=)` 写入 + 跨节点响应带字段。此阶段 source_port 只是"随身携带、暂不用于路由"，全链路先把标签传通。可用标记文件 E2E 验证 source_port 端到端保真。

**阶段 2（消费端按端口取，纯 Worker 侧）**：`get_blob(port=X)` 在 Worker 侧扫描 input blobs、按 `source_port == X` 匹配。下标法 `get_blob(index)` 保留兜底。

> **实现偏移（2026-09-09）**：阶段 1 已证明每个 input blob 到达 Worker 时自带
> `source_port`（E2E 读回 got_port="model"）。故"按端口取"**纯在 Worker 侧即可实现**，
> 无需 daemon 侧建 `blob_context` 分桶——那个桶只有阶段 3 的"隧道名翻译"才真正需要。
> 因此阶段 2 **零 daemon C++ 改动**、风险最小。代价：此阶段 `get_blob(port=X)` 里的 X
> 是**生产者的输出端口名**（source_port 的值），消费者暂时得用生产者的端口名引用；
> 让消费者用**自己声明的输入端口名**引用（经隧道名翻译）留到阶段 3。即便如此，阶段 2
> 已消灭"多上游下标错位"——你按名字点名要哪个端口的 blob，不再靠位置。

**阶段 3（撮合对称）= P1 + P2**：Pass 4 记录 blob 端口映射（消费者用自己声明的
输入端口名取 blob，经路由表翻译到上游输出端口）、废弃无效的 emit_start 收集分支。
已 E2E 验证通过。（原计划的"rpc 端口纳入 type 校验"因 TypeChecker 整体未接管线、
是与 blob 无关的既有死代码，移出本次范围，见 P3 说明。）

> **阶段 3 实现方案（2026-09-09，探查后定稿）**：
>
> **P1 — Pass 4 记录 blob 路由（消费者输入端口 ↔ 生产者输出端口翻译）**
> 现状：Pass 4 撮合到 rpc 连接时直接 `continue`（task_scheduler.cpp:1028-1032），
> 把已算出的 `prod_info.primitive_port` / `cons_info.primitive_port` 配对丢弃了。
> 改为：rpc 连接不建 stream 隧道，但把配对记进**消费者**的
> `params["__blob_routes"]`：`{消费者输入端口: {from_step, from_port}}`。
> 键空间已验证一致——Pass4 的 `CompiledStep.step_id` 与运行期 `sess.steps` 键
> 同为 step_id（task_scheduler.cpp:724/1214）。此表随 unit 的 params_json 下发。
>
> **P2 — 废弃 emit_start_uuid 收集分支**
> blob 收集（task_scheduler.cpp:2329-2330）匹配 success||start，但 start 时上游
> 尚未执行完、output_blobs 必为空，是死分支。改为只认 emit_success_uuid。
>
> **P3 — type 校验（移出阶段3范围，2026-09-09 证伪后决定）**
> 原判断"type 校验已覆盖 rpc"**错误**。核实：`TypeChecker`（type_checker.cpp）
> 逻辑上确实不区分 method（按端口 type 查兼容，rpc/stream 一视同仁），**但它根本
> 没接进任何运行管线**——lint/validate/daemon 全都不调用它，只活在单元测试里。
> 即 stream 和 rpc 的端口 type 校验目前**都是死代码**，不是 rpc 单独缺失。
> 把 TypeChecker 接进管线是与 blob 路由无关、且大得多的独立工程（要定接 lint 还是
> daemon、让 Python 原语 spec 的 type 可达 registry 等）。故 **P3 移出阶段3**，
> 记为独立待办，不在本次 blob 端口路由范围内。阶段3 = P1 + P2。
>
> **运行期消费（Worker 侧）**：消费者拿到 `__blob_routes` 后，`get_blob(port="我的输入端口")`
> 先查路由表翻译成生产者输出端口，再按 source_port 匹配。让消费者用**自己声明的
> 输入端口名**引用（补齐阶段2遗留）。无路由表时回落阶段2行为（按 source_port 直接匹配）。

每阶段独立可验证、可回滚；阶段 1/2 完成即已解决"下标脆弱"，阶段 3 补齐对称性与校验。

---

## 6. 决策（已拍板 2026-09-09）

1. **路由载体**：✅ 新增 `Blob.source_port` **专用字段**。不复用 `name`（避免污染语义）。
2. **消费端 API**：✅ 只做 `get_blob(port="weights")` 按端口取**单个** blob。**不做** `get_blobs(port=)`（一个端口只对应一个产出 blob 的模型）。
3. **type 校验**：✅ 与 stream **一致**——rpc 端口纳入 type_checker，生产端/消费端 type 兼容性检查（阶段 3）。
4. **落地节奏**：✅ 按阶段 1→2→3 **分批持续完成**，每阶段带测试、可独立验证回滚。

### 由决策 2 收敛的语义

「一个输出端口 → 一个 blob」。`add_return_blob(port="model")` 对同一端口多次调用视为错误/覆盖（实现时二选一，倾向报错，防止静默丢数据）。消费端 `get_blob(port="weights")` 返回该端口的那一个 blob（无则 None）。这简化了分桶：`input_blobs_by_port` 是 `{端口名: Blob}` 而非 `{端口名: [Blob]}`。
