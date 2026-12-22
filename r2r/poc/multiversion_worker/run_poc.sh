#!/bin/bash
# ==============================================================================
# PoC Organization: Run through all sentences and draw conclusions
#
# Level A (core): Cross ABI signal reception and dispatch - emit end of 3.8, water end of 3.11
#                  Reads that payload must be byte complete; so too is the reverse combination. Add: Different session
#                  Timeout should fail (testing to differentiation of tests).
# Level B (plus points): 3.11 process import cp311 has been extended and received by emit, 3.8 side poc_wait.
#
# shm is a persistent segment: emit end create=true built and written, wait end create=false read - signal
# Stay in the queue, without relying on both ends of the line. Each example uses an independent session to run the shm_unlink cleanup.
# ==============================================================================

set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="$HERE/build"
PY311=/usr/local/bin/python3.11
PY311_EXT=$($PY311 -c 'import sysconfig;print(sysconfig.get_config_var("EXT_SUFFIX"))')

pass=0; fail=0
ok(){   echo -e "  \033[1;32m✓ $*\033[0m"; pass=$((pass+1)); }
bad(){  echo -e "  \033[1;31m✗ $*\033[0m"; fail=$((fail+1)); }
log(){  echo -e "\033[1;36m[poc]\033[0m $*"; }

[ -x "$OUT/poc_emit.38" ] || { echo "先跑 ./build.sh"; exit 2; }

# Clear out any possible historical vestiges.
cleanup(){ for s in x_38_311 x_311_38 x_negA x_negB x_extB; do
    $PY311 -c "import posix_ipc" 2>/dev/null && true
    rm -f "/dev/shm/r2r_signal_$s" 2>/dev/null || true
done; }
cleanup
trap cleanup EXIT

PAYLOAD='{"idx":42,"msg":"cross-abi-ok","ts":1234567890}'

# - exemplify 1:3.8 emit → 3.11 wait (core, positive) - - - -
log "用例1  3.8 emit → 3.11 wait（跨 ABI 正向）"
"$OUT/poc_emit.38"  x_38_311 ping "$PAYLOAD"  >/dev/null
if "$OUT/poc_wait.311" x_38_311 ping 3000 "$PAYLOAD" >/tmp/poc_c1.log 2>&1; then
    ok "3.11 收到 3.8 发的信号且 payload 完整"; sed 's/^/      /' /tmp/poc_c1.log
else
    bad "3.11 未收到或内容不符"; sed 's/^/      /' /tmp/poc_c1.log
fi

# - Example 2:3.11 emit → 3.8 wait (core, reverse) - - - -
log "用例2  3.11 emit → 3.8 wait（跨 ABI 反向）"
"$OUT/poc_emit.311" x_311_38 pong "$PAYLOAD"  >/dev/null
if "$OUT/poc_wait.38"  x_311_38 pong 3000 "$PAYLOAD" >/tmp/poc_c2.log 2>&1; then
    ok "3.8 收到 3.11 发的信号且 payload 完整"; sed 's/^/      /' /tmp/poc_c2.log
else
    bad "3.8 未收到或内容不符"; sed 's/^/      /' /tmp/poc_c2.log
fi

# ---- Example 3: Counteracting - Different session should be timed out (proved differentiated test) -----------------
log "用例3  反证：emit 到 A，wait 在 B（不同 session，应超时）"
"$OUT/poc_emit.38" x_negA ping "$PAYLOAD" >/dev/null
"$OUT/poc_wait.311" x_negB ping 1000 >/tmp/poc_c3.log 2>&1
rc=$?
if [ $rc -ne 0 ]; then
    ok "不同 session 如期未收到（退出码 $rc）—— 测试有区分力，非恒绿"
else
    bad "不同 session 竟收到了信号 —— 测试无区分力，结论不可信"
fi

# ---- Example 4:Level B - Independent 3.11 process extended by cp311 emit, 3.8 side receipt of ----------
log "用例4  Level B：3.11 import cp311 扩展 emit → 3.8 poc_wait 收"
if PYTHONPATH="$OUT" $PY311 -c "import poc_signal_ext" 2>/tmp/poc_imp.log; then
    ok "python3.11 成功 import poc_signal_ext（cp311 ABI 正确）"
else
    bad "3.11 import 扩展失败"; sed 's/^/      /' /tmp/poc_imp.log
fi
PYTHONPATH="$OUT" $PY311 -c "
import poc_signal_ext as e
print('  emit ok=', e.emit('x_extB','fromext','$PAYLOAD'))
" 2>&1 | sed 's/^/      /'
if "$OUT/poc_wait.38" x_extB fromext 3000 "$PAYLOAD" >/tmp/poc_c4.log 2>&1; then
    ok "3.8 收到「3.11 扩展」发的信号 —— 成本中心（脱离 libr2r_core 的信号桥）可咬动"
    sed 's/^/      /' /tmp/poc_c4.log
else
    bad "3.8 未收到扩展发的信号"; sed 's/^/      /' /tmp/poc_c4.log
fi

# ---- Example 5: Reliance on seclusion - extend not chain libr2r_core --------------------------
log "用例5  ldd 判据：cp311 扩展不得链 libr2r_core"
n=$(ldd "$OUT/poc_signal_ext${PY311_EXT}" 2>/dev/null | grep -c libr2r_core || true)
if [ "$n" = "0" ]; then ok "扩展未链 libr2r_core（信号桥确实脱离 3.8 锁）"
else bad "扩展误链 libr2r_core（$n 处）"; fi

echo
echo "════════════════════════════════════════════"
if [ "$fail" -eq 0 ]; then
    echo -e "  \033[1;32m✅ PoC 全绿（$pass 项）：路 B 成本中心可咬动\033[0m"
    echo "  结论：独立 exec 的跨 ABI 进程 + 脱离 libr2r_core 的信号桥 + 跨 ABI"
    echo "        共享内存通信，整条链成立。可投入 ①③ 的完整改造。"
    exit 0
else
    echo -e "  \033[1;31m❌ PoC 有 $fail 项未过（通过 $pass）\033[0m"
    echo "  结论：该处是路 B 的真实障碍，需先解决或调整方案再投入大改造。"
    exit 1
fi
