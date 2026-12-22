#!/bin/bash
# Creates venv with a package interpreter on the target aircraft to avoid retaining the absolute path of the charterer.
# Reliances to install wheels/ offline from the package. venv will retain it and will have to remove it before it is rebuilt.

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

log()  { echo -e "\033[1;36m[setup]\033[0m $*"; }
warn() { echo -e "\033[1;33m[warn]\033[0m $*"; }
die()  { echo -e "\033[1;31m[fail]\033[0m $*" >&2; exit 1; }

# Default Python version: Prioritize default_python from VERSION, otherwise take the first ENVIRONMENTS
# The first column of the non-note row. In multiple versions of the package (python/<ver>/), the default venv is built with this version.
default_python() {
    if [ -f "$HERE/VERSION" ]; then
        local v; v="$(grep -E '^default_python=' "$HERE/VERSION" | head -1 | cut -d= -f2)"
        [ -n "$v" ] && { echo "$v"; return; }
    fi
    if [ -f "$HERE/ENVIRONMENTS" ]; then
        grep -vE '^\s*#' "$HERE/ENVIRONMENTS" | awk 'NF{print $1; exit}'
        return
    fi
    echo "3.8"   # 兜底：与历史单版本包一致
}

PY_VER="$(default_python)"
PY="$HERE/python/$PY_VER/bin/python$PY_VER"
VENV="$HERE/venv"
WHEELS="$HERE/wheels/$PY_VER"

# The self-contained interpreter needs to find the libpython in the bag. The RPATH has been set.
# But the standard library in lib-dynload needs to be extended to some systems with visible paths.
export LD_LIBRARY_PATH="$HERE/lib:${LD_LIBRARY_PATH:-}"

# Clears the Python path of host and ROS injections and avoids interference with offline installation.
export PYTHONNOUSERSITE=1
unset PYTHONPATH PYTHONHOME PYTHONUSERBASE PYTHONPLATLIBDIR

[ -x "$PY" ] || die "包内解释器缺失: $PY（压缩包可能不完整）"

log "使用包内 Python: $("$PY" --version 2>&1)"

if [ -d "$VENV" ]; then
    log "venv 已存在，跳过创建（要重建请先删除 $VENV）"
else
    log "创建 venv: $VENV"
    # Some Debian/Ubuntu ensurepip read the wheel from the system directory, which may not be available on the target machine.
    # Skips the ensurepip when there is no pip wheel, and then directs the installation from the wheels/ in the package.
    # Use a symbol link to allow $ORIGIN to resolve and find libpython from the package interpreter directory.
    STDLIB="$("$PY" -c 'import sysconfig; print(sysconfig.get_paths()["stdlib"])' 2>/dev/null || echo "")"
    if [ -n "$STDLIB" ] && ls "$STDLIB"/ensurepip/_bundled/pip-*.whl >/dev/null 2>&1; then
        log "本版本 ensurepip 自带 pip 轮子，venv 直接带 pip"
        "$PY" -m venv --symlinks "$VENV" || die "venv 创建失败"
    else
        log "本版本 ensurepip 无 bundled 轮子（发行版改造），--without-pip + 离线装"
        "$PY" -m venv --without-pip --symlinks "$VENV" || die "venv 创建失败"
    fi
fi

VENV_PY="$VENV/bin/python"
[ -x "$VENV_PY" ] || die "venv 里没有 python，创建可能不完整"

# When ensurepip does not install pip, the wheel guide installation in the package.
if ! "$VENV_PY" -m pip --version >/dev/null 2>&1; then
    PIP_WHL="$(ls "$WHEELS"/pip-*.whl 2>/dev/null | head -1)"
    [ -n "$PIP_WHL" ] || die "wheels/ 里没有 pip 轮子，无法初始化 venv（包不完整）"
    log "从离线轮子安装 pip"
    # Direct execution of pip in wheel, without the need to install pip.
    "$VENV_PY" "$PIP_WHL/pip" install --isolated --quiet --no-index \
        --find-links="$WHEELS" pip setuptools wheel \
        || die "pip 安装失败"
fi

log "pip 就绪: $("$VENV_PY" -m pip --version 2>&1 | cut -d' ' -f1-2)"

# Places run-time SDK in venv's site-packages for import in the user's primitive.
if [ -d "$HERE/python_runtime/r2r" ]; then
    log "安装 r2r SDK 到 venv"
    SITE="$("$VENV_PY" -c 'import sysconfig; print(sysconfig.get_paths()["purelib"])')"
    cp -a "$HERE/python_runtime/r2r" "$SITE/"
    log "r2r SDK 已就位: $SITE/r2r"
else
    warn "未找到 python_runtime/r2r，Python 原语将无法 import r2r"
fi

# Checks whether SDK and the primitive base class can be imported.
log "自检：venv 内 import r2r"
if "$VENV_PY" -c "
import r2r
from r2r.base import R2RPrimitiveBase
print('    r2r SDK 可导入，R2RPrimitiveBase 就绪')
" 2>&1; then
    :
else
    die "venv 内无法 import r2r —— 包不完整或依赖缺失"
fi

# ------------------------------------------------------------------- End
echo ""
log "完成。venv: $VENV"
echo ""
echo "  已装的第三方包:"
"$VENV_PY" -m pip list --format=columns 2>/dev/null | sed 's/^/    /'
echo ""

echo "  写数值/视觉原语需要的库（如 numpy/opencv）请自行安装（需联网）："
echo "    ./venv/bin/pip install numpy opencv-python"
echo ""
echo "  起 daemon："
echo "    ./run.sh"
echo ""
