#!/usr/bin/env bash
# Worker refork returns: fixed pool 2 individual worker, all SIGKILL during free time, and running 4 tasks.
#   According to the law (do not believe the component):
#     All 4 Sessions COMPLETED - Old Realm sends dead taskers, first 2 FAILED
#     After 2., the r2r_worker subprocess that survives in the name of daemon coincides with the 2 subprocess, with no zombies.
#     The 3. log has "exited during free time."
#   R2R_E2E_PKG=< release package root >: run.sh in package; default development tree build/.
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../.." && pwd)
PKG=${R2R_E2E_PKG:-}; SOCK=/tmp/r2r_refork_e2e.sock; PORT=7496; POOL=2; N=4
W=$(mktemp -d /tmp/r2r-refork-e2e-XXXXXX); cp -r "$H/project" "$W/"; mkdir -p "$W/home"
ss -ltn 2>/dev/null | grep -q ":$PORT " && { echo "端口 $PORT 已被占用"; exit 2; }
rm -f "$SOCK"
envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json
      XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home R2R_PROCESS_POOL_SIZE=$POOL)
if [ -n "$PKG" ]; then
  env -i "${envs[@]}" timeout 120 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
else
  ph=$(python3 -c 'import sys;print(sys.base_prefix)'); [ -d /usr/local/lib/python3.10/encodings ] && ph=/usr/local
  env -i "${envs[@]}" LD_LIBRARY_PATH="$R/build/lib" PYTHONHOME="$ph" \
    timeout 120 "$R/build/bin/r2r_daemon" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
fi
TPID=$!
for i in $(seq 60); do [ -S "$SOCK" ] && break; sleep 0.5; done
DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
[ -n "$DAEMON" ] || { echo "daemon 未起来"; tail -20 "$W/daemon.log"; exit 1; }
sleep 2
mapfile -t VICTIMS < <(pgrep -P "$DAEMON" -x r2r_worker)
echo "W=$W daemon=$DAEMON workers=${VICTIMS[*]:-<none>} ${PKG:+(包 $PKG)}"
[ "${#VICTIMS[@]}" -eq "$POOL" ] || { echo "初始 worker 数 ${#VICTIMS[@]} != $POOL"; kill "$TPID"; exit 1; }
kill -9 "${VICTIMS[@]}"; sleep 1

OUT=$(python3 - "$SOCK" "$N" <<'PY'
import json, socket, struct, sys, time
SOCK, N = sys.argv[1], int(sys.argv[2])
def call(cmd, params=None):
    s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(SOCK)
    p = json.dumps({"command": cmd, "params": params or {}}).encode(); s.sendall(struct.pack("!I", len(p)) + p)
    def rx(n):
        b = b""
        while len(b) < n:
            c = s.recv(n - len(b))
            if not c: raise EOFError
            b += c
        return b
    n = struct.unpack("!I", rx(4))[0]; r = json.loads(rx(n)); s.close(); return r
def sessions(): return call("list_sessions", {"limit": 200}).get("data", {}).get("sessions", [])
res = []
for i in range(N):
    before = {x["session_id"] for x in sessions()}
    call("execute_task", {"task_name": "refork_probe"})
    st, t0 = None, time.time()
    while time.time() - t0 < 20:
        ss = [x for x in sessions() if x.get("task_name") == "refork_probe" and x["session_id"] not in before]
        if ss and ss[0].get("status") not in ("RUNNING", "PENDING", "ACCEPTED", "BIDDING"):
            st = ss[0]["status"]; break
        time.sleep(0.3)
    res.append(st)
print(json.dumps(res))
PY
)
sleep 1
ALIVE=$(pgrep -P "$DAEMON" -x r2r_worker | wc -l)
ZOMBIE=$(ps -o stat= --ppid "$DAEMON" 2>/dev/null | grep -c '^Z' || true)
PROBE=$(grep -c "空闲时已退出" "$W/daemon.log" || true)
kill "$TPID" 2>/dev/null; for i in $(seq 50); do kill -0 "$DAEMON" 2>/dev/null || break; sleep 0.1; done
kill -9 "$DAEMON" 2>/dev/null; pkill -9 -P "$DAEMON" -x r2r_worker 2>/dev/null
echo "statuses=$OUT alive_after=$ALIVE zombies=$ZOMBIE idle_probe_hits=$PROBE"
python3 - "$OUT" "$ALIVE" "$ZOMBIE" "$PROBE" "$POOL" <<'PY'
import json, sys
st = json.loads(sys.argv[1] or "[]"); alive, zombie, probe, pool = map(int, sys.argv[2:])
bad = []
if st != ["COMPLETED"] * len(st) or not st: bad.append("会话 %s" % st)
if alive != pool: bad.append("存活 worker %d != %d" % (alive, pool))
if zombie: bad.append("僵尸 %d" % zombie)
if probe < 1: bad.append("未见派发前探活")
print("PASS" if not bad else "FAIL %s" % bad); sys.exit(1 if bad else 0)
PY
rc=$?; [ $rc -eq 0 ] && rm -rf "$W" || echo "保留现场: $W"; exit $rc
