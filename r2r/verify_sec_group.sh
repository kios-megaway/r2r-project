#!/bin/bash
# End-to-end verification of RPC identification and nodal grouping.
# Precedence of evidence: found to be a tag document (content +node field) written in the primitive of Marker, unconvinced by daemon.
# Two daemon run side by side (A:7447 sponsors are incapable, B:7448 has Marker+groupB).
set -u

R2R="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BIN="$R2R/build/bin"
LIB="$R2R/build/lib"
CFG="$R2R/config"
export LD_LIBRARY_PATH="$LIB:${LD_LIBRARY_PATH:-}"

SOCK_A=/tmp/r2r_sec_a.sock
SOCK_B=/tmp/r2r_sec_b.sock
MARK_B=/tmp/r2r_sec_groupB.json
MARK_X=/tmp/r2r_sec_groupX.json
MARK_N=/tmp/r2r_sec_nogroup.json
LOG_A=/tmp/r2r_sec_a.log
LOG_B=/tmp/r2r_sec_b.log

pass=0; fail=0
ok()   { echo -e "  \033[1;32m✓\033[0m $*"; pass=$((pass+1)); }
bad()  { echo -e "  \033[1;31m✗\033[0m $*"; fail=$((fail+1)); }
info() { echo -e "\033[1;36m[verify]\033[0m $*"; }

cleanup() {
    pkill -x r2r_daemon 2>/dev/null || true
    sleep 1
    pkill -9 -x r2r_daemon 2>/dev/null || true
    rm -f "$SOCK_A" "$SOCK_B" "$CFG/sec_test_node_b_variant.yaml" 2>/dev/null || true
    # 7447/7448's real release: pkill's return does not mean that the kernel has recovered the listening port.
    # Before being released, bind would make the next daemon Zenoh Open Failed and abort.
    for _ in $(seq 1 20); do
        if ! (exec 3<>/dev/tcp/127.0.0.1/7447) 2>/dev/null; then break; fi
        exec 3>&- 2>/dev/null || true
        sleep 0.5
    done
    sleep 1
}
reset_markers() { rm -f "$MARK_B" "$MARK_X" "$MARK_N" 2>/dev/null || true; }

start_daemons() {
    local secret_b="$1"
    # B dynamically rewrite the configuration copy of B when using a variant secret
    # First cleanup (which removes the previous variant configuration), then regenerative cost rotor variants - the sequence cannot be reversed.
    # Otherwise, the cleanup deletes the newly built variant, and the B will fail to start because of the lack of configuration.
    cleanup
    local cfg_b="$CFG/sec_test_node_b.yaml"
    if [ "$secret_b" != "MATCH" ]; then
        # The variable configuration must be located in the config/ directory: manifest_path relative configuration of the profile directory, which is the only way to analyze the profile.
        # /tmp will make B unable to find manifest (incompetent / without grouping, detect false positives).
        cfg_b="$CFG/sec_test_node_b_variant.yaml"
        sed "s/sec_test_shared_secret/${secret_b}/" "$CFG/sec_test_node_b.yaml" > "$cfg_b"
    fi
    ( cd "$CFG" && timeout 60 "$BIN/r2r_daemon" "$CFG/sec_test_node_a.yaml" >"$LOG_A" 2>&1 ) &
    sleep 2
    ( cd "$CFG" && timeout 60 "$BIN/r2r_daemon" "$cfg_b" >"$LOG_B" 2>&1 ) &
    sleep 3   # 等 Zenoh peer 会话 + 心跳互认
}

run_task() {  # $1=task name
    timeout 25 "$BIN/r2r_cli" run "$1" --wait --socket "$SOCK_A" >/dev/null 2>&1 || true
}

# ============================================================================
info "构建产物检查"
[ -x "$BIN/r2r_daemon" ] && [ -x "$BIN/r2r_cli" ] || { echo "缺 daemon/cli，先 build"; exit 2; }

# ---------------------------------------------------------------------------
info "场景 1：secret 一致 + require_auth。分组定向 groupB 应成功执行"
reset_markers
start_daemons MATCH
run_task marker_groupB
sleep 2
if [ -f "$MARK_B" ]; then
    node=$(grep -o '"node"[^,]*' "$MARK_B")
    if echo "$node" | grep -q "sec_node_b"; then
        ok "groupB 标记写出且由 B 执行：$node"
    else
        bad "标记写出但 node 非 B：$node"
    fi
else
    bad "groupB 标记未写出（跨节点竞价+auth 应通过）"
    echo "    --- A log 竞价片段 ---"; grep -iE "auction|winner|unauthorized|bid" "$LOG_A" | tail -5 | sed 's/^/    /'
fi

# ---------------------------------------------------------------------------
info "场景 2：定向不存在的 groupX，应无节点竞价、标记不写出"
reset_markers
run_task marker_groupX
sleep 2
if [ -f "$MARK_X" ]; then
    bad "groupX 标记不该出现却出现了（分组过滤失效）"
else
    ok "groupX 无节点竞价，标记未写出（分组过滤生效）"
fi

# ---------------------------------------------------------------------------
info "场景 3：无分组要求，回归——B 仍应执行"
reset_markers
run_task marker_nogroup
sleep 2
if [ -f "$MARK_N" ]; then
    ok "无分组任务照常执行（回归通过）"
else
    bad "无分组任务未执行（回归失败）"
fi

# ---------------------------------------------------------------------------
info "场景 4：B 用不同 cluster_secret。A 发起的跨节点 dispatch 应被拒，标记不写出"
reset_markers
start_daemons "wrong_secret_xyz"
# Confirm that B is** a healthy candidate** (discovered by A, with group B capability), otherwise "not written" may be
# B is a fake positive from a bad node (without manifest/ incompetence), not a auth interception.
b_ready=0
for i in $(seq 1 15); do
    if timeout 5 "$BIN/r2r_cli" list nodes --socket "$SOCK_A" 2>/dev/null | grep -q "sec_node_b.*groupB"; then
        b_ready=1; break
    fi
    sleep 1
done
if [ "$b_ready" -eq 1 ]; then
    ok "wrong-secret B 已被发现且带 [groupB]（是健康候选，排除坏节点假阳性）"
else
    bad "wrong-secret B 未作为健康候选出现——本场景无法判定 auth（可能是坏节点）"
fi
run_task marker_groupB
sleep 2
if [ -f "$MARK_B" ]; then
    bad "secret 不一致却仍执行了（auth 未生效！）"
elif grep -q "unauthorized" "$LOG_B"; then
    # Hard evidence: B clearly records unauthorized, which proves that auth refused, not for any other reason.
    ok "标记未写出且 B 日志出现 unauthorized（确证 auth 拦截）"
else
    bad "标记未写出但 B 无 unauthorized 日志——不能确证是 auth 所为"
    grep -iE "unauthorized|auth|bid|reject" "$LOG_B" | tail -5 | sed 's/^/    /'
fi

cleanup
echo ""
info "结果：通过 $pass，失败 $fail"
[ "$fail" -eq 0 ]
