#!/bin/bash
# ==============================================================================
# Gateway regression: robotic calculator access cluster (no root, use user+net namespace)
#
#   A(10.10.1.2) ─wired─ B(10.10.1.1 | 192.168.50.2) ═wlan═ C(192.168.50.3 | 10.10.1.1) ─wired─ D(10.10.1.2)
#
# A, D are client robots and are intentionally identical to IP; B, C are peer computing devices with double-mouth listening (network.zenoh.listen).
# Inspection: Discover, cross-distribution by requirements.name (checking drop points by netns process),
#       Blob crosses 64B/1MiB/8MiB, B stops and restarts.
#
# Usage: tests/mesh_gateway/run_mesh.sh < package catalogue of setup> [output directory]
# Quit code: 0 all passed; 1 failed; 2 used / environment error.
# ==============================================================================
set -u
SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
if [ "${R2R_MESH_INNER:-}" != 1 ]; then
    RT="$(cd "${1:?用法: $0 <runtime> [out]}" && pwd)"
    OUT="${2:-$(mktemp -d /tmp/r2r-mesh-XXXX)}"; mkdir -p "$OUT"; OUT="$(cd "$OUT" && pwd)"
    [ -x "$RT/run.sh" ] && [ -x "$RT/r2r" ] || { echo "不是分发包目录: $RT"; exit 2; }
    unshare --user --map-root-user --net true 2>/dev/null || { echo "本机不支持 unprivileged user namespace"; exit 2; }
    R2R_MESH_INNER=1 RT="$RT" OUT="$OUT" exec unshare --user --map-root-user --pid --fork --mount-proc --mount --net bash "$0"
fi

FAIL=0
pass(){ echo "PASS $*"; }
fail(){ echo "FAIL $*"; FAIL=1; }
x(){ nsenter --net=/run/netns/$1 "${@:2}"; }
cli(){ timeout 60 "$RT/r2r" --socket "$OUT/run/$1.sock" "${@:2}"; }

# -------------------------------------------------------------------------------------------------------------------------
mount -t tmpfs none /run; mkdir -p /run/netns
for n in A B C D W; do ip netns add $n; ip -n $n link set lo up; done
ip link add a0 netns A type veth peer name b0 netns B
ip link add d0 netns D type veth peer name c0 netns C
ip -n A addr add 10.10.1.2/24 dev a0; ip -n B addr add 10.10.1.1/24 dev b0
ip -n D addr add 10.10.1.2/24 dev d0; ip -n C addr add 10.10.1.1/24 dev c0
ip -n W link add br0 type bridge; ip -n W link set br0 up
ip link add b1 netns B type veth peer name wb netns W
ip link add c1 netns C type veth peer name wc netns W
ip -n W link set wb master br0; ip -n W link set wc master br0
ip -n B addr add 192.168.50.2/24 dev b1; ip -n C addr add 192.168.50.3/24 dev c1
for l in "A a0" "B b0" "B b1" "C c0" "C c1" "D d0" "W wb" "W wc"; do set -- $l; ip -n $1 link set $2 up; done
for i in $(seq 1 30); do x B ping -c1 -W1 192.168.50.3 >/dev/null 2>&1 && break; sleep 0.5; done
x A ping -c1 -W1 192.168.50.3 >/dev/null 2>&1 && { echo "拓扑错误：A 不应直达 C"; exit 2; }

# -------------------- --------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------------
declare -A NAME=([A]=robot_a [B]=compute_b [C]=compute_c [D]=robot_d)
mkdir -p "$OUT/cfg" "$OUT/run" "$OUT/marks"
cap(){ printf '  - id: "%s"\n    implementations:\n      - {name: "%s", driver: "python", profiles: [{name: "Default", quality: 1.0, params: {}, costs: {energy: 0.0, compute: 0.0, latency: 0.1}}]}\n' "$1" "$2"; }
gen(){ local n=$1 mode=$2 ip=$3 conn=$4 listen=$5 d="$OUT/cfg/$1"; mkdir -p "$d"
  { echo "uuid: \"mesh_$n\""; echo "robot: {name: \"${NAME[$n]}\", vendor: \"Test\", product: \"P$n\"}"
    echo "morphology: {type: \"Humanoid\"}"; echo "capabilities:"
    cap R2R.Test.Marker Marker; cap R2R.Test.BlobPortProducer BlobPortProducer; cap R2R.Test.BlobPortConsumer BlobPortConsumer; } > "$d/manifest.yaml"
  cat > "$d/node.yaml" <<EOF
node: {manifest_path: "manifest.yaml", log_level: "info"}
network:
  interface_ip: "$ip"
  file_transfer: {window: 4}
  zenoh: {mode: "$mode", connect: $conn, ${listen:+listen: $listen, }listen_port: 7447}
  visualization: {port: 0}
collaboration: {bidding_window_ms: 500, silent_threshold: 0.1}
tasks: {config_path: "../tasks.yaml"}
time_sync: {enabled: false}
extensions: {python_primitive_dir: "$RT/primitives/python", cpp_primitive_dir: "$RT/primitives/cpp", worker_pool_size: 1}
daemon: {socket_path: "$OUT/run/$n.sock"}
EOF
}
gen A client 10.10.1.2    '["tcp/10.10.1.1:7447"]'    ''
gen B peer   192.168.50.2 '["tcp/192.168.50.3:7447"]' '["10.10.1.1", "192.168.50.2"]'
gen C peer   192.168.50.3 '[]'                        '["10.10.1.1", "192.168.50.3"]'
gen D client 10.10.1.2    '["tcp/10.10.1.1:7447"]'    ''
{ echo "tasks:"
  for tag in m f r; do for src in A B D; do for dst in A B C D; do
    echo "  - {id: \"${tag}_${src}${dst}\", type: graph, steps: [{step_id: s, action: R2R.Test.Marker, requirements: {name: \"${NAME[$dst]}\"}, params: {marker_file: \"$OUT/marks/${tag}_${src}${dst}.json\"}}]}"
  done; done; done
  for pair in AD DA AC; do for size in 64 1048576 8388608; do s=${pair:0:1} t=${pair:1:1}
    echo "  - {id: \"blob_${pair}_$size\", type: graph, steps: [{step_id: producer, action: R2R.Test.BlobPortProducer, requirements: {name: \"${NAME[$s]}\"}, params: {port: model, size: $size}}, {step_id: consumer, action: R2R.Test.BlobPortConsumer, requirements: {name: \"${NAME[$t]}\"}, waits: {start: producer}, params: {marker_file: \"$OUT/marks/blob_${pair}_$size.json\", expect_port: model}}]}"
  done; done; } > "$OUT/cfg/tasks.yaml"

# ---------- Starts ----------
start(){ rm -f "$OUT/run/$1.sock"
  x $1 env -u PYTHONPATH -u http_proxy -u https_proxy -u HTTP_PROXY -u HTTPS_PROXY -u ALL_PROXY -u all_proxy \
    env XDG_CONFIG_HOME="$OUT/state/$1" R2R_STATE_FILE="$OUT/state/$1/state.json" timeout 600 "$RT/run.sh" "$OUT/cfg/$1/node.yaml" >> "$OUT/$1.log" 2>&1 &
  for i in $(seq 1 60); do [ -S "$OUT/run/$1.sock" ] && return; sleep 0.5; done; fail "start $1"; }
stop_b(){ for p in $(pgrep -x r2r_daemon); do tr '\0' ' ' < /proc/$p/cmdline | grep -q "cfg/B/node.yaml" && kill $p; done
  sleep 1; for p in $(pgrep -x r2r_worker); do [ "$(readlink /proc/$p/ns/net)" = "${NS[B]}" ] && kill -9 $p; done; }
for n in C B A D; do start $n; done
declare -A NS; for n in A B C D; do NS[$n]=$(x $n readlink /proc/self/ns/net); done
ran_on(){ local f=$1; [ -f "$f" ] || { echo none; return; }
  local pid; pid=$(python3 -c "import json,sys;print(json.load(open(sys.argv[1]))['pid'])" "$f")
  local ns; ns=$(readlink /proc/$pid/ns/net 2>/dev/null); for n in A B C D; do [ "$ns" = "${NS[$n]}" ] && { echo $n; return; }; done; echo "?"; }
status(){ cli $1 run $2 --wait 2>&1 | sed 's/\x1b\[[0-9;]*m//g' | grep -oE "COMPLETED|FAILED|CANCELLED" | head -1; }
seen(){ cli $1 list nodes 2>&1 | sed 's/\x1b\[[0-9;]*m//g' | grep -oE "robot_[ad]|compute_[bc]" | sort -u | tr '\n' ' '; }
sleep 12

# 1. Discovery -
for n in A B C D; do s=$(seen $n); [ "$s" = "compute_b compute_c robot_a robot_d " ] && pass "discovery $n" || fail "discovery $n sees: $s"; done

# 2. Issued by name to check drop points in the implementation process nets -
for src in A B D; do for dst in A B C D; do
  st=$(status $src m_${src}${dst}); on=$(ran_on "$OUT/marks/m_${src}${dst}.json")
  [ "$st" = COMPLETED ] && [ "$on" = $dst ] && pass "dispatch $src->$dst" || fail "dispatch $src->$dst status=$st ran_on=$on"
done; done

# ---------- 3. Blob, double jump, ----------.
for pair in AD DA AC; do for size in 64 1048576 8388608; do t=blob_${pair}_$size
  st=$(status A $t); f="$OUT/marks/$t.json"
  ok=$( [ -f "$f" ] && python3 -c "import json,sys;d=json.load(open(sys.argv[1]));print(d['got_size']==int(sys.argv[2]) and d['port_hit'])" "$f" $size )
  [ "$st" = COMPLETED ] && [ "$ok" = True ] && pass "blob $t" || fail "blob $t status=$st marker_ok=${ok:-none}"
done; done

OUT="$OUT" python3 "$SCRIPT_DIR/check_network.py" || fail "network diagnostics/file transfer"

# ---------- 4. B Stopped: A Locally as usual, explicitly failed (without hanging) ---------- through distribution of B
stop_b; sleep 8
st=$(status A f_AA); [ "$st" = COMPLETED ] && [ "$(ran_on "$OUT/marks/f_AA.json")" = A ] && pass "B-down local A" || fail "B-down local A status=$st"
for dst in C D; do s0=$(date +%s); st=$(status A f_A$dst); dt=$(( $(date +%s)-s0 ))
  [ "$st" = FAILED ] && [ ! -f "$OUT/marks/f_A$dst.json" ] && [ $dt -lt 40 ] && pass "B-down A->$dst fails in ${dt}s" || fail "B-down A->$dst status=$st ${dt}s"; done

# ---------- 5. B restart: A Autoreconnection to ----------
start B; ok=0
for i in $(seq 1 30); do [ "$(seen A)" = "compute_b compute_c robot_a robot_d " ] && { ok=1; break; }; sleep 1; done
[ $ok = 1 ] && pass "B-restart rejoin in ~${i}s" || fail "B-restart A sees: $(seen A)"
for dst in C D; do st=$(status A r_A$dst); [ "$st" = COMPLETED ] && [ "$(ran_on "$OUT/marks/r_A$dst.json")" = $dst ] && pass "B-restart A->$dst" || fail "B-restart A->$dst status=$st"; done

pkill -x r2r_daemon; sleep 1; pkill -9 -x r2r_worker 2>/dev/null
echo; [ $FAIL = 0 ] && echo "ALL PASS (logs: $OUT)" || echo "SOME FAILED (logs: $OUT)"
exit $FAIL
