#!/usr/bin/env python3
"""Package the maintained segmentation example with a selected acceptance run."""
import argparse
import hashlib
import json
from pathlib import Path
import shutil
import tempfile
import zipfile

ROOT = Path(__file__).resolve().parents[1]


def build(evidence, out, *, wheel=None, validation=None, original_report=None, legacy_summary=None):
    evidence, out = Path(evidence).resolve(), Path(out).resolve()
    out.parent.mkdir(parents=True, exist_ok=True)
    with tempfile.TemporaryDirectory(prefix='r2r-case-package-') as temporary:
        stage = Path(temporary)/out.stem
        example = stage/'examples/reentrant_segmentation'
        shutil.copytree(ROOT/'examples/reentrant_segmentation', example,
                        ignore=shutil.ignore_patterns('__pycache__', '*.pyc', 'output'))
        selected = stage/'evidence'
        selected.mkdir(parents=True)
        for name in ('动态接入性能矩阵.md', 'transition-matrix.png', 'matrix.json', 'analysis-contract.json',
                     'steady-matrix.csv', 'milestone-matrix.csv', 'transition-windows.csv', 'per-second.csv'):
            shutil.copy2(evidence/name, selected/name)
        for node in ('jetson', 'd12', 'mega'):
            target = selected/'tested-primitives'/node
            target.mkdir(parents=True)
            for source in sorted((evidence/node).glob('R2R_*.py')):
                shutil.copy2(source, target/source.name)
            shutil.copy2(evidence/node/'lifecycle.jsonl', target/'lifecycle.jsonl')
        shutil.copy2(evidence/'jetson/out/results.jsonl', selected/'results.jsonl')
        images = selected/'overlays'
        images.mkdir()
        for name in ('overlay-0000.jpg', 'overlay-0100.jpg', 'overlay-2300.jpg'):
            shutil.copy2(evidence/'jetson/out'/name, images/name)
        if original_report:
            shutil.copy2(original_report, selected/'original-report.md')
        if legacy_summary:
            shutil.copy2(legacy_summary, selected/'legacy-summary.json')
        if validation:
            shutil.copytree(validation, stage/'validation', ignore=shutil.ignore_patterns('offline-docs', 'wheels', 'installed-sdk', '__pycache__'))
        if wheel:
            (stage/'wheels').mkdir()
            shutil.copy2(wheel, stage/'wheels'/Path(wheel).name)
        (stage/'README.md').write_text('''# R2R 0.8.0 可重入分割案例与验收材料

从 [完整操作指南](examples/reentrant_segmentation/README.md) 开始；英文入口为
[English guide](examples/reentrant_segmentation/README.en.md)。案例提供 MOCK 与 DINO
两条路径，说明如何声明计算阶段、初始化各副本资源、保留原图并关联返回掩码，
以及如何通过 menuconfig 与公开 WebSocket SDK 开发和调用任务。

把 `examples/reentrant_segmentation` 复制到匹配的 Runtime SDK 根目录的 `examples/`
中，执行该 SDK 的 `./setup.sh` 后按指南操作。本 ZIP 提供案例、配套 SDK wheel、
历史实机证据和本轮验证记录；Daemon 与 Worker 使用支持局部阶段副本的 0.8.0 构建。
仅更新 SDK wheel 不会为旧 Daemon 增加局部副本能力。

需要更新匹配 SDK 的管理客户端时，将本包 wheel 复制到 SDK 根目录 `wheels/` 后执行：

```bash
./venv/bin/python -m pip install --force-reinstall --no-deps ./wheels/r2r_sdk-0.8.0-py3-none-any.whl
./venv/bin/python -m pip install 'websockets>=12'
```

原语和源视频由用户在自己的 SDK 目录启动，配置生成器使用当前目录的绝对路径。
每轮生成新的输出目录。源码工程可用 `build-e2e/bin/` 下的二进制，并在已安装 SDK
和可选 WebSocket 依赖的 Python 环境中运行脚本。

`evidence/` 是此前 NX→AGX→358H 的 2400 帧实机记录；`validation/` 是本轮教学示例、
脚手架及公开接口的验证。二者分别记录，性能口径见案例文档。原视频、权重及框架
运行库按各自授权和部署条件准备。`SHA256SUMS` 覆盖包内所有交付文件。
''')
        shutil.copy2(ROOT/'LICENSE', stage/'LICENSE')
        shutil.copy2(example/'NOTICE', stage/'NOTICE')
        manifest = []
        for path in sorted(stage.rglob('*')):
            if path.is_file():
                manifest.append(hashlib.sha256(path.read_bytes()).hexdigest()+'  '+path.relative_to(stage).as_posix())
        (stage/'SHA256SUMS').write_text('\n'.join(manifest)+'\n')
        with zipfile.ZipFile(out, 'w', compression=zipfile.ZIP_DEFLATED, compresslevel=9) as archive:
            for path in sorted(stage.rglob('*')):
                if path.is_file():
                    archive.write(path, path.relative_to(stage.parent))
    checksum = hashlib.sha256(out.read_bytes()).hexdigest()
    out.with_suffix(out.suffix+'.sha256').write_text(checksum+'  '+out.name+'\n')
    return dict(archive=str(out), sha256=checksum, size=out.stat().st_size)


if __name__ == '__main__':
    parser = argparse.ArgumentParser(description=__doc__)
    parser.add_argument('--evidence', required=True)
    parser.add_argument('--out', required=True)
    parser.add_argument('--wheel')
    parser.add_argument('--validation')
    parser.add_argument('--original-report')
    parser.add_argument('--legacy-summary')
    args = parser.parse_args()
    print(json.dumps(build(args.evidence, args.out, wheel=args.wheel, validation=args.validation, original_report=args.original_report, legacy_summary=args.legacy_summary), indent=2))
