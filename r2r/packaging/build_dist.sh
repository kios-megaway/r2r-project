#!/bin/bash
# Builds a R2R distribution package containing an interpreter, Worker and offline dependencies.
# The structure of the target aircraft and the glibc version shall meet the requirements of the VERSION in the package.
#
# R2R_PY_VERSIONS specifies the packaged version of Python, the first of which is the default version. Each version contains
# Interpreters, standard libraries, ABI corresponding Worker, libpython and offline wheel.
# The version of the named environment that can be created is limited by the ENVIRONMENTS list in the package.
#
# venv was created when the target aircraft first runs setup.sh, avoiding retaining the absolute path of the charterer.
# The binary RPATH is changed to a relative package directory, so that the depressed program can find the library with the package.

set -euo pipefail

VERSION="${R2R_VERSION:-$(cat "$(dirname "${BASH_SOURCE[0]}")/../VERSION")}"
ARCH="$(uname -m)"
DIST_FORMAT="${R2R_DIST_FORMAT:-tar.gz}"
case "$DIST_FORMAT" in
    zip|tar.gz) ;;
    *) echo "R2R_DIST_FORMAT 必须是 zip 或 tar.gz" >&2; exit 2 ;;
esac

# Default value for security.role in the package; can be covered by config/r2r_config.yaml when deployed.
NODE_ROLE="${R2R_NODE_ROLE:-node}"
case "$NODE_ROLE" in
    ca|node) ;;
    *) echo "R2R_NODE_ROLE 必须是 ca 或 node（当前: $NODE_ROLE）" >&2; exit 2 ;;
esac

# Space-separated list of Python versions, the first item must be full for default Worker and setup.sh.
# <ver>: Interpreters, standard banks, wheel, Worker and libpython.
# <ver>:link: Worker and libpython only, need to connect external Python with small versions with env Create-link.
# Example: R2R_PY_VERSIONS= "3.10 3.11:link"
R2R_PY_VERSIONS="${R2R_PY_VERSIONS:-3.10 3.9 3.11 3.12}"
read -r -a PY_SPECS <<< "$R2R_PY_VERSIONS"

PY_VERS=()          # 纯版本号，如 3.8 3.11
declare -A PY_MODE  # 版本 → full|link
for spec in "${PY_SPECS[@]}"; do
    ver="${spec%%:*}"
    mode="full"
    [ "$spec" != "$ver" ] && mode="${spec#*:}"
    case "$mode" in
        full|link) ;;
        *) echo "版本 '$spec' 的模式无效（只能 full 或 link）" >&2; exit 1 ;;
    esac
    PY_VERS+=("$ver")
    PY_MODE["$ver"]="$mode"
done
DEFAULT_PY="${PY_VERS[0]}"
[ "${PY_MODE[$DEFAULT_PY]}" = "full" ] \
    || { echo "默认版本 $DEFAULT_PY 必须是 full（不能 :link）—— 默认 worker 与 setup.sh 需要它的 stdlib" >&2; exit 1; }

SCRIPT_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R2R_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"
# When constructed in a container in another structure, the directory is constructed in isolation from R2R_BUILD_DIR.
BUILD="${R2R_BUILD_DIR:-$R2R_ROOT/build}"

PKG_NAME="r2r-${VERSION}-linux-${ARCH}"
OUT_DIR="${R2R_DIST_OUT:-$R2R_ROOT/dist}"
STAGE="$OUT_DIR/$PKG_NAME"

# Non-issue Python prefix. Saves the old overlay variable to support the self-compiler interpreter.
R2R_PY311_ROOT="${R2R_PY311_ROOT:-/usr/local}"

log()  { echo -e "\033[1;36m[dist]\033[0m $*"; }
warn() { echo -e "\033[1;33m[warn]\033[0m $*"; }
die()  { echo -e "\033[1;31m[fail]\033[0m $*" >&2; exit 1; }

# Version → interpreter path. Priority is given to 3.8 distribution /usr/bin, with the rest looking for their own prefix.
py_sys_bin() {
    local ver="$1"
    if [ "$ver" = "3.8" ] && [ -x "/usr/bin/python3.8" ]; then
        echo "/usr/bin/python3.8"
    elif [ -x "${R2R_PY311_ROOT}/bin/python${ver}" ]; then
        echo "${R2R_PY311_ROOT}/bin/python${ver}"
    else
        echo "/usr/bin/python${ver}"
    fi
}
# Ask stdlib from the actual interpreter instead of guessing /usr/lib or /usr/local/lib.
py_sys_prefix() {
    "$(py_sys_bin "$1")" -c 'import sysconfig; print(sysconfig.get_path("stdlib"))'
}
# The first version uses the default Worker at the time of compilation; the other versions use their own ABI Worker.
worker_bin_name() {
    if [ "$1" = "$DEFAULT_PY" ]; then echo "r2r_worker"; else echo "r2r_worker_py${1//./}"; fi
}

# Repository is recorded as unknown when it does not exist; add -dirty when local modifications are made to avoid mislabelling as original subtask.
source_identity() {
    local repo="$1" top commit dirty
    local -a command=(git -c "safe.directory=$repo" -C "$repo")
    if top=$("${command[@]}" rev-parse --show-toplevel 2>/dev/null) && [ "$repo" = "$top" ] &&
       commit=$("${command[@]}" rev-parse HEAD 2>/dev/null) &&
       dirty=$("${command[@]}" status --porcelain --ignore-submodules=none 2>/dev/null); then
        printf '%s\n' "$commit${dirty:+-dirty}"
    else
        printf '%s\n' unknown
    fi
}

# - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - - -
log "检查构建产出与打包工具（版本: ${R2R_PY_VERSIONS}）"

command -v patchelf >/dev/null 2>&1 || die "缺少 patchelf。装它：sudo apt install patchelf"
command -v readelf >/dev/null 2>&1 || die "缺少 readelf（binutils）"
if [ "$DIST_FORMAT" = zip ]; then
    command -v zip >/dev/null 2>&1 && command -v unzip >/dev/null 2>&1 \
        || die "Zip 打包需要 zip 和 unzip"
fi
[ -x "$BUILD/bin/r2r_daemon" ] || die "未找到 $BUILD/bin/r2r_daemon，先构建：cd build && make -j"
[ -x "$BUILD/bin/r2r_native_worker" ] || die "未找到 Native Worker，先构建 r2r_native_worker"
[ -x "$BUILD/bin/r2r_cli" ]    || die "未找到 $BUILD/bin/r2r_cli"
# Prevents the default Worker from being inconsistent with the selected interpreter ABI: Not even if you can find it.
ldd "$BUILD/bin/r2r_worker" | grep -q "libpython${DEFAULT_PY}\.so" \
    || die "默认 Worker 并非 Python $DEFAULT_PY ABI，请选其编译版本为第一个 Python 版本"
DEFAULT_PY_BIN="$(py_sys_bin "$DEFAULT_PY")"
[ -x "$DEFAULT_PY_BIN" ] || die "缺少默认解释器: $DEFAULT_PY_BIN"
DEFAULT_PY_EXT_SUFFIX="$($DEFAULT_PY_BIN -c 'import sysconfig; print(sysconfig.get_config_var("EXT_SUFFIX"))')"
PY_MODULE="r2r_py${DEFAULT_PY_EXT_SUFFIX}"
[ -f "$BUILD/lib/$PY_MODULE" ] || die "缺少 $BUILD/lib/$PY_MODULE（默认 Python ABI 不匹配）"
# Check the architecture of the binary, Zenoh and Python extensions to prevent their mixing into the old products of other structures.
case "$ARCH" in
    aarch64) ELF_MACHINE="AArch64" ;;
    x86_64)  ELF_MACHINE="Advanced Micro Devices X86-64" ;;
    *) die "未验证的分发架构: $ARCH" ;;
esac
for elf in "$BUILD/bin/r2r_daemon" "$BUILD/bin/r2r_worker" \
           "$BUILD/bin/r2r_native_worker" "$BUILD/lib/libzenohc.so" \
           "$BUILD/lib/$PY_MODULE"; do
    [ -f "$elf" ] || die "缺少 $elf"
    LC_ALL=C readelf -h "$elf" | grep -F "Machine:" | grep -Fq "$ELF_MACHINE" \
        || die "架构不匹配: $elf（期望 $ELF_MACHINE）"
done

for ver in "${PY_VERS[@]}"; do
    wbin="$(worker_bin_name "$ver")"
    # full or link, worker binary must be built (link also plays worker).
    [ -x "$BUILD/bin/$wbin" ] \
        || die "缺少 $BUILD/bin/$wbin，先构建：cmake --build build --target $wbin"

    # The link-only version does not call the interpreter /stdlib, so it is not required to have them on the packer.
    [ "${PY_MODE[$ver]}" = "link" ] && { log "版本 $ver：仅链接模式（只打 worker）"; continue; }

    sysbin="$(py_sys_bin "$ver")"
    sysprefix="$(py_sys_prefix "$ver")"
    [ -x "$sysbin" ]    || die "版本 $ver：未找到解释器 $sysbin"
    [ -d "$sysprefix" ] || die "版本 $ver：未找到标准库目录 $sysprefix"
    # Debian may provide ensurepip separately; confirm modules before packing.
    "$sysbin" -c "import ensurepip, venv" 2>/dev/null \
        || die "版本 $ver 的 python 缺少 ensurepip/venv（装 python$ver-venv）"
    for input_elf in "$sysbin" "$sysprefix"/lib-dynload/*.so; do
        [ -f "$input_elf" ] || continue
        missing_deps="$(ldd "$input_elf" 2>/dev/null | awk '/not found/{print $1}')"
        [ -z "$missing_deps" ] || die "打包环境缺少 Python $ver 的依赖（$input_elf）: $missing_deps"
    done
done

rm -rf "$STAGE"
mkdir -p "$STAGE"/{bin,lib,config,logs}

# ------------------------------------------------------- 1. Binary and Own Bank
log "拷贝二进制与自有库"

install -m 755 "$BUILD/bin/r2r_daemon" "$STAGE/bin/"
install -m 755 "$BUILD/bin/r2r_native_worker" "$STAGE/bin/"
[ -d "$BUILD/sdk" ] || die "缺少 C++ SDK，重新运行 cmake 配置"
cp -a "$BUILD/sdk" "$STAGE/sdk"
install -m 755 "$BUILD/bin/r2r_cli"    "$STAGE/bin/"

# daemon defaults to find r2r_worker from the same level bin/; the name environment uses python_worker_bin to select ABI.
for ver in "${PY_VERS[@]}"; do
    wbin="$(worker_bin_name "$ver")"
    install -m 755 "$BUILD/bin/$wbin" "$STAGE/bin/"
done

for so in libr2r_core.so libr2r_proto.so libzenohc.so "$PY_MODULE"; do
    [ -f "$BUILD/lib/$so" ] || die "缺少 $BUILD/lib/$so"
    install -m 755 "$BUILD/lib/$so" "$STAGE/lib/"
done

# Include and validate the bridge extension for each declared Python ABI.
mkdir -p "$STAGE/bridge"
for ver in "${PY_VERS[@]}"; do
    bridge_modules=("$BUILD"/bridge/r2r_worker_zenoh.cpython-"${ver//./}"-*.so)
    [ -f "${bridge_modules[0]}" ] || die "缺少 Python $ver 的 r2r_worker_zenoh 扩展"
    install -m 755 "${bridge_modules[@]}" "$STAGE/bridge/"
done

# 2. System-dependent library
# Dependence on collection through ldd; glibc and dynamic links are provided by the target system to avoid misalignment.
# All ABI Worker are involved in scanning to collect their libpython.
# The lowest glibc symbol version is scanned down by readelf and then written to VERSION.glibc_min.
log "递归收集系统依赖库"
EXCLUDE_RE='^(libc|libm|libpthread|libdl|librt|libutil|ld-linux.*|linux-vdso)\.so'

collect_deps() {
    local target=$1
    ldd "$target" 2>/dev/null | awk '/=> \//{print $3}'
}

declare -A SEEN=()
QUEUE=("$STAGE/bin/r2r_daemon" "$STAGE/bin/r2r_cli" "$STAGE/bin/r2r_native_worker"
       "$STAGE/lib/libr2r_core.so" "$STAGE/lib/libr2r_proto.so"
       "$STAGE/lib/libzenohc.so"
       "$STAGE/lib/$PY_MODULE")
for ver in "${PY_VERS[@]}"; do
    QUEUE+=("$STAGE/bin/$(worker_bin_name "$ver")")
done
for f in "$STAGE"/bridge/*.so; do [ -f "$f" ] && QUEUE+=("$f"); done

while [ ${#QUEUE[@]} -gt 0 ]; do
    NEXT=()
    for t in "${QUEUE[@]}"; do
        while read -r dep; do
            [ -n "$dep" ] || continue
            base="$(basename "$dep")"
            [[ "$base" =~ $EXCLUDE_RE ]] && continue
            [ -n "${SEEN[$base]:-}" ] && continue
            SEEN[$base]=1
            # The own library is already in lib/. Do not overwrite it with a copy of the system
            if [ ! -f "$STAGE/lib/$base" ]; then
                cp -L "$dep" "$STAGE/lib/$base"
                chmod 755 "$STAGE/lib/$base"
                NEXT+=("$STAGE/lib/$base")
            fi
        done < <(collect_deps "$t")
    done
    QUEUE=("${NEXT[@]+"${NEXT[@]}"}")
done

log "已收集 $(ls -1 "$STAGE/lib" | wc -l) 个库"

# 3. Python Runtime
# Versions are placed in python/<ver>/, removing bytes caches and test/idlelib/tkinter to reduce the volume of packages.
pack_python() {
    local ver=$1 sysbin=$2 sysprefix=$3
    log "打包自带 Python ${ver} 解释器 → python/${ver}/"

    mkdir -p "$STAGE/python/${ver}/bin" "$STAGE/python/${ver}/lib"
    install -m 755 "$sysbin" "$STAGE/python/${ver}/bin/python${ver}"
    ln -sf "python${ver}" "$STAGE/python/${ver}/bin/python3"

    cp -a "$sysprefix" "$STAGE/python/${ver}/lib/"
    local stdlib="$STAGE/python/${ver}/lib/python${ver}"
    find "$stdlib" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true
    rm -rf "$stdlib/test" "$stdlib/idlelib" "$stdlib/tkinter" 2>/dev/null || true

    # The standard library's C-expansion also links itself to the library, also receiving lib/
    if [ -d "$stdlib/lib-dynload" ]; then
        for ext in "$stdlib/lib-dynload"/*.so; do
            [ -f "$ext" ] || continue
            while read -r dep; do
                [ -n "$dep" ] || continue
                base="$(basename "$dep")"
                [[ "$base" =~ $EXCLUDE_RE ]] && continue
                [ -f "$STAGE/lib/$base" ] && continue
                cp -L "$dep" "$STAGE/lib/$base" 2>/dev/null && chmod 755 "$STAGE/lib/$base"
            done < <(collect_deps "$ext")
        done
    fi
}

for ver in "${PY_VERS[@]}"; do
    # The link model uses a standard repository of the external environment; libpython has followed the Worker income lib/.
    [ "${PY_MODE[$ver]}" = "link" ] && { log "版本 $ver：仅链接，跳过打包解释器/stdlib"; continue; }
    pack_python "$ver" "$(py_sys_bin "$ver")" "$(py_sys_prefix "$ver")"
done

# 4. RPATH
# $ORIGIN is carried out by a dynamic link and is to be retained with a single quote.
# An interpreter and a lib-dynload directory have different depths, pointing to the lib/ under the box.
log "重写 RPATH 为 \$ORIGIN 相对路径"

for f in "$STAGE/bin"/*; do
    patchelf --set-rpath '$ORIGIN/../lib' "$f"
done
for f in "$STAGE/lib"/*.so*; do
    [ -f "$f" ] || continue
    patchelf --set-rpath '$ORIGIN' "$f" 2>/dev/null || true
done
for f in "$STAGE"/bridge/*.so; do
    [ -f "$f" ] && patchelf --set-rpath '$ORIGIN/../lib' "$f"
done
for ver in "${PY_VERS[@]}"; do
    [ "${PY_MODE[$ver]}" = "link" ] && continue   # link-only 无 python/<ver>/
    patchelf --set-rpath '$ORIGIN/../../../lib' \
        "$STAGE/python/${ver}/bin/python${ver}" 2>/dev/null || true
    for ext in "$STAGE/python/${ver}/lib/python${ver}/lib-dynload"/*.so; do
        [ -f "$ext" ] || continue
        patchelf --set-rpath '$ORIGIN/../../../../../lib' "$ext" 2>/dev/null || true
    done
done

# ------------------------------------------------------ 5. Configuration and Original Language
log "拷贝配置、原语、Worker 运行时"

# Only pack up the configuration template to avoid bringing in local session records and development configurations.
for config in "$R2R_ROOT/config/default.yaml" "$R2R_ROOT/config/r2r_config.yaml" \
              "$R2R_ROOT"/config/quickstart_*.yaml; do
    [ -f "$config" ] && [ ! -L "$config" ] || continue
    install -m 644 "$config" "$STAGE/config/"
done

# Replaces the cluster key with a placeholder and is configured by the deploying party.
find "$STAGE/config" -name '*.yaml' -exec perl -pi -e \
    's/(cluster_secret:\s*).*/${1}"CHANGE_ME_shared_cluster_secret"/' {} \; 2>/dev/null || true

# Removes the existing role first, inserts the default role after the security:, and does not duplicate the configuration.
DEFAULT_CFG="$STAGE/config/r2r_config.yaml"
if [ -f "$DEFAULT_CFG" ]; then
    perl -ni -e '
        next if /^\s*role:\s*/;          # 丢弃已有 role 行（避免重复）
        print;
        if (/^security:\s*$/) { print "  role: \"'"$NODE_ROLE"'\"\n"; }
    ' "$DEFAULT_CFG"
    log "包内默认配置 security.role = $NODE_ROLE"
fi

mkdir -p "$STAGE/primitives"
cp -a "$R2R_ROOT/primitives/python" "$STAGE/primitives/"
mkdir -p "$STAGE/examples/cpp"
cp -a "$R2R_ROOT/primitives/cpp/example" "$STAGE/examples/cpp/echo"
"$DEFAULT_PY_BIN" "$SCRIPT_DIR/copy_developer_docs.py" "$R2R_ROOT" "$STAGE" --examples
mkdir -p "$STAGE/schemas"
cp "$R2R_ROOT/schemas/"*.schema.json "$STAGE/schemas/"
cp -a "$R2R_ROOT/workflow" "$STAGE/"
cp -a "$R2R_ROOT/llm_agent" "$STAGE/"
find "$STAGE/llm_agent" -name __pycache__ -type d -prune -exec rm -rf {} +
find "$STAGE/workflow" -name __pycache__ -type d -prune -exec rm -rf {} +
[ -f "$STAGE/sdk/include/r2r/resources.hpp" ] || die "C++ SDK 缺少 resources.hpp"
[ -f "$STAGE/sdk/include/r2r/ros.hpp" ] || die "C++ SDK 缺少 ros.hpp"
[ -f "$STAGE/sdk/include/r2r/arbitration.hpp" ] || die "C++ SDK 缺少 arbitration.hpp"
[ -f "$STAGE/sdk/include/r2r/memory.hpp" ] || die "C++ SDK 缺少 memory.hpp"
find "$STAGE/primitives" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true

# Worker relies on the peer support module; packs the complete python_runtime/ and uses the SDK in it.
mkdir -p "$STAGE/python_runtime"
cp -a "$R2R_ROOT/r2r_core/python_runtime/." "$STAGE/python_runtime/"
[ -f "$STAGE/python_runtime/r2r/resources.py" ] || die "Python SDK 缺少 resources.py"
for module in ros.py ros_contracts.py ros_protocol.py arbitration.py model_arbitration.py memory.py; do
    [ -f "$STAGE/python_runtime/r2r/$module" ] || die "Python SDK 缺少 $module"
done
[ -f "$STAGE/python_runtime/r2r_package_tool.py" ] || die "CLI 缺少 Python 原语打包工具"
find "$STAGE/python_runtime" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true

# Port verification relies on r2r.types; the package is in python_sdk/ and is to be filled with SDK when running in the package.
TYPES_SRC="$R2R_ROOT/python_sdk/r2r/types"
[ -d "$TYPES_SRC" ] || die "未找到校验子包: $TYPES_SRC（数据格式校验依赖它）"
cp -a "$TYPES_SRC" "$STAGE/python_runtime/r2r/types"
find "$STAGE/python_runtime/r2r/types" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true

# Confirms that the primitive base category and port verification entry are packaged.
grep -q "class R2RPrimitiveBase" "$STAGE/python_runtime/r2r/base.py" \
    || die "base.py 里没有 R2RPrimitiveBase，SDK 目录可能不对"
[ -f "$STAGE/python_runtime/r2r/types/validation.py" ] \
    || die "包内缺 r2r/types/validation.py —— 数据格式校验会静默失效"
grep -q "def validate_payload" "$STAGE/python_runtime/r2r/types/validation.py" \
    || die "types/validation.py 里没有 validate_payload —— 校验入口不对"

# Port data type: Internalize .msg and Python to code. daemon to <pkg>/bin/../msgs
# Positioning, r2r.msg for Worker is based on python_runtime/../msgs; all types of plan in the strict model have been rejected.
cp -a "$R2R_ROOT/msgs" "$STAGE/msgs"
[ -f "$STAGE/msgs/std_msgs/msg/String.msg" ] && [ -f "$STAGE/msgs/r2r_msgs/msg/Json.msg" ] \
    || die "包内缺 msgs/（内置消息类型）"
[ -f "$STAGE/python_runtime/r2r/msg/codec.py" ] \
    || die "包内缺 python_runtime/r2r/msg —— Worker 端口编解码不可用"

# ROS2 Bridge Source (colcon package). r2r_msgs/msg is a relative symbol link to ../../msgs/r2r_msgs/msg.
# ros2/ in the package is the same level as msgs/ and the link is set (zip -y retains a symbol link).
cp -a "$R2R_ROOT/ros2" "$STAGE/ros2"
find "$STAGE/ros2" \( -name '__pycache__' -o -name '.pytest_cache' \) -type d -prune -exec rm -rf {} + 2>/dev/null || true
[ -f "$STAGE/ros2/r2r_msgs/msg/Tensor.msg" ] || die "包内 ros2/r2r_msgs/msg 链接断了（应指向 ../../msgs/r2r_msgs/msg）"

# Keep certs/ directory; certificates and private keys are generated by target deployment and do not copy local documents.
mkdir -p "$STAGE/certs"
cat > "$STAGE/certs/README.md" <<'CERTS'
# Deployment certificates

Generate deployment-specific certificates and private keys, configure their paths
in the node configuration, and restrict private-key file permissions.
CERTS

# 6. Offline sheel
# Download pip/setuptools/wheel in Python version for setup.sh offline guidance.
# SDK has no third-party dependency; additional reliance on the primitive of the user is installed by the deploying party.
log "准备各版本离线 wheel（仅 pip/setuptools/wheel）"

fetch_wheels() {
    local ver=$1 sysbin=$2
    local wdir="$STAGE/wheels/${ver}"
    mkdir -p "$wdir"

    # A previous verified release/cache avoids network-dependent wheel resolution.
    if [ -n "${R2R_WHEEL_CACHE:-}" ] && [ -d "$R2R_WHEEL_CACHE/$ver" ]; then
        if "$sysbin" -m pip download --no-index --only-binary=:all: \
            --find-links "$R2R_WHEEL_CACHE/$ver" --dest "$wdir" pip setuptools wheel; then
            return
        fi
    fi

    # pip/setuptools/wheel has to be offline or setup.sh is connected to venv on a wireless machine.
    # pip can't even fit. It's the only preset wheel in the package.
    if "$sysbin" -m pip download --only-binary=:all: \
        --dest "$wdir" pip setuptools wheel; then
        return
    fi
    # Offline or broken index TLS: earlier Python versions in this build may
    # already have universal wheels. Ask the target interpreter's own pip to
    # resolve them, so Requires-Python is checked (never copy blindly).
    local other
    for other in "${PY_VERS[@]}"; do
        [ "$other" = "$ver" ] && continue
        [ -d "$STAGE/wheels/$other" ] || continue
        if "$sysbin" -m pip download --no-index --only-binary=:all: \
            --find-links "$STAGE/wheels/$other" --dest "$wdir" pip setuptools wheel; then
            log "[$ver] 复用兼容的离线 wheel（来源 Python $other）"
            return
        fi
    done
    die "[$ver] 无法获取完整的离线 pip/setuptools/wheel，请预先准备 pip 下载源"
}

for ver in "${PY_VERS[@]}"; do
    # link-only version does not play wheels - users link to their environment, and third-party packages are provided there.
    [ "${PY_MODE[$ver]}" = "link" ] && { log "版本 $ver：仅链接，跳过 wheels"; continue; }
    fetch_wheels "$ver" "$(py_sys_bin "$ver")"
done

# ------------------------------------------------- 7. setup.sh / run.sh / List
install -m 755 "$SCRIPT_DIR/templates/setup.sh" "$STAGE/setup.sh"
install -m 755 "$SCRIPT_DIR/templates/run.sh"   "$STAGE/run.sh"
install -m 755 "$SCRIPT_DIR/templates/r2r"      "$STAGE/r2r"
# The upper hand description of the box is named QUICK_START.md (the original README template is the quick start of that).
release_doc_language="${R2R_DOC_LANGUAGE:-en}"
case "$release_doc_language" in
  en|zh) ;;
  *) echo "R2R_DOC_LANGUAGE must be en or zh" >&2; exit 1 ;;
esac
install -m 644 "$SCRIPT_DIR/templates/README.md" "$STAGE/QUICK_START.zh.md"
install -m 644 "$SCRIPT_DIR/templates/README.en.md" "$STAGE/QUICK_START.en.md"
if [ "$release_doc_language" = en ]; then
    install -m 644 "$SCRIPT_DIR/templates/README.en.md" "$STAGE/QUICK_START.md"
else
    install -m 644 "$SCRIPT_DIR/templates/README.md" "$STAGE/QUICK_START.md"
fi
for item in LICENSE NOTICE THIRD_PARTY_NOTICES.md; do
    install -m 644 "$R2R_ROOT/$item" "$STAGE/$item"
done
mkdir -p "$STAGE/licenses" "$STAGE/docs/developer"
cp -a "$R2R_ROOT/deps/zenoh-c/NOTICE.md" "$STAGE/licenses/zenoh-c-NOTICE.md"
cp -a "$R2R_ROOT/deps/zenoh-c/LICENSE-APACHE" "$STAGE/licenses/zenoh-c-LICENSE-APACHE"
cp -a "$R2R_ROOT/deps/zenoh-cpp/NOTICE.md" "$STAGE/licenses/zenoh-cpp-NOTICE.md"
cp -a "$R2R_ROOT/deps/zenoh-cpp/LICENSE-APACHE" "$STAGE/licenses/zenoh-cpp-LICENSE-APACHE"
cp -a "$R2R_ROOT/docs/developer/." "$STAGE/docs/developer/"
for ver in "${PY_VERS[@]}"; do
    [ "${PY_MODE[$ver]}" = "full" ] || continue
    py_license="$(py_sys_prefix "$ver")/LICENSE.txt"
    [ -f "$py_license" ] || die "Python $ver 缺少 LICENSE.txt"
    install -m 644 "$py_license" "$STAGE/licenses/Python-$ver-LICENSE.txt"
done
cp -a "$SCRIPT_DIR/licenses/." "$STAGE/licenses/"
if [ -d /usr/share/common-licenses ]; then
    cp -a /usr/share/common-licenses "$STAGE/licenses/"
fi
# Preserve distribution-provided copyright/license texts for copied shared libs.
# This also records the dependency package names for auditing each architecture.
: > "$STAGE/licenses/system-packages.txt"
if command -v dpkg-query >/dev/null 2>&1; then
    ldconfig_bin="$(command -v ldconfig || true)"
    if [ -z "$ldconfig_bin" ] && [ -x /sbin/ldconfig ]; then ldconfig_bin=/sbin/ldconfig; fi
    [ -n "$ldconfig_bin" ] || die "缺少 ldconfig，无法核对共享库许可证"
    ldconfig_cache="$("$ldconfig_bin" -p)"
    for library in "$STAGE/lib/"*; do
        [ -f "$library" ] || continue
        libname="$(basename "$library")"
        libpath="$(awk -v name="$libname" '$1 == name {print $NF; exit}' <<< "$ldconfig_cache")"
        [ -n "$libpath" ] || continue
        package="$(dpkg-query -S "$libpath" 2>/dev/null | head -1 | sed 's/: \/.*//' || true)"
        if [ -z "$package" ]; then
            package="$(dpkg-query -S "$(readlink -f "$libpath")" 2>/dev/null | head -1 | sed 's/: \/.*//' || true)"
        fi
        [ -n "$package" ] || continue
        printf '%s\t%s\n' "$libname" "$package" >> "$STAGE/licenses/system-packages.txt"
        copyright="/usr/share/doc/${package%%:*}/copyright"
        if [ -f "$copyright" ]; then
            install -m 644 "$copyright" "$STAGE/licenses/${package//:/_}-copyright"
        fi
    done
fi



[ -n "${R2R_CARGO_MATERIALS:-}" ] || die "设置 R2R_CARGO_MATERIALS 指向已核对的 Cargo 依赖材料目录"
[ -f "$R2R_CARGO_MATERIALS/COMPONENTS.json" ] || die "Cargo 依赖清单不存在"
mkdir -p "$STAGE/licenses/cargo"
cp -a "$R2R_CARGO_MATERIALS/." "$STAGE/licenses/cargo/"

# Include the current handbook and its referenced source material. Normalize links
# from the two-repository source layout to the flat offline distribution layout.
"$DEFAULT_PY_BIN" "$SCRIPT_DIR/copy_developer_docs.py" "$R2R_ROOT" "$STAGE" --language "$release_doc_language"
find "$STAGE/docs" -name '__pycache__' -type d -prune -exec rm -rf {} + 2>/dev/null || true
log "已打入最新开发指南与引用资料（$(find "$STAGE/docs" -name '*.md' | wc -l) 篇）"

# ENVIRONMENTS: A machine-readable package version list. r2r env create/link sets the gate by it --
# Text: Version <TAB> mode <TAB> interpreter relative path to <TAB>worker.
#   Mode full: Inside the package interpreter/stdlib/wheels, can create venv or link.
#   Mode link: Only worker, interpreter path is '-' and only create-link points to the user ' s own Python.
{
    echo "# R2R 已打包 Python 版本清单（r2r env 设闸的权威来源）"
    echo "# 版本	模式	解释器相对路径	worker相对路径"
    for ver in "${PY_VERS[@]}"; do
        mode="${PY_MODE[$ver]}"
        if [ "$mode" = "link" ]; then
            printf '%s\tlink\t-\tbin/%s\n' "$ver" "$(worker_bin_name "$ver")"
        else
            printf '%s\tfull\tpython/%s/bin/python%s\tbin/%s\n' \
                "$ver" "$ver" "$ver" "$(worker_bin_name "$ver")"
        fi
    done
} > "$STAGE/ENVIRONMENTS"

# Includes all DSO that are packaged binary, Python C extensions and recursor collections.
# Only the minimum reporting symbol requirement is not a substitute for the actual deployment test of the target release.
GLIBC_MIN="$(
    for f in "$STAGE"/bin/* "$STAGE"/lib/* "$STAGE"/bridge/*.so \
             "$STAGE"/python/*/bin/python* \
             "$STAGE"/python/*/lib/python*/lib-dynload/*.so; do
        [ -f "$f" ] || continue
        readelf --version-info "$f" 2>/dev/null | grep -oE 'GLIBC_[0-9]+\.[0-9]+' || true
    done | sed 's/GLIBC_//' | sort -Vu | tail -1
)"
[ -n "$GLIBC_MIN" ] || die "无法计算分发包依赖的最低 glibc 版本"

cat > "$STAGE/VERSION" <<EOF
r2r_version=$VERSION
built_at=$(date -Iseconds)
built_on=$(. /etc/os-release 2>/dev/null && echo "$PRETTY_NAME" || uname -sr)
glibc=$(ldd --version | head -1 | grep -oE '[0-9]+\.[0-9]+$')
glibc_min=$GLIBC_MIN
python=$DEFAULT_PY
default_python=$DEFAULT_PY
python_versions=$R2R_PY_VERSIONS
arch=$ARCH
source_commit=${R2R_SOURCE_COMMIT:-$(source_identity "$(dirname "$R2R_ROOT")")}
workspace_commit=${R2R_WORKSPACE_COMMIT:-$(source_identity "$(dirname "$R2R_ROOT")")}
EOF

"$DEFAULT_PY_BIN" "$SCRIPT_DIR/runtime_inventory.py" "$STAGE"

# Check the architecture and dependency closure of every shipped ELF, including
# nondefault Workers and standard-library extensions.
for elf in "$STAGE"/bin/* "$STAGE"/lib/*.so* "$STAGE"/bridge/*.so \
           "$STAGE"/python/*/bin/python[0-9]* \
           "$STAGE"/python/*/lib/python*/lib-dynload/*.so; do
    [ -f "$elf" ] || continue
    LC_ALL=C readelf -h "$elf" | grep -F "Machine:" | grep -Fq "$ELF_MACHINE" \
        || die "分发 ELF 架构错误: $elf"
    if LD_LIBRARY_PATH="$STAGE/lib" ldd "$elf" 2>/dev/null | grep -q 'not found'; then
        die "分发 ELF 缺少动态依赖: $elf"
    fi
done

# Validate the packaged runtime itself; never accept missing host-only libraries.
for ver in "${PY_VERS[@]}"; do
    [ "${PY_MODE[$ver]}" = "full" ] || continue
    log "验证包内 Python $ver 标准库和 SDK"
    env -u PYTHONPATH -u PYTHONHOME PYTHONNOUSERSITE=1 \
        LD_LIBRARY_PATH="$STAGE/lib" PYTHONPATH="$STAGE/python_runtime:$STAGE/bridge" \
        "$STAGE/python/$ver/bin/python$ver" -c \
        'import ssl, ctypes, sqlite3, bz2, lzma, zlib, multiprocessing, venv, ensurepip, r2r, r2r_worker_zenoh; from r2r import TaskClient, SessionClient, ResourceClient; print(r2r.__version__, ssl.OPENSSL_VERSION)'
done
env -u PYTHONHOME LD_LIBRARY_PATH="$STAGE/lib" PYTHONPATH="$STAGE/lib:$STAGE/python_runtime" \
    "$STAGE/python/$DEFAULT_PY/bin/python$DEFAULT_PY" -c 'import r2r_py'
find "$STAGE" -name __pycache__ -type d -prune -exec rm -rf {} +
if find "$STAGE" -type f \( -name '*.key' -o -name '*.p12' -o -name '*.pfx' \) | grep -q .; then
    die "分发包中存在部署密钥或证书容器"
fi
# Public CA bundles such as pip/certifi/cacert.pem must stay available for TLS.
if grep -rIlE -- '^-----BEGIN (RSA |EC |OPENSSH |DSA |ENCRYPTED )?PRIVATE KEY-----' "$STAGE" >/dev/null; then
    die "分发包中存在私钥内容"
fi

# --------------------------------------------------------------- 8., pack.
log "生成压缩包"

ARCHIVE="$OUT_DIR/${PKG_NAME}.${DIST_FORMAT}"
TEMP_ARCHIVE="$OUT_DIR/.${PKG_NAME}.tmp-$$.${DIST_FORMAT}"
trap 'rm -f "$TEMP_ARCHIVE"' EXIT
if [ "$DIST_FORMAT" = zip ]; then
    (cd "$OUT_DIR" && zip -qry "$TEMP_ARCHIVE" "$PKG_NAME")
    unzip -tqq "$TEMP_ARCHIVE" || die "Zip 完整性校验失败"
else
    tar -czf "$TEMP_ARCHIVE" -C "$OUT_DIR" "$PKG_NAME"
    tar -tzf "$TEMP_ARCHIVE" >/dev/null || die "Tar 完整性校验失败"
fi
mv -f "$TEMP_ARCHIVE" "$ARCHIVE"
# Sidecar must work after moving the release directory to another machine.
(cd "$OUT_DIR" && sha256sum "$(basename "$ARCHIVE")") > "$ARCHIVE.sha256"
trap - EXIT

log "完成"
echo ""
echo "  包体: $ARCHIVE"
echo "  大小: $(du -h "$ARCHIVE" | cut -f1)"
echo "  校验: $(cut -d' ' -f1 "$ARCHIVE.sha256")"
echo "  Python 版本: $R2R_PY_VERSIONS（默认 $DEFAULT_PY）"
echo ""
echo "  目标机使用方式:"
if [ "$DIST_FORMAT" = zip ]; then
    echo "    unzip ${PKG_NAME}.zip"
else
    echo "    tar xzf ${PKG_NAME}.tar.gz"
fi
echo "    cd ${PKG_NAME}"
echo "    ./setup.sh          # 首次，建默认 venv"
echo "    ./run.sh            # 起 daemon"
echo ""
