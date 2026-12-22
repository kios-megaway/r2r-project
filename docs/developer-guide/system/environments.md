# 命名环境：多 Python 版本 / venv 隔离

原语需要单独的 Python 版本或依赖时，可部署到命名环境。例如，默认环境继续使用 Python 3.10，将需要 Python 3.11 和 NumPy 2.x 的视觉原语放进视觉环境。Daemon 为每个环境启动独立的 Worker 池，按原语归属把步骤派发到使用对应解释器和 venv 的 Worker。

使用 0.8.0 完整发行包时，可从随包提供的 Python 3.9–3.12 中选择命名环境所需的版本，默认环境使用 3.10。实际解释器与 Worker 版本记录在包内 `ENVIRONMENTS` 和 `VERSION` 中。源码构建则以 CMake 选中的 Python 确定默认 ABI。

> 前置：先读 [配置模型](configuration-model.md) 与 [原语 spec 规范](../primitives/primitive-spec.md)
> 建立「原语 / 任务 / manifest」的基本认知。

## 1. 目录即环境（核心机制）

环境由**原语文件所在的目录**决定：

```
primitives/python/               ← 默认环境（env=""，使用默认 Worker 对应的 Python）
  R2R_Test_Marker.py
venvs/vision-py311/primitives/   ← 命名环境 "vision-py311"
  R2R_Vision_Probe.py
venvs/audio-py310/primitives/    ← 命名环境 "audio-py310"
  R2R_Audio_ASR.py
```

Daemon 启动时扫描默认目录和各命名环境目录，按原语文件所在的位置确定其运行环境。任务派发时使用该环境的 Worker 池。

### spec.environment 与目录：两个并存的职责

原语 spec 里的 `environment` 字段**不会被目录取代**，两者职责不同：

| | 来源 | 用途 |
|---|---|---|
| **目录** | 文件在哪个 `venvs/<env>/primitives/` | 运行时定位（路由到哪个 worker + venv） |
| **`spec.environment`** | 作者在 spec 里声明 | 原语的权威声明，供分发 / 上层调度决策 |

daemon 与 `lint` 会**交叉校验**二者：

- 两者都非空且**不一致** → 报错（`lint` 报 `CONFLICT_ENV_DIR`，daemon 拒绝加载该原语）。
  说明原语放错了目录，或声明写错了。
- `spec.environment` **省略** → 按原语所在目录确定环境（兼容默认目录里大量无声明的现有原语）。

所以推荐：命名环境的原语在 spec 里也写上 `environment`，与所在目录保持一致——既是
文档说明，又能被 `lint` 兜住放错目录的情况。

## 2. 配置：声明一个环境

在 daemon 配置的 `extensions.environments` 下声明：

```yaml
extensions:
  python_primitive_dir: "../primitives/python"   # 默认环境目录
  worker_pool_size: 4                            # 默认环境固定 4 个 Worker
  worker_pool_max: 16                            # 全节点总上限（含所有命名环境）
  worker_idle_timeout_ms: 60000                   # 动态超额 Worker 空闲回收；0 禁用
  environments:
    - name: vision-py311
      python_worker_bin: bin/r2r_worker_py311     # 该环境的 worker 可执行体（预构建）
      venv_site: ../venvs/vision-py311/lib/python3.11/site-packages
      pool_size: 2                                # 此环境固定 2 个 Worker
      # primitive_dir 可省略：默认按约定推导 ../venvs/vision-py311/primitives
```

字段如下，路径统一相对**配置文件所在目录**解析：

| 字段 | 说明 |
|------|------|
| `name` | 环境名，被原语 spec 的 `environment` 与目录名引用 |
| `python_worker_bin` | 该环境的 worker 可执行体路径。**必须预构建**（见 §5），不存在则 warn 并跳过该环境 |
| `venv_site` | venv 的 `site-packages` 绝对路径 → 决定 worker 的 `PYTHONPATH` 前缀 |
| `python_home` | 可选 → worker 的 `PYTHONHOME` |
| `primitive_dir` | 该环境的原语目录。省略则按约定推导 `../venvs/<name>/primitives` |
| `pool_size` | `>0` 为该环境固定数量；`0` 或缺省：全局动态模式下基线 1、按需扩容；固定模式下沿用默认环境固定数量 |

所有环境的基线之和必须不超过 `worker_pool_max`，否则初始化失败。此上限现在是
**全节点共享的总上限**；依赖旧版逐环境上限的配置应按各环境需求合计设置总预算。
指定环境未定义或启动失败时，运行时返回明确错误并保留原环境选择。

### Worker 扩缩与亲和性

`extensions.worker_cpu_cores` 可统一指定默认、命名环境和 Native Worker 的启动 CPU 范围。
`daemon.cpu_cores` 单独设置 daemon 的范围。Worker 分配在创建进程时应用，覆盖扩容和补建；
省略时沿用 daemon 原始启动范围。分开绑核的配置及 `taskset`、cpuset 边界见
[CPU 亲和性](../tasks/step-graphs.md#cpu-亲和性)。

- 不设置 `worker_pool_size`（或为 0）时，默认环境启动 `worker_pool_min` 个 Worker，
  空闲 Worker 用尽时按需扩容；显式固定数量及 `R2R_WORKER_COUNT` /
  `R2R_PROCESS_POOL_SIZE` 保留固定桶语义。节点总上限始终生效。
- 每秒巡检死亡的空闲 Worker，并补齐各环境基线。扩容使用共享剩余预算，预留其它环境
  缺失的基线槽位；总预算用尽时等待可用进程，任务取消可以中止等待。
- 默认将超出环境基线、连续空闲 60 秒的进程回收；`worker_idle_timeout_ms: 0` 禁用。
  忙 Worker 和常驻原语不会被空闲回收。回收进程会释放其模型缓存；重视热模型保留时可
  增大超时或禁用。当前调度依据为 Worker 池预算和环境基线，RAM、显存与 CPU 压力由部署侧监控。
- 桶内优先选择成功执行/预加载过同一原语的空闲 Worker，采用**软亲和**复用缓存，热 Worker 忙时可选择其他进程。固定 PID、GPU 或硬件独占需通过专门的资源分配机制管理。初始化配置改变会先清理旧资源
  再加载新资源；未传 `init_config` 则保留预加载配置，显式 `{}` 切回默认配置。
- `cpu_cores` / `cpu_exclude` 对 Python / Native Worker 现有线程统一生效，新线程继承；
  预加载同样传递步骤策略。执行/预加载结束后统一恢复，包括模型缓存中的线程池。
  CPU 范围受启动分配和当前内核约束限制；严格校验与边界见
  [CPU 亲和性](../tasks/step-graphs.md#cpu-亲和性)。
- `warmup` 清缓存操作在执行、describe、preload 调用排空后进行。池忙时立即返回错误，
  不会向正在执行常驻原语的管道插入清理请求；先取消相关任务再重试。

## 3. `r2r env` 命令族

管理 venv 环境，全部**纯本地操作、不连 daemon**（与 `lint`/`new` 同类）。venvs 根目录
默认为当前目录下的 `venvs/`，可用全局 `--venvs-dir <dir>` 覆盖。

### create — 建环境

```bash
r2r_cli env create vision-py311 --python 3.11
```

建 `venvs/vision-py311/`（`python -m venv --copies`）+ 空的 `primitives/` 目录，算出
site-packages，并**打印需手动补进 config 的片段**。`--python` 接受版本号（`3.11`）或
解释器路径（`/usr/bin/python3.11`），默认当前 `python3`；`--force` 重建 venv，
**保留 `primitives/` 里已放的原语**（只重建 venv 部分，不再整目录清空）。

> `create` 读取 config 后输出待添加的配置片段，由开发者显式写入，
> 环境创建与配置修改分步完成。配置片段同时注明对应的预构建 Worker。

### install — 装 Python 依赖

```bash
r2r_cli env install vision-py311 numpy opencv-python
r2r_cli env install vision-py311 -r requirements.txt
```

在该环境的 venv 中执行 `pip install`，安装第三方 Python 依赖。原语代码放入对应的发现目录。

### install-primitive — 装原语

```bash
# 单文件
r2r_cli env install-primitive vision-py311 ./R2R_Vision_Detect.py
# 目录批量（拷所有 R2R_*.py）
r2r_cli env install-primitive vision-py311 ./my_primitives/
```

把现成原语 `.py` 拷进 `venvs/<env>/primitives/`，落盘前做两项校验：`py_compile` 语法检查，
以及 **spec 声明的 environment 与目标环境一致性**（不一致则拒绝该文件，同 `lint` 的交叉
校验）。`--force` 覆盖同名文件。

> 与 `install`（pip 装包）区分：`install-primitive` 是拷原语文件，`install` 是装依赖。

### list — 列环境状态

```bash
r2r_cli env list --config daemon_config.yaml
```

```
NAME             VENV   WORKER     PRIMS      IN_CONFIG
vision-py311     ok     ok         1          yes
audio-py310      ok     缺失       0          yes
foo              ok     -          2          no
```

读 config 的 `environments` + 扫 `venvs/` 目录，一眼看出：venv 是否就绪、对应 worker
是否已构建、有几个原语、是否已在 config 声明。用于诊断「建了环境却没进 config」「worker
没构建」这类常见问题。

## 4. 导出 / 导入：跨设备迁移

把一个环境（原语 + 依赖）打包搬到另一台机器。

### venv 目录的迁移方式

venv 的 `pyvenv.cfg`、`bin/` 脚本 shebang 和符号链接记录创建时的解释器与环境路径。
跨目录或跨机器迁移时，使用依赖清单和 wheels 离线重建环境，使路径与目标安装位置一致。
打包发布（`packaging/build_dist.sh` / `setup.sh`）采用相同流程。

### export — 导出

```bash
# 图形化勾选要导出的原语
r2r_cli env export vision-py311 -o vision.tar.gz
# 或导出全部（跳过勾选界面，脚本/无终端时用）
r2r_cli env export vision-py311 -o vision.tar.gz --all
```

不带 `--all` 且在终端里运行时，进入 TUI 多选界面（↑↓ 移动 / 空格勾选 / `a` 全选 /
Enter 确认 / `q` 取消）。产出 tar.gz 含：

```
vision-py311/
  primitives/*.py        勾选的原语
  wheels/*.whl           pip download 抓的当前平台依赖轮子
  requirements.txt       该 venv 的依赖清单（pip freeze）
  metadata.json          环境名 / Python 版本 / 平台 / 原语列表 / 时间戳
  SHA256SUMS             每个文件的 sha256，供导入端校验完整性
```

### import — 导入

```bash
r2r_cli env import vision.tar.gz
r2r_cli env import vision.tar.gz --name vision-copy   # 覆盖环境名
```

流程：解包 → **先校验 SHA256SUMS 完整性**（任一文件不匹配即拒绝导入）→ 读 metadata →
`python -m venv --copies` 用记录的 Python 版本重建 venv → 离线 `pip install --no-index
--find-links wheels`（完全不联网）→ 拷原语进 `venvs/<env>/primitives/` → 打印需补进
config 的片段。`--python` 指定解释器，`--force` 覆盖已存在环境。

### 迁移的限制

- **平台/版本相关**：wheels 是为导出机的 arch + Python 小版本抓的。目标机需同 arch、
  同 Python 次版本（3.11.2↔3.11.5 通常可以，3.11↔3.12 不行）。export/import 都会打印
  平台与版本，不匹配时告警。
- **不含 worker**：worker 二进制单独预构建（见 §5），不在包里。导入端需已有对应的
  `r2r_worker_py3XX`，import 提示里会说明。
- **source-only 依赖**：个别包提供 source-only 分发，`pip download --only-binary` 会跳过，
  export 会告警缺了哪些，导入端可能需要联网补装。

## 5. 硬约束

- **worker 必须预构建**。worker 可执行体把 libpython ABI 编译期绑死（见
  [组件](components.md) 与 CMake 的 `r2r_add_worker`）。`env create` / `import`
  **不会**现场编译 worker，只建 venv 装依赖。要用某个 Python 版本，先构建对应的
  `r2r_worker_py3XX`（`cmake` 检测到该版本头文件时构建）。
- **装/导入原语后重启 daemon**。本节命令完成安装与导入后，通过重启 daemon
  重新扫描原语目录并更新 catalog，具体操作提示见命令输出。

## 6. 端到端示例

```bash
# 1. 建环境（本机需已构建 r2r_worker_py311）
r2r_cli env create vision-py311 --python 3.11
r2r_cli env install vision-py311 numpy

# 2. 为该环境生成原语（脚手架，见 cli.md §2 的 --environment）
r2r_cli new primitive R2R.Vision.Probe --environment vision-py311 \
    --summary "视觉探针" --output frames:image

# 3. 按 create 打印的片段把环境补进 config，然后重启 daemon
#    daemon 日志应显示：为 vision-py311 起 r2r_worker_py311，任务路由到该桶

# 4. 迁到另一台机
r2r_cli env export vision-py311 -o vision.tar.gz --all
#    在目标机（已有 r2r_worker_py311）：
r2r_cli env import vision.tar.gz
```

## 相关文档

- [r2r_cli 使用指南](cli.md) — `new primitive --environment`、命令全貌
- [配置模型](configuration-model.md) — 原语/任务/manifest 对齐
- [原语 spec 规范](../primitives/primitive-spec.md) — `environment` 字段
- [对外接口](interfaces.md) — 多进程 worker 环境变量、配置字段全集
