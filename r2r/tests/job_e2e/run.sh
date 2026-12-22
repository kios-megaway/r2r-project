#!/usr/bin/env bash
# Job Layer E2E: Real daemon + Worker. The verdicts are all from tag files, process and daemon logs, and do not believe that RPC is self-proclaimed.
#   boot      svc Self-initiation; dep only starts after svc is ready (2s)
#   Restart kill-9 svc is working session FAILED Quest svc start again (new pid)
#   Interval pick every 3s
#   rpc       job list / job disable tick boom does not trigger disabled after restarting daemon
#   Shutdown SIGTERM → dep before svc receives cancel and write stop tag, daemon exits on time
#   R2R_E2E_PKG=< release package root >: run.sh in package; default development tree build/.
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../.." && pwd)
PKG=${R2R_E2E_PKG:-}; SOCK=/tmp/r2r_job_e2e.sock; PORT=7497
W=$(mktemp -d /tmp/r2r-job-e2e-XXXXXX); cp -r "$H/project" "$W/"; mkdir -p "$W/home"
ss -ltn 2>/dev/null | grep -q ":$PORT " && { echo "端口 $PORT 已被占用"; exit 2; }
rm -f /tmp/r2r_job_e2e_*.log "$SOCK"
envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home)
TPID=""; DAEMON=""
start() {  # $1 = 日志名
  rm -f "$SOCK"
  if [ -n "$PKG" ]; then
    env -i "${envs[@]}" timeout 200 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/$1" 2>&1 &
  else
    local ph; ph=$(python3 -c 'import sys;print(sys.base_prefix)'); [ -d /usr/local/lib/python3.10/encodings ] && ph=/usr/local
    env -i "${envs[@]}" LD_LIBRARY_PATH="$R/build/lib" PYTHONHOME="$ph" \
      timeout 200 "$R/build/bin/r2r_daemon" "$W/project/config/node.yaml" > "$W/$1" 2>&1 &
  fi
  TPID=$!
  for i in $(seq 60); do [ -S "$SOCK" ] && break; sleep 0.5; done
  DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
  [ -n "$DAEMON" ] || { echo "daemon 未起来"; tail -20 "$W/$1"; exit 1; }
}
stop() {  # 返回 daemon 退出耗时（秒）
  local t0; t0=$(date +%s.%N)
  kill "$TPID" 2>/dev/null
  for i in $(seq 300); do kill -0 "$DAEMON" 2>/dev/null || break; sleep 0.1; done
  if kill -0 "$DAEMON" 2>/dev/null; then echo "HUNG"; kill -9 "$DAEMON"; fi
  pkill -9 -P "$DAEMON" -x r2r_worker 2>/dev/null; sleep 0.5
  python3 -c "import sys,time;print('%.1f'%(time.time()-float(sys.argv[1])))" "$t0"
}
rpc() {  # rpc <command> [json-params]
  python3 - "$SOCK" "$1" "${2:-{\}}" <<'PY'
import json, socket, struct, sys
s = socket.socket(socket.AF_UNIX); s.settimeout(10); s.connect(sys.argv[1])
p = json.dumps({"command": sys.argv[2], "params": json.loads(sys.argv[3])}).encode()
s.sendall(struct.pack("!I", len(p)) + p)
def rx(n):
    b = b""
    while len(b) < n:
        c = s.recv(n - len(b))
        if not c: raise EOFError
        b += c
    return b
n = struct.unpack("!I", rx(4))[0]; print(rx(n).decode())
PY
}
starts() { grep -c '"ev": "start"' "/tmp/r2r_job_e2e_$1.log" 2>/dev/null || true; }
first_t() { python3 -c "import json,sys;print([json.loads(l)['t'] for l in open(sys.argv[1]) if '\"start\"' in l][0])" "/tmp/r2r_job_e2e_$1.log" 2>/dev/null; }

# First round
start daemon1.log
sleep 6
R_BOOT_SVC=$(starts svc); R_BOOT_DEP=$(starts dep)
GAP=$(python3 -c "import sys;print('%.2f'%(float(sys.argv[1])-float(sys.argv[2])))" "$(first_t dep)" "$(first_t svc)" 2>/dev/null || echo -1)
LIST1=$(rpc job_list)

# restart: find the tasker for svc (start marked pid)kill-9
SVC_PID=$(python3 -c "import json,sys;print([json.loads(l)['pid'] for l in open(sys.argv[1]) if '\"start\"' in l][-1])" /tmp/r2r_job_e2e_svc.log)
kill -9 "$SVC_PID"; sleep 6
R_SVC_AFTER=$(starts svc)
SVC_PID2=$(python3 -c "import json,sys;print([json.loads(l)['pid'] for l in open(sys.argv[1]) if '\"start\"' in l][-1])" /tmp/r2r_job_e2e_svc.log)

TICKS1=$(wc -l < /tmp/r2r_job_e2e_tick.log 2>/dev/null || echo 0)
rpc job_disable '{"id":"tick"}' > /dev/null; sleep 1
TICKS2=$(wc -l < /tmp/r2r_job_e2e_tick.log 2>/dev/null || echo 0); sleep 5
TICKS3=$(wc -l < /tmp/r2r_job_e2e_tick.log 2>/dev/null || echo 0)
HIST=$(rpc job_history '{"id":"svc"}')

: > /tmp/r2r_job_e2e_svc.log.stop; : > /tmp/r2r_job_e2e_dep.log.stop
DOWN1=$(stop)
ORDER=$(grep -oE "\[Job\] shutdown：取消 (svc|dep)" "$W/daemon1.log" | sed 's/.*取消 //' | tr '\n' ' ')
STOPS_SVC=$(grep -c '"ev": "stop"' /tmp/r2r_job_e2e_svc.log || true); STOPS_DEP=$(grep -c '"ev": "stop"' /tmp/r2r_job_e2e_dep.log || true)
STOP_ORDER=$(python3 - <<'PY'
import json
def last_stop(n):
    t=[json.loads(l)["t"] for l in open("/tmp/r2r_job_e2e_%s.log"%n) if '"stop"' in l]
    return t[-1] if t else None
a,b=last_stop("dep"),last_stop("svc")
print("dep<svc" if a and b and a<=b else "bad(%s,%s)"%(a,b))
PY
)

# ---------------- Second round: Enduring
start daemon2.log; sleep 7
LIST2=$(rpc job_list)
TICKS4=$(wc -l < /tmp/r2r_job_e2e_tick.log 2>/dev/null || echo 0)
DOWN2=$(stop)

python3 - "$W" <<PY
import json, sys
W = sys.argv[1]
def st(lst, jid):
    d = json.loads(lst).get("data", {})
    return {j["id"]: j for j in d.get("jobs", [])}.get(jid, {})
L1, L2 = """$LIST1""", """$LIST2"""
hist = json.loads("""$HIST""").get("data", {}).get("history", [])
r = {"boot_svc": $R_BOOT_SVC, "boot_dep": $R_BOOT_DEP, "dep_after_svc_s": float("$GAP"),
     "svc_state": st(L1, "svc").get("state"), "dep_state": st(L1, "dep").get("state"),
     "svc_starts_after_kill": $R_SVC_AFTER, "svc_pid": [$SVC_PID, $SVC_PID2],
     "ticks": [$TICKS1, $TICKS2, $TICKS3, $TICKS4], "svc_history": [h.get("result") for h in hist],
     "shutdown_order": "$ORDER".split(), "stop_order": "$STOP_ORDER", "stops": [$STOPS_DEP, $STOPS_SVC],
     "down_s": ["$DOWN1", "$DOWN2"], "tick_after_restart": st(L2, "tick").get("state")}
print(json.dumps(r, ensure_ascii=False))
bad = []
if r["boot_svc"] < 1 or r["boot_dep"] < 1: bad.append("boot 未拉起")
if r["dep_after_svc_s"] < 1.9: bad.append("dep 未等 svc 就绪")
if r["svc_state"] != "ready" or r["dep_state"] != "ready": bad.append("job_list 状态")
if r["svc_starts_after_kill"] < 2 or r["svc_pid"][0] == r["svc_pid"][1]: bad.append("svc 崩溃后未重启")
if "FAILED" not in r["svc_history"]: bad.append("历史里没有 FAILED")
if r["ticks"][0] < 2: bad.append("interval 未按 3s 触发")
if r["ticks"][2] != r["ticks"][1]: bad.append("disable 后仍触发")
if r["ticks"][3] != r["ticks"][2] or r["tick_after_restart"] != "disabled": bad.append("disable 未持久化")
if r["shutdown_order"][:2] != ["dep", "svc"] or r["stop_order"] != "dep<svc": bad.append("关停顺序")
if r["stops"][0] < 1 or r["stops"][1] < 1: bad.append("常驻任务未协作退出")
if any(d == "HUNG" or float(d) > 15 for d in r["down_s"]): bad.append("daemon 关停超时")
print("PASS" if not bad else "FAIL %s" % bad); sys.exit(1 if bad else 0)
PY
rc=$?; [ $rc -eq 0 ] && rm -rf "$W" /tmp/r2r_job_e2e_*.log* || echo "保留现场: $W"; exit $rc
