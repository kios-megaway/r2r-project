#!/bin/bash
# ==============================================================================
# R2R Integration Test: Simulate the complete path after the client has taken the SDK package, end-to-end recurrence
#
# It's not a source tree, it's a ** packaged product **. It goes through the customer's real path:
#   Pack, poach, decompress to a temporary directory (simulator client machine) superimpose the environment quarantine, poach only the contents of the package setup
#   Starts daemon poaching with the CLI in the bag through the built-in lingo tag file.
#
# Why is the environment isolated?
# ------------
# Existing tests/*.py direct source tree build/bin and source code primitives, with an developers environment
# (RUNPATH points to build directories, home directories, ~/.local/site-packages, Python).
# Covers the "exposed only" defect - the leaked library, the failure of venv, the absence of websockets
# import r2r Failed and others (packaging/build_dist.sh note) recorded many of these previously developed machines.
# The real flaws of the environment. This script clears PYTHONPATH/LD_LIBRARY_PATH/PYTHONHOME,
# PYTHONNOUSERSITE=1, as close as possible to a clean customer machine, exposes these deficiencies rather than being covered up.
#
# Evidence to be relied upon
# -----------
# daemon says task success is not accepted. The gold standard is the ** tag file **, written in the original Marker language -
# Its existence and content prove that Python's primitive is actually executed under the venv + package interpreter.
#
# Usage:
#   bash run_integration_test.sh # Complete: repackaged and retried
#   bash run_integration_test.sh --use-existing T   # with a ready-made tarball T, skip pack
#   bash run_integration_test.sh --keep             # also maintains a decompression directory after success
# ==============================================================================

set -euo pipefail

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R2R_ROOT="$(cd "$SCRIPT_DIR/../.." && pwd)"          # r2r/
PROJECT_ROOT="$(cd "$R2R_ROOT/.." && pwd)"           # r2r-project/
FIXTURES="$SCRIPT_DIR/fixtures"

MARKER_FILE="/tmp/r2r_integration_marker.json"       # 与 fixtures/integration_tasks.yaml 一致
SOCK="/tmp/r2r_integration.sock"                     # 与 fixtures/integration_config.yaml 一致

# - - - - - - - - - - - - - - - parameters
USE_EXISTING=""
KEEP=0
while [ $# -gt 0 ]; do
    case "$1" in
        --use-existing) USE_EXISTING="${2:-}"; shift 2 ;;
        --keep)         KEEP=1; shift ;;
        -h|--help)
            grep -E '^#( |$)' "$0" | sed 's/^# \{0,1\}//'; exit 0 ;;
        *) echo "未知参数: $1（用 --help）" >&2; exit 2 ;;
    esac
done

log()  { echo -e "\033[1;36m[itest]\033[0m $*"; }
ok()   { echo -e "  \033[1;32m✓\033[0m $*"; }
warn() { echo -e "\033[1;33m[warn]\033[0m $*"; }
die()  { echo -e "\033[1;31m[FAIL]\033[0m $*" >&2; exit 1; }

WORK=""          # 工作区（打包输出 + 解压）
PKG_DIR=""       # 解压后的包根
DAEMON_PID=""

# On-site handling on failure or exit: stop daemon; fail to keep the site and print the end of daemon.log.
cleanup() {
    local rc=$?
    [ -n "$DAEMON_PID" ] && kill "$DAEMON_PID" 2>/dev/null || true
    sleep 1
    [ -n "$DAEMON_PID" ] && kill -9 "$DAEMON_PID" 2>/dev/null || true
    rm -f "$SOCK" 2>/dev/null || true

    if [ "$rc" -ne 0 ]; then
        echo ""
        warn "测试未通过（退出码 $rc）。现场已保留供排查："
        [ -n "$PKG_DIR" ] && echo "  解压包: $PKG_DIR"
        if [ -n "$PKG_DIR" ] && [ -f "$PKG_DIR/logs/daemon.log" ]; then
            echo "  --- daemon.log 末尾 30 行 ---"
            tail -30 "$PKG_DIR/logs/daemon.log" 2>/dev/null | sed 's/^/    /'
        fi
    else
        if [ "$KEEP" -eq 1 ]; then
            log "保留现场（--keep）：$WORK"
        else
            [ -n "$WORK" ] && rm -rf "$WORK" 2>/dev/null || true
        fi
    fi
    return $rc
}
trap cleanup EXIT

# ============================================================================
# 1. Packing (or with readily available tarball)
# ============================================================================
WORK="$(mktemp -d /tmp/r2r_itest.XXXXXX)"
log "工作区: $WORK"

TARBALL=""
if [ -n "$USE_EXISTING" ]; then
    [ -f "$USE_EXISTING" ] || die "--use-existing 指定的文件不存在: $USE_EXISTING"
    TARBALL="$USE_EXISTING"
    log "[1/6] 用现成 tarball（跳过打包）: $TARBALL"
else
    log "[1/6] 打包（build_dist.sh）..."
    command -v patchelf >/dev/null 2>&1 || die "缺 patchelf：sudo apt install patchelf"
    [ -x "$R2R_ROOT/build/bin/r2r_cli" ] || die "未构建 r2r_cli，先 cmake --build build --target r2r_cli"

    # Validation: CLI, which is packed in the bag, must contain a new order for the current round (otherwise, the old package is measured and meaningless).
    # Match grep -c >/dev/null instead of grep -q:grep -q to shut down the pipe, upstream strings
    # Copy SIGPIPE exits non-zero and miscalculates the whole pipe under pipefail. grep -c finishes
    # All input, no problem (0 exits 1 when matching, trigger die).
    strings "$R2R_ROOT/build/bin/r2r_cli" | grep -c "lint --config" >/dev/null \
        || die "build/bin/r2r_cli 不含 lint 命令 —— 先重新构建 r2r_cli"

    R2R_DIST_OUT="$WORK/dist" \
    R2R_SDK_DIR="$PROJECT_ROOT/r2r-python-sdk" \
        bash "$R2R_ROOT/packaging/build_dist.sh" > "$WORK/build_dist.log" 2>&1 \
        || { tail -30 "$WORK/build_dist.log"; die "打包失败（完整日志 $WORK/build_dist.log）"; }

    TARBALL="$(ls "$WORK"/dist/*.tar.gz 2>/dev/null | head -1)"
    [ -n "$TARBALL" ] || die "打包未产出 tarball"
    # Validate sha256
    ( cd "$(dirname "$TARBALL")" && sha256sum -c "$(basename "$TARBALL").sha256" ) >/dev/null 2>&1 \
        && ok "打包完成，sha256 校验通过: $(basename "$TARBALL")" \
        || die "tarball sha256 校验失败"
fi

# ============================================================================
# 2. Simulation client decompression
# ============================================================================
log "[2/6] 解压（模拟客户拿到包）..."
mkdir -p "$WORK/extract"
tar xzf "$TARBALL" -C "$WORK/extract"
PKG_DIR="$(ls -d "$WORK"/extract/*/ 2>/dev/null | head -1)"
PKG_DIR="${PKG_DIR%/}"
[ -d "$PKG_DIR" ] || die "解压后未找到包目录"
[ -x "$PKG_DIR/setup.sh" ] && [ -x "$PKG_DIR/run.sh" ] && [ -x "$PKG_DIR/r2r" ] \
    || die "包内缺 setup.sh/run.sh/r2r"
ok "解压到 $PKG_DIR"

# fixtures in the package. config/.
cp "$FIXTURES/integration_manifest.yaml" "$PKG_DIR/config/"
cp "$FIXTURES/integration_tasks.yaml"    "$PKG_DIR/config/"
cp "$FIXTURES/integration_config.yaml"   "$PKG_DIR/config/"
ok "fixtures 已放入 config/"

# The old tag file: Ensuring the "file exists" proves it was written by this execution.
rm -f "$MARKER_FILE"
pkill -f "r2r_daemon.*integration_config" 2>/dev/null || true
rm -f "$SOCK"

# ============================================================================
# 3. Collapse environmental isolation
# ============================================================================
# Visible clean-up of variables that mask defects, not env -i (which does not even find tar/mktemp).
# These unset/set are valid only in this script process, and setup.sh/run.sh is inherited as a subprocess.
log "[3/6] 叠加环境隔离（清 PYTHONPATH/LD_LIBRARY_PATH/PYTHONHOME，置 PYTHONNOUSERSITE）"
unset PYTHONPATH LD_LIBRARY_PATH PYTHONHOME PYTHONSTARTUP 2>/dev/null || true
export PYTHONNOUSERSITE=1     # 屏蔽 ~/.local —— build_dist 记录的头号污染源
ok "环境已隔离"

# ============================================================================
# 4. setup (construction of venv, all from the package)
# ============================================================================
log "[4/6] 首次安装（setup.sh，离线建 venv）..."
( cd "$PKG_DIR" && ./setup.sh ) > "$WORK/setup.log" 2>&1 \
    || { tail -30 "$WORK/setup.log"; die "setup.sh 失败（完整日志 $WORK/setup.log）"; }
[ -x "$PKG_DIR/venv/bin/python" ] || die "setup 后 venv 缺失"
ok "venv 建成，import r2r 自检通过（见 setup.log）"

# ============================================================================
# 5. E2E full chain (./r2r and ./run.sh only)
# ============================================================================
log "[5/6] E2E 全链..."
CFG="config/integration_config.yaml"

# 5a. lint - A daemon pre-static check, not even a daemon. Authentication of lint is available in the client's package.
( cd "$PKG_DIR" && ./r2r lint --config "$CFG" ) > "$WORK/lint.log" 2>&1 \
    || { cat "$WORK/lint.log"; die "lint 未通过（配置应是干净的）"; }
ok "lint 通过（起 daemon 前静态检查）"

# 5b. Starts daemon (run.sh, set Python path variable)
mkdir -p "$PKG_DIR/logs"
( cd "$PKG_DIR" && ./run.sh "$CFG" > logs/daemon.log 2>&1 ) &
DAEMON_PID=$!

# Roundup etc. socket appears (maximum ~15s)
n=0
while [ ! -S "$SOCK" ] && [ $n -lt 30 ]; do
    kill -0 "$DAEMON_PID" 2>/dev/null || die "daemon 启动即退出（见 logs/daemon.log）"
    sleep 0.5; n=$((n+1))
done
[ -S "$SOCK" ] || die "daemon socket 未出现: $SOCK"
sleep 3   # 等原语加载完
ok "daemon 已起（PID $DAEMON_PID）"

# 5c. list primitives - A capability directory is accessible and includes Marker
( cd "$PKG_DIR" && ./r2r --socket "$SOCK" list primitives --json ) > "$WORK/prims.json" 2>&1 \
    || die "list primitives 失败"
python3 -c "
import json,sys
d=json.load(open('$WORK/prims.json'))
ids=[p.get('id') for p in d['data']['primitives']]
assert 'R2R.Test.Marker' in ids, 'Marker 不在能力目录: %s' % ids[:10]
" || die "能力目录里没有 R2R.Test.Marker"
ok "list primitives 含 R2R.Test.Marker"

# 5d. run-wait -- send it and wait until it's over
( cd "$PKG_DIR" && ./r2r --socket "$SOCK" run integration_marker_task --wait ) > "$WORK/run.log" 2>&1
RUN_RC=$?
cat "$WORK/run.log" | sed 's/^/    /'
[ "$RUN_RC" -eq 0 ] || die "run --wait 退出码非 0（$RUN_RC）"
grep -q "COMPLETED" "$WORK/run.log" || die "run 输出未见 COMPLETED"
ok "run --wait 报 COMPLETED"

# 5e. tag file decision (the gold standard) - proves that Python's primitive is actually executed in the package
[ -f "$MARKER_FILE" ] || die "标记文件未生成: $MARKER_FILE（Python 原语可能静默降级未执行）"
python3 -c "
import json
m=json.load(open('$MARKER_FILE'))
assert m.get('content')=='integration_ok', '标记内容不符: %r' % m
assert 'pid' in m and 'timestamp' in m, '标记文件字段缺失: %r' % m
" || die "标记文件内容不符合预期"
ok "标记文件已生成且内容正确（Python 原语确在包内 venv 执行）"

# 5f. list sessions - Session status is COMPLETED
( cd "$PKG_DIR" && ./r2r --socket "$SOCK" list sessions --json ) > "$WORK/sessions.json" 2>&1 \
    || die "list sessions 失败"
python3 -c "
import json
d=json.load(open('$WORK/sessions.json'))
ss=d['data']['sessions']
hit=[s for s in ss if s.get('task_name')=='integration_marker_task']
assert hit, '未找到 integration_marker_task 的会话'
assert hit[0].get('status')=='COMPLETED', '会话状态非 COMPLETED: %s' % hit[0].get('status')
" || die "会话状态不是 COMPLETED"
ok "会话报告状态为 COMPLETED"

# ============================================================================
# 6. Summary of judgements
# ============================================================================
echo ""
echo "╔══════════════════════════════════════════════╗"
echo "║  ✅ 集成测试通过（客户包端到端可复现）        ║"
echo "╚══════════════════════════════════════════════╝"
echo "  被测包: $(basename "$TARBALL")"
echo "  判据: lint 通过 · daemon 起 · 能力目录含 Marker · run --wait COMPLETED"
echo "        · 标记文件已写 · 会话状态 COMPLETED"
exit 0
