# 集群安全与节点分组

R2R 0.8.0 通过 Zenoh 发现节点和交换消息，并用节点分组筛选竞价候选。管理 WebSocket 默认监听 `127.0.0.1`，Unix Socket 与 WebSocket 的管理鉴权 `local_auth` 默认开启。集群 RPC 认证和载荷加密按部署需求分别启用，二者默认关闭。这里的管理默认值随包含本轮修复的发行包交付。

| 配置 | 作用 | 部署关系 |
| --- | --- | --- |
| `require_auth` | 校验 RPC 的目标、发送者及完整请求体，并拒绝进程生命周期内的重放 | 参与认证通信的节点统一版本、统一启用并配置相同 `cluster_secret` |
| `groups` | 将竞价候选收敛到指定节点集合 | 作为调度标签使用 |
| `encrypt` | 有可用会话密钥时，用 AES-256-GCM 加密 Zenoh 业务载荷 | 配合 CA 领钥，按兼容明文的策略处理过渡期流量 |
| `role: ca` | 签发、分发和轮换集群会话密钥 | 集群配置一个签发节点，其余使用 `role: node` |
| `local_auth` | 通过本地 token 保护管理命令和相关查询 | 独立于集群认证，适用于 Unix Socket 和 WebSocket |

启用集群认证后，HMAC 密钥和会话密钥分发所用的封装密钥（KEK）均来自 `cluster_secret`。部署时应替换发行配置中的 `CHANGE_ME_shared_cluster_secret`，通过带外渠道向全集群预置同一强密钥，并限制配置文件的访问权限。由于共享密钥以集群为信任单位，节点级权限隔离和单节点凭据吊销由部署层负责。本地管理 token 由 Daemon 另行生成。

---

## 0. 设置 cluster_secret（部署第一步）

启用加密或认证前，将 `cluster_secret` 的占位符替换为**全集群一致的强密钥**。
`r2r secret` 命令读写**工程 config 文件**（本地操作，不连 daemon；改后需重启 daemon 生效）：

```bash
# CA 节点：一键生成随机强密钥（32B CSPRNG → 64hex）并写入 config
r2r secret generate [--config config/node.yaml]

# 读出明文（供拷贝到其他节点；会打印完整值）
r2r secret get

# 其余节点：填入与 CA 相同的值
r2r secret set <从 CA 拷来的完整值>
```

无 `--config` 时自动从当前目录上溯找工程的 config（否则回落 `./config/node.yaml`）。
`secret set` **只替换 `cluster_secret:` 那一行**，不动 config 其余内容。

**带外分发流程**：在 CA 工程执行 `secret generate`，通过 `secret get` 读取密钥，
经受控渠道交付到各节点，再执行 `secret set` 写入。共享密钥的初始信任由这一带外流程建立。

**创建工程时也能直接配**（向导「集群安全 › 集群密钥」页，或 flag）：

```bash
r2r project create ~/myproj --role ca --gen-secret   # CA 工程直接生成随机密钥
r2r project create ~/node2 --cluster-secret <值>      # 其余节点填同值
```

配置中的 secret 以明文保存在 `config/node.yaml` 与 `project.yaml`，部署时限制文件访问权限，并将实际凭据保留在部署环境中。`secret get` 会在终端显示完整密钥，分发时通过受控渠道交付。打包脚本将配置中的 secret 替换为占位符。

---

## 1. RPC 身份校验（require_auth）

### 认证范围

开启 `require_auth` 后，节点间 RPC 使用版本化的 `R2RA1` 认证帧，HMAC-SHA256 绑定目标 selector、发送者、时间戳、nonce 和完整请求体。竞价、任务派发、信号投递、用户原语 RPC，以及文件和 Blob 二进制请求均在处理前验签。缺失签名、内容被篡改、跨目标复用或重复请求会被拒绝。

nonce 由随机发送实例标识和递增序号组成。接收端为每个发送实例维护 4096 位滑动窗口，在窗口内接受乱序，拒绝重复和过旧序号；最多保留 65536 个发送实例，容量用尽时拒绝新实例，空闲超过 601 秒后定期回收。时间戳接受正负 300 秒偏差。重放窗口位于接收进程内存，接收节点重启后重新建立。

密钥申请 `__key_request__` 使用独立的 bootstrap 校验：请求携带 `{uuid, ts, sig}`，CA 验证共享密钥签名并通过 KEK 封装响应密钥。该入口与普通 RPC 的 `R2RA1` 帧分别处理。

### 怎么开

两个节点的 config 里 `security` 段：

```yaml
security:
  cluster_secret: "your_shared_secret"   # 集群内所有节点必须一致
  require_auth: true                     # 默认 false（向后兼容）
```

- `cluster_secret` **带外预置**：部署时写进各节点 config，不经网络传输。
- `require_auth` 默认 `false`，关闭时保留普通请求格式。开启认证的集群统一升级并启用；旧 RPC 认证信封会被拒绝。

### 适用范围

RPC 认证覆盖请求的完整性与共享密钥持有证明。自由数据流、RPC 应答和发现心跳分别沿用其传输与加密策略，发现到节点后仍须通过 RPC 认证才能接受其调用。共享集群密钥提供集群级信任，具体原语的运行权限由部署与 Worker 约束管理。

### 验证判据

secret 不一致时，被调方日志出现 `unauthorized`，且任务**不执行**（标记文件不写出）。
只看「任务失败」不够——要确认日志里有 `unauthorized`，排除「节点本身是坏的」这类
假阳性（见 [测试与证据要求](../../../r2r/CONTRIBUTING.md) 的证据优先原则）。

---

## 2. 节点分组（groups）

### 是什么

给节点打**多值标签**。任务的某个 step 声明 `requirements.group: "X"` 后，
**只有 groups 含 X 的节点**参与该 step 的竞价；其余节点连竞价请求都收不到
（收敛 auction 广播半径）。

分组与已有的定向手段是**互补**的：

| 手段 | 维度 | 稳定性 |
|---|---|---|
| `requirements.uuid` | 单机身份 | 换机即失效 |
| `requirements.type`（morphology）| 硬件形态/能力 | 能力维度，非管理维度 |
| **`requirements.group`** | **逻辑分组/管理边界** | **跨节点更替仍稳定** |

分组解决 uuid/type 都覆盖不了的三件事：auction 爆炸半径收敛、稳定的集合名
（节点重启换 uuid 但同 group 仍在候选内）、多租户行政边界。

### 怎么声明

**节点侧**——manifest 顶层 `groups` 列表（支持多值）：

```yaml
uuid: "robot_arm_01"
morphology:
  type: "Humanoid"
groups:
  - assembly-line-A
  - vision-capable
capabilities:
  - id: "R2R.Vision.Track"
    # ...
```

`r2r project` 生成的 manifest 会带一行 `groups` 注释占位，按需填。

**任务侧**——step 或 role 的 `requirements.group`：

```yaml
tasks:
  - id: "pick_task"
    type: "graph"
    steps:
      - step_id: "grab"
        action: "R2R.Arm.Grab"
        requirements:
          group: "assembly-line-A"   # 只有 assembly-line-A 组的节点竞价
        params: { ... }
```

不写 `group` 的 step 行为不变（全体有能力节点竞价）。

### 查看

`r2r list nodes` 在行尾以 `[groupA,groupB]` 显示各节点分组（本机从 manifest，
远程从心跳同步）。`r2r describe`/JSON 输出含 `groups` 字段。

### 实现要点（贡献者）

分组属于**节点级属性**，在**竞价候选阶段**过滤节点
（`collaboration_manager.cpp::auction_task`：不在组内的 peer 直接跳过，不发竞价
请求），被调方 `handle_bid_request` 再自检一次做纵深防御。STSA bidder
（`stsa_bidder.cpp`）将 `group` 与 `type`/`uuid` 一并列入**豁免键**，由节点级筛选处理；
profile constraints 负责能力约束，混入 `group` 会触发「未识别约束」并被 REJECT。分组标签随心跳
`grp` 字段传播，不做 Zenoh key-expr 传输级分区（那会切断跨组竞价广播）。

---

## 3. 机器人描述（robot）：型号与名称

### 是什么

manifest 顶层 `robot` 块描述「这台是什么机器人、叫什么」：

| 字段 | 含义 | 谁用 |
|---|---|---|
| `vendor` | 厂商，如 `Unitree` | 原语 spec `compatible` 匹配（`requirements.robot`） |
| `product` | 产品，如 `G1` | 同上；只写厂商的兼容条目匹配该厂商全部产品 |
| `name` | 用户自命名，如 `alpha` | 任务 `requirements.name` 定向，是 `requirements.uuid` 的补充 |

与已有定向手段的关系：

| 手段 | 维度 | 稳定性 |
|---|---|---|
| `requirements.uuid` | 单机身份（给机器认） | 换机即失效 |
| `requirements.name` | 单机身份（给人记） | 改名即失效；集群内须唯一 |
| `requirements.robot` | 机型（厂商/产品） | 同型号可互换 |
| `requirements.group` | 逻辑分组 | 跨节点更替仍稳定 |

### 怎么声明

**节点侧**：

```yaml
uuid: "robot_arm_01"
robot:
  name: alpha        # 可选，集群内应唯一
  vendor: Unitree    # 声明型号时必填；只写厂商覆盖该厂商全部产品
  product: G1        # 可选，填写具体产品型号
# 也可简写型号：robot: "Unitree/G1"（简写不含 name）
```

`r2r project create <dir> --robot-name alpha --vendor Unitree --product G1` 直接写入；
不给则 manifest 留注释占位。`project create/edit` 向导里「机器人 robot」子菜单可改三项。

**任务侧**：

```yaml
steps:
  - step_id: "walk"
    action: "R2R.Motion.Walk"
    requirements:
      name: "alpha"                 # 只派给名为 alpha 的节点
      # robot: "Unitree/G1"         # 一般不用写：原语 spec.compatible 会自动注入
```

`name` 与 `uuid` 可叠加，两者都写须指向同一节点，否则该步骤竞价失败。

`robot` 可以只填写 `name`，用于命名尚未声明型号的节点。填写型号时应同时提供非空的 `vendor`；`product` 用于进一步确定产品，格式错误会在加载工程时报告。原语的 `compatible` 与任务的 `requirements.robot` 共同约束执行位置，最终按两者交集选择节点，执行前再按本机契约复核。审核中的 `model_binding` 会展示这些约束，具体规则和通用原语写法见[原语适配机型](../primitives/primitive-spec.md#12-可选字段compatible适配机型)。

Manifest 中的型号属于部署配置，通常应由设备维护者根据实机填写；相机 ID、序列号等外设身份则由原语参数和设备访问逻辑处理。

### 名称重复的处理

节点名称由用户配置。集群按「发现同名即告警、歧义引用即拒绝」处理名称冲突：

- **daemon 日志**：心跳发现某对端与本机同名，打一条 warn（每个对端只告警一次）：
  `机器人名称 'alpha' 与节点 <uuid> 重复；requirements.name='alpha' 将因歧义失败，请改名`。
- **`r2r list nodes`**：同名节点都标红 `(名称重复)`；JSON 里带 `name_conflict: true`。
- **竞价**：`requirements.name` 命中多个节点（含本机）时直接失败，原因
  `Robot name 'alpha' is ambiguous (held by ...)`，**不随机挑一个**——把任务派到「同名的另一台」
  比不派更糟。名称不存在时失败原因为 `No node named 'alpha'`。
- 重名不影响其它调度：不带 `requirements.name` 的任务照常竞价。

### 查看

`r2r list nodes` 行尾显示 `名称  厂商/产品`；JSON 输出含 `name`、`robot: {vendor, product}`。

### 实现要点（贡献者）

- 类型与匹配规则在 `r2r_core/include/r2r/core/robot_model.hpp`（`RobotModel`、`robot_compatible`）。
- 随心跳传播：`rv`/`rp`/`rn` 字段（未声明则省略，兼容旧节点），落到 `PeerInfo`/`PeerNode` 的
  `robot_vendor`/`robot_product`/`robot_name`。
- 过滤在 `collaboration_manager.cpp::auction_task` 候选阶段（`name` 解析成唯一 uuid、`robot`
  跳过不兼容 peer），`handle_bid_request` 再自检。`robot`/`name` 已加入 `stsa_bidder.cpp` 豁免键。
- 注入在 `task_scheduler.cpp` 竞价循环：`catalog_->describe(action)` 取 `compatible`。

---

## 4. 机器人经算力设备接入集群（网关拓扑）

本节网络配置使用文档专用地址表示拓扑，实际部署时应替换为对应网卡和节点地址。

### 场景

```
机器人A ─有线─ 算力B ═WiFi═ 算力C ─有线─ 机器人D
198.51.100.2      198.51.100.1 | 192.0.2.2   192.0.2.3 | 198.51.100.1   198.51.100.2
```

每台机器人接入各自的有线网，算力设备一口连接机器人、一口连接无线局域网。
A 与 D 可在各自网段使用相同的出厂 IP。算力设备作为 Zenoh 转发节点：机器人以 `client`
模式连接本机算力设备，算力设备之间以 `peer` 互连，通过 Zenoh 应用层逐跳转发，
保留机器人原有的 IP 与路由配置。

### 配置

**机器人（A、D）**——client，只连本机算力设备的有线口：

```yaml
network:
  interface_ip: "198.51.100.2"
  zenoh:
    mode: "client"
    connect: ["tcp/198.51.100.1:7447"]
```

**算力设备（B）**——两个网口都监听，显式连对端算力设备的 WiFi 地址：

```yaml
network:
  interface_ip: "192.0.2.2"          # 上报给集群的地址；必须在 listen 里
  zenoh:
    mode: "peer"
    listen: ["198.51.100.1", "192.0.2.2"]   # 有线口给机器人，WiFi 口给其它算力设备
    connect: ["tcp/192.0.2.3:7447"]      # 对端算力设备（C 可留空，由 B 主动连）
```

用脚手架生成：`r2r project create <dir> --interface-ip 198.51.100.2 --mode client --connect tcp/198.51.100.1:7447`
（机器人）；`--interface-ip 192.0.2.2 --listen 198.51.100.1,192.0.2.2 --connect tcp/192.0.2.3:7447`
（算力设备）。向导「网络」子菜单也可改这几项。

算力设备之间建议显式 `connect`，不要只靠组播发现：多网卡机器上组播可能从错误的网口发出。
多台算力设备时，每台 `connect` 到至少一台其它算力设备即可连成网。

机器人名称（`robot.name`）照常写在机器人自己的 manifest 里，任务用 `requirements.name`
定向，见 [§3](#3-机器人描述robot型号与名称)。

### 已验证（单机 network namespace 模拟，2026-10-10）

| 项目 | 结果 |
|---|---|
| 发现 | 四节点互相可见；`list nodes` 里 A、D 都显示 198.51.100.2，不冲突 |
| 按名称跨端派发（A/D/B 各向四个目标） | 12/12 落在目标节点（按执行进程所在 netns 核对） |
| Blob 跨两跳（A→D、D→A、A→C；64B / 1MiB / 8MiB） | 9/9 大小与端口正确，8MiB 约 1.7s |
| B 停机 | A 本地任务照常；发往 C/D 的任务明确 FAILED，不挂起 |
| B 重启 | 约 5s 内 A 自动重新接入，跨端派发恢复 |

复现脚本：`tests/mesh_gateway/run_mesh.sh`，通过 user namespace 以普通用户身份运行。

### 已验证（两台真机，2026-10-11）

记录中的设备 B、C 部署于两台物理主机，彼此通过局域网连接；机器人 A、D 各位于一个只有
198.51.100.0/24 的网络命名空间里（无默认路由、访问不到局域网），同为 198.51.100.2。

| 项目 | 结果 |
|---|---|
| 发现 | 4/4 节点互相可见 |
| 按名称跨端派发（A/B/D 各向四个目标） | 12/12 落在目标节点（按执行进程所在 netns 核对） |
| Blob 跨两跳（A→D、D→A、A→C；64B / 1MiB / 8MiB） | 9/9 正确，8MiB 2.2–7.2s |
| B 停机 | A 本地照常；发往 C/D 0–1s 内明确 FAILED；D 侧不受影响 |
| B 重启 | 约 3s 内 A 重新接入，派发恢复 |

> 同一台机器上另起测试 daemon 时，设 `R2R_STATE_FILE` 与 `XDG_CONFIG_HOME` 到独立目录。
> 这样每个测试 daemon 使用独立的工程状态；启动配置的解析顺序为 state 记录、命令行 config、空态。

### 链路诊断与跨公网接入

通过 `r2r network status --json` 或 SDK `network_status()` 查询配置的端点、RPC 探测 RTT/失败比例和文件实测吞吐。后台探测有全局频率限制，查询读取缓存。跨公网使用 VPN 或可达的独立 Zenoh router；daemon 仅接受 `peer/client` 模式。文件传输支持有界并发窗口，与旧节点协作时自动使用串行模式。完整字段、开销和部署方式见[跨网段协作与链路诊断](../../../r2r/docs/developer/networking.md)。

### 链路运行与部署验收

- 算力设备是机器人的唯一出口：B 停机期间，A 保持本地任务运行，跨节点请求按失联规则报错。
- A↔D 的流量经过两台算力设备和 WiFi，发送频率与大数据流容量应匹配实际无线带宽。
- 已在双机有线局域网中完成链路验证。目标部署的验收应覆盖无线链路丢包、漫游、断连重连及设备控制回执。

---

## 5. 载荷加密（encrypt）

### 加密范围

开启 `encrypt` 且发送端已持有效会话密钥时，Zenoh 业务载荷使用 AES-256-GCM，包括 RPC、跨节点数据流、Blob 和文件传输帧。GCM 标签用于校验密文完整性。RPC 请求同时通过 `require_auth` 校验目标和请求体，两项配置承担不同职责。

当前实现采用兼容明文的迁移策略：发送端在领钥完成前使用明文，接收端接受非加密帧；加密帧须匹配有效密钥并通过 GCM 校验，校验失败时丢弃。严格保密的部署通过 VPN/TLS 隧道及网络访问控制保护链路，并检查持钥状态和实际流量。

发现心跳 `r2r/nodes/*/status` 留明文，用于自举与通告当前 `kid`。`__key_request__` 入口也留明文，其应答中的会话密钥另由 `cluster_secret` 派生的 KEK 封装。

### 怎么开

```yaml
security:
  cluster_secret: "your_shared_secret"   # 全集群一致
  encrypt: true                          # 默认 false
  role: "node"                           # 集群里须恰好有 1 个 role: ca（见 §4）
```

业务载荷开始加密的条件是 CA 已签发密钥且本节点已领到。可通过 `key status` 检查当前 `kid` 和持钥状态；领钥等待期间仍按上述明文兼容策略通信。

### 边界

- **同机数据流走共享内存旁路（SHM），不加密**——它根本不上网络。只有跨节点
  （Zenoh）的数据流才加密。
- 轮换窗口保留最近 3 把密钥：轮换瞬间的在途密文仍可用旧钥解，不中断。

---

## 6. CA 密钥体系（role: ca）

### 角色与领钥

集群里指定**一个** `role: ca` 节点作密钥签发者，其余 `role: node`。CA 生成集群
**会话密钥**（随机 32B + 单调递增的 `key_id`/代号）。node 启动后：

1. 靠心跳发现 CA（心跳带 `role: ca` + 当前 `kid`）；
2. 后台线程向 CA 发 `__key_request__`（带 `cluster_secret` 的 HMAC 签名）；
3. CA 校验签名 → 回**KEK 封装**的会话密钥 → node 解封持有 → 开始加解密。

**CA 只在「新节点加入」和「密钥轮换」时必须在场**，签发完可下线——已持钥节点
之间的加解密不经 CA。CA 不在线时，新节点的领钥线程空转重试（不失败退出），
直到 CA 恢复。

### 新节点按当前密钥状态接入

心跳持续广播**当前 kid 状态**。新节点发现 CA 后，将远端 kid 与本地持钥状态比较，
对缺失的当前密钥发起领钥请求。节点可在任意时刻加入，并在后续心跳与领钥轮询中
完成同步。心跳周期为 500ms，领钥线程按 1s 周期轮询。

### 自动轮换

CA 可配置定时自动轮换会话密钥：

```yaml
security:
  role: "ca"
  key_rotation_enabled: true       # 默认 false
  key_rotation_interval_s: 3600    # 周期(秒)，最小夹到 60s
```

到点 CA 生成新 `key_id`，各 node 靠心跳发现 kid 变化自动领新钥（同接入机制）。
**周期别太短**：必须 ≫ 心跳周期（500ms），否则节点来不及领新钥就被轮换窗口
（只留最近 3 把）淘汰，会短暂断连。正常运维轮换是分钟/小时级。

### 密钥相关 CLI

```bash
r2r> key status         # 本节点角色 / 当前 kid / 是否持有效钥
r2r> key issue          # 签发/轮换会话密钥（仅 CA；手动触发一次轮换）
r2r> key verify <uuid>  # 验证某节点是否持有当前有效集群密钥
r2r> key verify-all     # 验证集群内所有已知节点
```

> 非 CA 节点通过后台线程自动领钥，轮询周期为 1s。

### 伪造节点防护

CA 要求领钥请求证明持有 `cluster_secret`，并以 KEK 封装响应中的会话密钥。领钥与加密业务帧解密均要求持有有效密钥，鉴权失败的领钥请求会被拒绝。开启 `require_auth` 的节点还会在执行竞价、派发和其他 RPC 请求前验签。发现流量与兼容明文流量继续遵循各自策略。

持有共享密钥即进入集群信任范围。密钥泄漏后应更换 `cluster_secret` 并统一更新节点配置。

---

## 7. 本地接入鉴权（local_auth）

Daemon 的 Unix Socket 与 WebSocket 共用命令级鉴权。开启 `local_auth` 后，修改操作以及会话、任务定义、原语契约、资源、步骤、调试、抓包、网络和资源监控查询均要求 `params.__token`：

```yaml
security:
  local_auth: true    # 默认 true
```

Daemon 启动时生成随机 token，写入 `$XDG_CONFIG_HOME/r2r/token_<socket标签>`，未设置该目录时使用 `~/.config/r2r/`，文件权限为 `0600`。socket 标签由 socket 路径中的 `/@:.` 替换为下划线生成。同一用户的 CLI 与 Python 管理客户端按 Socket 自动读取文件并注入 token；文件必须由当前用户持有，组用户和其他用户均无访问权限，且为普通文件。Daemon 每次启动轮换 token，SDK 在每次请求时读取当前文件。显式凭据优先级为 CLI 的 `--token` 或 SDK 的 `token` 参数，其后依次为 `R2R_LOCAL_TOKEN`、`R2R_LOCAL_TOKEN_FILE` 和自动发现的文件。

管理 WebSocket 的监听地址由 `network.visualization.host` 配置，默认 `127.0.0.1`。远程部署显式设置目标监听地址，客户端通过 `--url` 与 `--token` 或环境变量提供凭据。跨越不受信任网络时，通过 SSH 隧道、VPN 或提供 TLS 的反向代理保护传输。`network.interface_ip` 继续用于 Zenoh 通信。

`status` 和节点概要查询保持原有行为，读取会话、配置、资源等管理数据时仍应提供 token。WebSocket 连接先发送带有效 token 的命令后接收受保护的任务通知，之后每条管理命令继续单独校验。完整请求与错误响应见[外部 API 与资源管理](../api/resources.md)。

---

## 8. 心跳频率与规模

心跳与发现采用**全网状**拓扑：每个节点发布自身状态，并订阅其他节点，聚合投递
复杂度为 O(N²)，周期为 **500ms**。扩展集群时应观测心跳回调的 CPU 开销、JSON
解析和时钟软校准耗时，并同时记录网络流量，再根据负载调整心跳频率。

---

## 9. 各能力如何配合

- **分组** 收敛「谁参与竞价」（效率/管理维度）。
- **身份校验** 决定「谁的调用被信任」（认证维度）。
- **加密** 在持有有效会话密钥后保护业务载荷，链路保密要求同时结合明文兼容策略配置。
- **本地鉴权** 保护「谁能操作本机 daemon」（本地接入维度，与集群间安全正交）。

部署时分别配置集群认证、载荷加密、分组及本地鉴权。使用载荷加密的集群配置一个 `role: ca`，其余节点统一 `require_auth: true` 与 `encrypt: true`，并按运维要求启用 `key_rotation_enabled`，管理接入沿用默认开启的 `local_auth`。

### 用 `r2r project` 一键配置

`r2r project create` 的向导有「集群安全」页，或用非交互 flag：

```bash
r2r project create ~/myproj --role ca --encrypt --require-auth \
    --key-rotation --rotation-interval 3600
```

生成的 `config/node.yaml` 带完整 security 块（`cluster_secret` 为占位符，**部署时必改**）。
