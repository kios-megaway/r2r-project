#!/usr/bin/env bash
#
# bueld_python_version.sh - Source code compiles a Python version for R2R multiple versions of Worker.
#
# Target: Output is aligned with the current /usr/local 3.11 layout so that the CMake of R2R can detect and
# Compile r2r_worker_py3XX by this ABI. Alignment point (verified build contract):
#   - --enable-shared output/usr/local/lib/libpython3.X.so (CMake test)
#   - --prefix=/usr/local → CMake Default check <prefix>/include/python3.X/Python.h + lib/libpython3.X.so
#   - make altinstall → Python3.X only, never covering /usr/local/bin/python3, python
#   - ssl/ctypes/venv/ensurepip is all available r2r env create to build a venv assembly dependency
#
# Usage:
#   scripts/build_python_version.sh 3.10.18
#   scripts/build_python_version.sh 3.9.23  --jobs 16
#   scripts/build_python_version.sh 3.12.11 --prefix /usr/local
#
# Fill in the patch (para. 3); if you download 404 indicates that the patch does not exist, you can just--
# The CMake of R2R only cares about the minor version (3.9/3.10/3.12), and the patches don't matter.
#
# Compiled products do not enter bits; a script does enter bits (scripts/).

set -euo pipefail

# ---------------------------------------------------------------------------
# Parameter Parsing
# ---------------------------------------------------------------------------
PREFIX="/usr/local"
JOBS="$(nproc)"
VERSION=""

usage() {
    cat <<EOF
用法: $0 <X.Y.Z> [--prefix DIR] [--jobs N]

  <X.Y.Z>       完整 Python 版本号，如 3.10.18 / 3.9.23 / 3.12.11
  --prefix DIR  安装前缀（默认 /usr/local，与现有 3.11 一致；改了要同步改 CMake 的 R2R_PY3XX_ROOT）
  --jobs N      make 并行度（默认 nproc=$(nproc)）

示例:
  $0 3.10.18
  $0 3.12.11 --jobs 16
EOF
    exit "${1:-0}"
}

[ $# -eq 0 ] && usage 1
while [ $# -gt 0 ]; do
    case "$1" in
        -h|--help) usage 0 ;;
        --prefix)  PREFIX="$2"; shift 2 ;;
        --jobs)    JOBS="$2"; shift 2 ;;
        -*)        echo "未知选项: $1" >&2; usage 1 ;;
        *)         VERSION="$1"; shift ;;
    esac
done

# Validate Version Format X.Y.Z
if ! [[ "$VERSION" =~ ^3\.[0-9]+\.[0-9]+$ ]]; then
    echo "错误: 版本号须形如 3.10.18（三段），收到: '$VERSION'" >&2
    exit 1
fi

MINOR="${VERSION%.*}"          # 3.10.18 → 3.10
TARBALL="Python-${VERSION}.tgz"
URL="https://www.python.org/ftp/python/${VERSION}/${TARBALL}"
PROJECT_ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
SRC_ROOT="$(realpath -m "${R2R_PYTHON_BUILD_ROOT:-${PROJECT_ROOT}/artifacts/python-build}")"
SRC_DIR="${SRC_ROOT}/Python-${VERSION}"

echo "==================================================================="
echo " 构建 Python ${VERSION}  (minor ${MINOR})"
echo "   prefix : ${PREFIX}"
echo "   jobs   : ${JOBS}"
echo "   源码   : ${SRC_ROOT}"
echo "   下载   : ${URL}"
echo "==================================================================="

# ---------------------------------------------------------------------------
# 1. Build Dependence (apt). If you are missing, load; if you are loaded, skip.
# ---------------------------------------------------------------------------
DEPS=(build-essential pkg-config
      libssl-dev zlib1g-dev libbz2-dev libreadline-dev libsqlite3-dev
      libffi-dev liblzma-dev libncursesw5-dev tk-dev uuid-dev libgdbm-dev
      wget ca-certificates)
MISSING=()
for p in "${DEPS[@]}"; do
    dpkg -s "$p" >/dev/null 2>&1 || MISSING+=("$p")
done
if [ ${#MISSING[@]} -gt 0 ]; then
    echo ">>> 安装缺失的构建依赖（需 sudo）: ${MISSING[*]}"
    sudo apt-get update
    sudo apt-get install -y "${MISSING[@]}"
else
    echo ">>> 构建依赖齐全，跳过 apt"
fi

# ---------------------------------------------------------------------------
# Download + Verify + Unpackage
# ---------------------------------------------------------------------------
mkdir -p "${SRC_ROOT}"
cd "${SRC_ROOT}"
if [ ! -f "${TARBALL}" ]; then
    echo ">>> 下载 ${URL}"
    if ! wget -q --show-progress "${URL}"; then
        echo "错误: 下载失败。可能是补丁号 ${VERSION} 不存在——去 https://www.python.org/ftp/python/ 查 ${MINOR}.x 最新补丁，换个第三段重跑。" >&2
        rm -f "${TARBALL}"
        exit 1
    fi
else
    echo ">>> 已存在 ${TARBALL}，跳过下载"
fi

if [ ! -d "${SRC_DIR}" ]; then
    echo ">>> 解包"
    tar xzf "${TARBALL}"
else
    echo ">>> 复用源码及已有编译产物: ${SRC_DIR}"
fi

# ---------------------------------------------------------------------------
# 3. configure - Build compact to align 3.11
# ---------------------------------------------------------------------------
cd "${SRC_DIR}"
echo ">>> configure（--enable-shared --enable-optimizations，prefix=${PREFIX}）"
# --enable-shared: output libpython3.X.so (CMake/worker chain, hard demand)
# --enable-optimizations: PGO, compile slow but fast; do not want to wait to delete
# LDFLAGS rpath: Let the compiled python run to find its own libpython (avoiding reliance on LD_LIBRARY_PATH)
configure_signature="${PREFIX}|shared|pgo|ensurepip|${CC:-cc}|${CFLAGS:-}|${LDFLAGS:-}"
if [ -f Makefile ] && [ -f .r2r-configure ] && [ "$(cat .r2r-configure)" = "$configure_signature" ]; then
    echo ">>> 配置一致，复用 Makefile 并增量编译"
else
    if [ -f Makefile ]; then make distclean; fi
    ./configure \
        --prefix="${PREFIX}" \
        --enable-shared \
        --enable-optimizations \
        --with-ensurepip=install \
        LDFLAGS="${LDFLAGS:-} -Wl,-rpath,${PREFIX}/lib"
    printf '%s\n' "$configure_signature" > .r2r-configure
fi

# ---------------------------------------------------------------------------
# 4. make + altinstall
# ---------------------------------------------------------------------------
echo ">>> make -j${JOBS}"
make -j"${JOBS}"

echo ">>> make altinstall（需 sudo；只装 python${MINOR}，不碰 python3/python 符号链接）"
sudo make altinstall

# ---------------------------------------------------------------------------
# 5. ldconfig (/usr/local/lib already has a ld.so search path that is fully visible by refreshing the cache)
# ---------------------------------------------------------------------------
echo ">>> sudo ldconfig"
sudo ldconfig

# ---------------------------------------------------------------------------
# 6. Self-inspection - Article by Article Validation of R2R CMake Contracts
# ---------------------------------------------------------------------------
echo "==================================================================="
echo " 自检 Python ${MINOR}"
echo "==================================================================="
PY="${PREFIX}/bin/python${MINOR}"
FAIL=0

check() { if eval "$2"; then echo "  [OK]  $1"; else echo "  [失败] $1"; FAIL=1; fi; }

check "解释器存在: ${PY}"                    "[ -x '${PY}' ]"
check "共享库: ${PREFIX}/lib/libpython${MINOR}.so" "[ -f '${PREFIX}/lib/libpython${MINOR}.so' ]"
check "头文件: ${PREFIX}/include/python${MINOR}/Python.h" "[ -f '${PREFIX}/include/python${MINOR}/Python.h' ]"
check "Py_ENABLE_SHARED=1"                    "[ \"\$('${PY}' -c 'import sysconfig; print(sysconfig.get_config_var(\"Py_ENABLE_SHARED\"))')\" = '1' ]"
check "ssl+ctypes+venv+ensurepip 可导入"       "'${PY}' -c 'import ssl, ctypes, venv, ensurepip' >/dev/null 2>&1"

# ldconfig updates /etc/ld.so.cache, which is a walk-by drive, followed by grep, which may find old caches (competition).
# Try again several times to avoid false failures.
ldconfig_has() {
    for _ in 1 2 3 4 5; do
        ldconfig -p | grep -q "libpython${MINOR}.so" && return 0
        sudo ldconfig; sleep 0.5
    done
    return 1
}
check "ldconfig 收录 libpython${MINOR}"        "ldconfig_has"

echo "-------------------------------------------------------------------"
if [ "${FAIL}" -eq 0 ]; then
    echo "✓ Python ${MINOR} 就绪，布局与 3.11 对齐。"
    echo ""
    echo "下一步（交给我做，或你自己）："
    echo "  1) R2R CMake 加该版本的 r2r_add_worker（仿 3.11 的 R2R_PY311_ROOT 块）"
    echo "  2) 重编 → 产出 build/bin/r2r_worker_py${MINOR/./}"
    echo "  3) r2r env create <name> --python ${MINOR}  建 venv"
    echo "  4) config 的 environments: 里加该环境（python_worker_bin/venv_site）"
else
    echo "✗ 有检查未通过，见上。修好再继续 CMake 集成。" >&2
    exit 1
fi
