#!/bin/bash
# ==============================================================================
# PoC compiled: Independent Worker signal authentication across Python ABI
#
# Make up three things, all of them using only ShmSignalQueue from the production code:
#   1. shm_signal_queue.cpp - a .o with two 3.8 and 3.11 tool chains
#   2. poc_emit / poc_wait - Level A, two ABI, one implementable body each
#   3. poc_signal_ext - Level B, cp311 pybind extension, chain only shm .o + libpython3.11
#
# The compilation period is a priori: sizeof of QueueHeader/SignalEntry is consistent under two ABI
# POD-over-shm is a prerequisite for cross-process sharing. Inconsistent with the shm program, the cross-ABI premise is not valid.
# There's no point in receiving and sending the signal behind -- so the probe, then the translation.
# ==============================================================================

set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
R2R_ROOT="$(cd "$HERE/../.." && pwd)"          # r2r/
INC="$R2R_ROOT/r2r_core/include"               # r2r/core/*.hpp
SHM_SRC="$R2R_ROOT/r2r_core/src/core/shm_signal_queue.cpp"
OUT="$HERE/build"

PYBIND_INC="/usr/include"                      # 纯头库 <pybind11/...>
PY38=python3.8
PY311=/usr/local/bin/python3.11

log(){ echo -e "\033[1;36m[build]\033[0m $*"; }
die(){ echo -e "\033[1;31m[fail]\033[0m $*" >&2; exit 1; }

command -v $PY38 >/dev/null || die "缺 python3.8"
[ -x "$PY311" ] || die "缺 $PY311（先源码编译 3.11）"
[ -f "$SHM_SRC" ] || die "找不到 $SHM_SRC"

rm -rf "$OUT"; mkdir -p "$OUT"

PY38_INC=$($PY38 -c 'import sysconfig;print(sysconfig.get_path("include"))')
PY311_INC=$($PY311 -c 'import sysconfig;print(sysconfig.get_path("include"))')
PY311_EXT=$($PY311 -c 'import sysconfig;print(sysconfig.get_config_var("EXT_SUFFIX"))')
PY311_LIBDIR=$($PY311 -c 'import sysconfig;print(sysconfig.get_config_var("LIBDIR"))')
# System pybind11(2.4) too old to support opacity for 3.11 PyFrameObject; LevelB extensions compiled
# Change to a pybind11 head with a 3.11 environment (pure head bank, compiled only at one time). No probes or Level A
# Relying on pybind11, it still uses the head of the system in CXXFLAGS.
PY311_PYBIND=$($PY311 -c 'import pybind11;print(pybind11.get_include())' 2>/dev/null || echo "")
[ -n "$PY311_PYBIND" ] || die "3.11 缺 pybind11：/usr/local/bin/python3.11 -m pip install 'pybind11>=2.11'"

CXXFLAGS="-std=c++17 -O2 -fPIC -pthread -I$INC -I$PYBIND_INC"

# --- 0. Cross ABI layout probe -------------------------------------------------------
# Compile a small program to print sizeof/alignof with two sets of include, which must match the output.
log "跨 ABI 结构体布局探针（QueueHeader / SignalEntry）"
cat > "$OUT/_probe.cpp" <<'EOF'
#include "r2r/core/shm_signal_queue.hpp"
#include <cstdio>
using namespace r2r::core;
int main(){
    std::printf("QueueHeader size=%zu align=%zu\n", sizeof(ShmSignalQueue::QueueHeader), alignof(ShmSignalQueue::QueueHeader));
    std::printf("SignalEntry size=%zu align=%zu\n", sizeof(ShmSignalQueue::SignalEntry), alignof(ShmSignalQueue::SignalEntry));
    return 0;
}
EOF
g++ $CXXFLAGS -I"$PY38_INC"  "$OUT/_probe.cpp" -o "$OUT/probe38"
g++ $CXXFLAGS -I"$PY311_INC" "$OUT/_probe.cpp" -o "$OUT/probe311"
P38=$("$OUT/probe38"); P311=$("$OUT/probe311")
echo "  --- 3.8  ---"; echo "$P38" | sed 's/^/    /'
echo "  --- 3.11 ---"; echo "$P311" | sed 's/^/    /'
if [ "$P38" = "$P311" ]; then
    echo -e "  \033[1;32m✓ 布局跨 ABI 一致\033[0m"
else
    die "布局跨 ABI 不一致 —— shm 共享前提不成立，需改管道+显式序列化（见计划风险项）"
fi

# --- 1. shm_signal_queue.o: two sets of ABI, one ---------------------------------- each
log "编译 ShmSignalQueue（3.8 / 3.11 各一份 .o）"
g++ $CXXFLAGS -I"$PY38_INC"  -c "$SHM_SRC" -o "$OUT/shm_signal_queue.38.o"
g++ $CXXFLAGS -I"$PY311_INC" -c "$SHM_SRC" -o "$OUT/shm_signal_queue.311.o"

# --- 2. Level A: poc_emit / poc_wait, two ABI, one ------------------------ each
log "编译 Level A 可执行体（poc_emit / poc_wait × {38,311}）"
for abi in 38 311; do
    incvar="PY${abi}_INC"; inc="${!incvar}"
    for prog in poc_emit poc_wait; do
        g++ $CXXFLAGS -I"$inc" "$HERE/$prog.cpp" "$OUT/shm_signal_queue.$abi.o" \
            -lrt -o "$OUT/${prog}.${abi}"
    done
done

# --- 3. Level B: cp311 pybind Extension, chain only shm .o + libpython3.11 --------------
log "编译 Level B cp311 扩展（不链 libr2r_core）"
# -I$PY311_PYBIND puts it at the top, covering the old pybind11 head of the system in CXXFLAGS.
g++ -std=c++17 -O2 -fPIC -pthread -I"$PY311_PYBIND" -I"$INC" -I"$PY311_INC" -shared \
    "$HERE/poc_signal_ext.cpp" "$OUT/shm_signal_queue.311.o" \
    -L"$PY311_LIBDIR" -lpython3.11 -lrt \
    -Wl,-rpath,"$PY311_LIBDIR" \
    -o "$OUT/poc_signal_ext${PY311_EXT}"

log "完成。产物："
ls -1 "$OUT" | grep -vE "_probe|probe" | sed 's/^/    /'
echo
echo "  判据检查（应为 0）：cp311 扩展是否误链 libr2r_core"
n=$(ldd "$OUT/poc_signal_ext${PY311_EXT}" 2>/dev/null | grep -c libr2r_core || true)
echo "    libr2r_core 依赖数 = $n"
[ "$n" = "0" ] && echo -e "    \033[1;32m✓ 未链 libr2r_core（信号桥确实脱离了 3.8 锁）\033[0m" \
               || die "扩展误链了 libr2r_core，会拖进 3.8 —— 剥离不彻底"
