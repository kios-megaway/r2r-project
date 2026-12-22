#!/usr/bin/env bash
# Targeted cancellation E2E: Real daemon + Worker; sentenced to return from tag file written in primitive with CLI.
#   1. cancel <a session > → Only a received cancellation, two b sessions running as usual
#   2. cancel --task b_task → b exits both sessions
#   3. cancel <Job session > → Denied and advised job stop, Job is still running
#   4. cancel < non-existent session >
#   5. cancel (Uninvolved) All stop (including Job sessions, compatible with old behaviour)
#   R2R_E2E_PKG=<'s release root >: daemon and CLI uses insider products.
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../.." && pwd)
PKG=${R2R_E2E_PKG:-}; SOCK=/tmp/r2r_cancel_e2e.sock; PORT=7498
W=$(mktemp -d /tmp/r2r-cancel-e2e-XXXXXX); cp -r "$H/project" "$W/"; mkdir -p "$W/home"
ss -ltn 2>/dev/null | grep -q ":$PORT " && { echo "端口 $PORT 已被占用"; exit 2; }
rm -f /tmp/r2r_job_e2e_c?.log "$SOCK"
envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home R2R_PROCESS_POOL_SIZE=4)
if [ -n "$PKG" ]; then
  env -i "${envs[@]}" timeout 150 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
  CLI=("$PKG/r2r")
else
  ph=$(python3 -c 'import sys;print(sys.base_prefix)'); [ -d /usr/local/lib/python3.10/encodings ] && ph=/usr/local
  env -i "${envs[@]}" LD_LIBRARY_PATH="$R/build/lib" PYTHONHOME="$ph" \
    timeout 150 "$R/build/bin/r2r_daemon" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
  CLI=(env LD_LIBRARY_PATH="$R/build/lib" "$R/build/bin/r2r_cli")
fi
TPID=$!
for i in $(seq 60); do [ -S "$SOCK" ] && break; sleep 0.5; done
DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
[ -n "$DAEMON" ] || { echo "daemon 未起来"; tail -20 "$W/daemon.log"; exit 1; }
cli() { "${CLI[@]}" --socket "$SOCK" --json "$@" 2>&1; }
sids() {  # sids <task> → 运行中会话 id（空格分隔）
  cli list sessions | python3 -c "
import json,sys
t=sys.stdin.read(); d=json.loads(t[t.index('{'):])
print(' '.join(s['session_id'] for s in d.get('data',{}).get('sessions',[]) if s.get('task_name')=='$1' and s.get('status')=='RUNNING'))"
}
cnt() { grep -c "\"ev\": \"$2\"" "/tmp/r2r_job_e2e_$1.log" 2>/dev/null || true; }
ok() { python3 -c "import json,sys;t=sys.stdin.read();print(json.loads(t[t.index('{'):]).get('success'))"; }
msg() { python3 -c "import json,sys;t=sys.stdin.read();print(json.loads(t[t.index('{'):]).get('message',''))"; }

sleep 3
cli run a_task > /dev/null; cli run b_task > /dev/null; cli run b_task > /dev/null; sleep 4
A=$(sids a_task); B=$(sids b_task); J=$(sids j_task)
echo "a=[$A] b=[$B] j=[$J] starts a=$(cnt ca start) b=$(cnt cb start) j=$(cnt cj start)"
# `cancel $A ' will be reduced to non-particular cancel when id is not reached, and the test will be meaningless: a direct judgment fails.
if [ -z "$A" ] || [ -z "$B" ] || [ -z "$J" ]; then
  echo "FAIL 未取到会话 id"; kill "$TPID" 2>/dev/null; sleep 2; kill -9 "$DAEMON" 2>/dev/null
  pkill -9 -P "$DAEMON" -x r2r_worker 2>/dev/null; echo "保留现场: $W"; exit 1
fi

R1=$(cli cancel $A); sleep 2
S1="ok=$(echo "$R1" | ok) a_stop=$(cnt ca stop) b_stop=$(cnt cb stop) b_running=$(sids b_task | wc -w) j_stop=$(cnt cj stop)"
R2=$(cli cancel --task b_task); sleep 2
S2="ok=$(echo "$R2" | ok) b_stop=$(cnt cb stop) b_running=$(sids b_task | wc -w) j_running=$(sids j_task | wc -w)"
R3=$(cli cancel $J); sleep 1
S3="ok=$(echo "$R3" | ok) msg=$(echo "$R3" | msg | grep -c 'job stop') j_stop=$(cnt cj stop) j_running=$(sids j_task | wc -w)"
R4=$(cli cancel sess_doesnotexist)
S4="ok=$(echo "$R4" | ok)"
R5=$(cli cancel --task a_task)
S5="ok=$(echo "$R5" | ok)"
R6=$(cli cancel); sleep 2
S6="ok=$(echo "$R6" | ok) j_stop=$(cnt cj stop)"
kill "$TPID" 2>/dev/null; for i in $(seq 100); do kill -0 "$DAEMON" 2>/dev/null || break; sleep 0.1; done
kill -9 "$DAEMON" 2>/dev/null; pkill -9 -P "$DAEMON" -x r2r_worker 2>/dev/null
printf '1 单会话   %s\n2 按任务   %s\n3 Job会话  %s\n4 不存在   %s\n5 已结束   %s\n6 全部     %s\n' "$S1" "$S2" "$S3" "$S4" "$S5" "$S6"
bad=()
[ "$(echo "$A" | wc -w)" = 1 ] && [ "$(echo "$B" | wc -w)" = 2 ] && [ "$(echo "$J" | wc -w)" = 1 ] || bad+=("初始会话数")
[ "$S1" = "ok=True a_stop=1 b_stop=0 b_running=2 j_stop=0" ] || bad+=("单会话取消")
[ "$S2" = "ok=True b_stop=2 b_running=0 j_running=1" ] || bad+=("按任务取消")
[ "$S3" = "ok=False msg=1 j_stop=0 j_running=1" ] || bad+=("Job 会话应被拒")
[ "$S4" = "ok=False" ] || bad+=("不存在的会话应报错")
[ "$S5" = "ok=False" ] || bad+=("已结束任务应报错")
case "$S6" in "ok=True j_stop="[1-9]*) ;; *) bad+=("无参 cancel 全停");; esac
[ ${#bad[@]} -eq 0 ] && echo PASS || echo "FAIL ${bad[*]}"
[ ${#bad[@]} -eq 0 ] && { rm -rf "$W" /tmp/r2r_job_e2e_c?.log; exit 0; } || { echo "保留现场: $W"; exit 1; }
