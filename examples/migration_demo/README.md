# migration_demo — R2R 工程迁移测试样例

用一个工程演示「打包 → 迁移到另一台机器 → 跑起来」，并**看得见效果**。工程含两条
对照链，分别验证迁移的两个层次：

| 任务 | 原语 | 环境 | 验证什么 |
|---|---|---|---|
| `hello` | `R2R.Demo.Hello` | 默认（分发包自带 Python，纯标准库） | 基础运行 + 打印运行指纹（主机/Python/时间） |
| `stats` | `R2R.Demo.Stats` | 命名环境 `compute`（py3.11 + **numpy**） | **第三方包随工程完整迁移** |

`stats` 是重点：numpy 不在标准库里，只有当「导出时随工程带了 numpy 的 wheel、导入端
离线重建 venv 装上」整条链都成立，它才跑得起来。迁移后它能算出结果，就证明依赖被完整迁移。

## 目录

```
migration_demo/
  project.yaml                       # 工程清单（登记了命名环境 compute）
  config/{node,manifest,tasks}.yaml  # daemon 配置 / 能力声明 / 任务
  primitives/python/R2R_Demo_Hello.py         # 默认环境原语（纯标准库）
  venvs/compute/primitives/R2R_Demo_Stats.py  # 命名环境原语（用 numpy）
```

## 概念：引擎 + 载荷

工程**本身不能独立运行**——它是「载荷」（manifest/原语/任务/环境）。真正的运行时是
**R2R 分发包**（`r2r-X.Y.Z-linux-x86_64/`，含 daemon/cli/worker/自带 Python）。
公式：**分发包（引擎） + 工程（载荷） = 能跑**。

目标机要求：
- **默认环境**（`hello`）：只需分发包 + x86_64 Linux glibc≥2.31，**无需装 Python**（自带）。
- **命名环境**（`stats`）：额外需要 ① 分发包里编了 py3.11 的 worker（`r2r_worker_py311`，
  取决于打包时 `R2R_PY_VERSIONS` 是否含 3.11）；② 目标机能提供 3.11 解释器重建 venv
  （full 模式分发包自带 3.11 则无需系统装）。

## 迁移测试步骤

### 1. 在源机导出工程

```bash
r2r project export /path/to/migration_demo -o migration_demo.tar.gz
```

导出会：直接带 config/manifest/tasks/原语；对命名环境 `compute` 冻结
`requirements.txt`（含 `numpy==...`）+ 下载离线 `wheels/`；写 `metadata.json` +
`SHA256SUMS`。

### 2. 把包拷到目标机，导入

```bash
r2r project import migration_demo.tar.gz --dir ~/migration_demo
```

导入会：校验 SHA256 完整性（篡改即拒）→ 落 config/原语 → **用 py3.11 重建 compute
的 venv、离线 pip 装上 numpy**。

### 3. 在目标机起 daemon 并跑两个任务

```bash
# 分发包根目录下（run.sh 会设好 PYTHONHOME/LD_LIBRARY_PATH 等）
./run.sh ~/migration_demo/config/node.yaml &

./bin/r2r_cli run hello --wait      # 默认环境
./bin/r2r_cli run stats --wait      # 命名环境 + numpy
```

## 怎么“看到效果”

两个任务的原语都经 `self.logger` 打印，daemon 日志里可见（也可用 `r2r_cli probe` 实时看）：

- **`hello` 的运行指纹** —— 迁移成功的直接证据是**主机名变成目标机的**、时间是当下：
  ```
  [Hello] 主机名 = <目标机 hostname>
  [Hello] Python = 3.8.10（默认环境=分发包自带解释器）
  ```
- **`stats` 的 numpy 结果** —— 能打印出 numpy 版本和正确的统计值，即证明第三方包被完整迁移：
  ```
  [Stats] 主机名 = <目标机 hostname>  numpy = <版本>
  [Stats] 均值 = 5.0000  标准差 = 2.0000
  ```
  （输入 `[2,4,4,4,5,5,7,9]` 的教科书答案：均值 5、标准差 2。）

若 `stats` 报 `ModuleNotFoundError: numpy`，说明迁移链某环没成——多半是目标机缺 py3.11
解释器、或分发包没编 py3.11 worker（见上「目标机要求」）。

## 对照实验（可选）

- **删包重跑**：源机把 numpy 从 compute 环境卸了再 export/import → `stats` 会 numpy 报错，
  反证「包确实是随工程迁移来的、不是目标机本来就有」。
- **改运行指纹**：编辑 `R2R_Demo_Hello.py` 的打印，`r2r project reload`（不重启 daemon）
  → 再跑 `hello` 看新输出，验证运行时重载。
