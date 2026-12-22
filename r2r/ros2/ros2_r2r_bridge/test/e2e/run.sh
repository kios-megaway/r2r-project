#!/usr/bin/env bash
# ros2_r2r_bridge E2E: Real R2R daemon + Worker, Bridge node, ROS probe
#   to_ros          R2R Twist x 5 (article 3 mixed Pose) ROS /r2r_twist received x=0,1,3,4
#   from_ros        ROS /ros_twist 5Hz → R2R subscribes to continuously increasing Twist objects
#   tensor_to_ros R2R 4MB Tensor (@r2r.blob sideline, only references in frame) →ROS complete data sha
#   tensor_from_ros ROS 4MB Tensor →bridge → R2R Worker pulls back the sha
#   loop Two-way Map: R2R issues 5, R2R subscriptions and ROS /loop coincide with 5 (no return ring)
#   range           sensor_msgs/Range: Discrepancies in the structure of Foxy/Humble are rejected; Jazzy agrees with R2R
#
# Environmental variables (all options):
#   R2R_E2E_PKG=< release root >     daemon and bridge are packaged; ROS workspace is now compiled from ros2/ in the package
#                                    Default: Development of tree build/ + prepared R2R_ROS_WS (lack /tmp/r2r-ros-ws)
#   R2R_E2E_ROS=host | docker:< Mirror side of >  ROS (bridge + probe) in this machine or in a container (e.g. ros:jazzy-ros-base, R2R_E2E_PKG)
#   R2R_E2E_REMOTE=user@host daemon to the remote end (requires R2R_E2E_REMOTE_PKG=sh password to unpressure and setup the root of the remote; ssh password to walk SSHPASS)
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../../../.." && pwd)
PKG=${R2R_E2E_PKG:-}; ROS=${R2R_E2E_ROS:-host}; REMOTE=${R2R_E2E_REMOTE:-}; RPKG=${R2R_E2E_REMOTE_PKG:-}
PORT=7495
[ -n "$PKG" ] && PKG=$(cd "$PKG" && pwd)
case "$ROS" in host|docker:*) ;; *) echo "R2R_E2E_ROS 只能是 host 或 docker:<镜像>"; exit 2;; esac
[[ "$ROS" == docker:* && -z "$PKG" ]] && { echo "容器模式需要 R2R_E2E_PKG"; exit 2; }
[ -n "$REMOTE" ] && [ -z "$RPKG" ] && { echo "远端模式需要 R2R_E2E_REMOTE_PKG"; exit 2; }

W=$(mktemp -d /tmp/r2r-bridge-e2e-XXXXXX) || exit 1
SOCK="$W/daemon.sock"
mkdir -p "$W/res" "$W/rhome"
cp -r "$H/project" "$W/"
sed -i "s#/tmp/r2r_bridge_e2e.sock#$SOCK#" "$W/project/config/node.yaml"
sed -i "s#/tmp/r2r_br_#$W/r2r_br_#g" "$W/project/config/tasks.yaml"
sed "s#/tmp/r2r_types_e2e.sock#$SOCK#" "$R/tests/msg_types_e2e/drive.py" > "$W/drive.py"
DIP=127.0.0.1
if [ -n "$REMOTE" ]; then
  SSH=(sshpass -e ssh -o StrictHostKeyChecking=no -o UserKnownHostsFile=/dev/null -o LogLevel=ERROR "$REMOTE")
  DIP=${REMOTE#*@}
  sed -i "s/interface_ip: \"127.0.0.1\"/interface_ip: \"$DIP\"/" "$W/project/config/node.yaml"
  # Cross-links can be slow (actually, Wi-Fi ~8 Mbit/s, a 4MB Tensor pulls around 4s): relax Tensor's window, and I'm not sure if it's too late.
  # Says it's not relaxed. Dive.py each job and 20s, the window can't be bigger.
  sed -i '/tensor_from_ros/,/output_file/ s/topic: "demo\/tensor_from_ros", /topic: "demo\/tensor_from_ros", duration: 16.0, /' "$W/project/config/tasks.yaml"
fi
sed "s#tcp/127.0.0.1:$PORT#tcp/$DIP:$PORT#" "$H/bridge.yaml" > "$W/bridge.yaml"
echo "W=$W  daemon=${REMOTE:-local}${PKG:+ (包 $PKG)}  ROS=$ROS"

stop_group() {
  local leader="$1"
  [ -n "$leader" ] || return 0
  kill -TERM -- "-$leader" 2>/dev/null || return 0
  for _ in $(seq 100); do
    kill -0 -- "-$leader" 2>/dev/null || return 0
    sleep .1
  done
  kill -KILL -- "-$leader" 2>/dev/null || true
  return 1
}

# ------------------------------------------------------------------ daemon
start_daemon() {
  if [ -n "$REMOTE" ]; then
    RW="$W"; "${SSH[@]}" "mkdir -m 700 $RW && mkdir $RW/home" || return 1
    tar -C "$W" -cf - project drive.py | "${SSH[@]}" "tar -C $RW -xf -"
    "${SSH[@]}" "ss -ltn | grep -q ':$PORT ' && { echo 端口 $PORT 已被占用; exit 2; }; true" || exit 2
    # Split cd with a semicolon to ensure $! Point to timeout; stdin/stdout/stderr can return immediately after re-direction.
    TPID=$("${SSH[@]}" "cd $RW; setsid nohup env -i HOME=\$HOME PATH=/usr/bin:/bin R2R_STATE_FILE=$RW/home/s.json \
        XDG_CONFIG_HOME=$RW/home XDG_STATE_HOME=$RW/home timeout 200 $RPKG/run.sh $RW/project/config/node.yaml \
        > $RW/daemon.log 2>&1 < /dev/null & echo \$!")
    for i in $(seq 60); do "${SSH[@]}" "[ -S $SOCK ]" && break; sleep 0.5; done
    DAEMON=$("${SSH[@]}" "pgrep -P $TPID -x r2r_daemon")
  else
    ss -ltn 2>/dev/null | grep -q ":$PORT " && { echo "端口 $PORT 已被占用: $(ss -ltnp 2>/dev/null | grep ":$PORT ")"; exit 2; }
    local envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json
                XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home)
    mkdir -p "$W/home"
    # daemon cannot take ROS environment (PYTHONPATH blends into Worker), so env -i
    if [ -n "$PKG" ]; then
      setsid env -i "${envs[@]}" timeout 200 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
    else
      setsid env -i "${envs[@]}" LD_LIBRARY_PATH="$R/build/lib" \
        timeout 200 "$R/build/bin/r2r_daemon" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
    fi
    TPID=$!
    for i in $(seq 60); do [ -S "$SOCK" ] && break; sleep 0.5; done
    DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
  fi
  [ -n "$DAEMON" ] || { echo "daemon 未起来"; return 1; }
  sleep 2
}

run_tasks() {
  if [ -n "$REMOTE" ]; then "${SSH[@]}" "XDG_CONFIG_HOME=$RW/home timeout 150 python3 $RW/drive.py $*"
  else XDG_CONFIG_HOME="$W/home" timeout 150 python3 "$W/drive.py" "$@"; fi
}

collect() {
  for f in from_ros tensor_pub tensor_sub loop; do
    if [ -n "$REMOTE" ]; then "${SSH[@]}" "cat $RW/r2r_br_$f.json 2>/dev/null" > "$W/res/$f.json"
    else cp "$W/r2r_br_$f.json" "$W/res/$f.json" 2>/dev/null; fi
  done
  [ -n "$REMOTE" ] && "${SSH[@]}" "cat $RW/daemon.log" > "$W/daemon.log"
}

# timeout will track Daemon and Worker within the group.
stop_daemon() {
  [ -n "$TPID" ] || return 0
  if [ -n "$REMOTE" ]; then
    "${SSH[@]}" "$(declare -f stop_group); stop_group $TPID" || HUNG=1
    "${SSH[@]}" "rm -rf -- $RW" >/dev/null 2>&1 || true
  else
    stop_group "$TPID" || HUNG=1
    wait "$TPID" 2>/dev/null || true
  fi
  TPID=""
  [ "$HUNG" -eq 1 ] && echo "WARN 本次测试的 Daemon 进程组未正常退出"
}

# - - - - - - - - - - - - - - - ROS side
# The bridge + probe runs in the same script; touch ros_ready is ready. The package mode starts with the existing ros2/ workspace in the package.
cat > "$W/ros_side.sh" <<EOF
for f in /opt/ros/*/setup.bash; do source "\$f"; done
echo "\$ROS_DISTRO" > $W/ros_distro
if [ -n "$PKG" ]; then
  colcon --log-base $W/ws/log build --base-paths $PKG/ros2 --build-base $W/ws/build --install-base $W/ws/install \
    > $W/colcon.log 2>&1 || { echo colcon 失败 > $W/ros_failed; exit 1; }
  source $W/ws/install/setup.bash
else
  source ${R2R_ROS_WS:-/tmp/r2r-ros-ws}/install/setup.bash
fi
export ROS_DOMAIN_ID=${ROS_DOMAIN_ID:-73} R2R_ROOT=${PKG:-$R}
ros2 run ros2_r2r_bridge bridge --ros-args -p config:=$W/bridge.yaml -p stats_period_s:=5.0 > $W/bridge.log 2>&1 &
sleep 4
python3 $H/ros_probe.py $W/res/probe.json 170 > $W/probe.log 2>&1 &
sleep 3; touch $W/ros_ready
wait
EOF
CNAME="r2r-e2e-ros-${W##*-}"; RPID=""; TPID=""; DAEMON=""; HUNG=0
start_ros() {
  if [[ "$ROS" == docker:* ]]; then
    docker run --rm -d --name "$CNAME" --network host --ipc host --user "$(id -u):$(id -g)" \
      -e HOME="$W/rhome" -v "$W:$W" -v "$PKG:$PKG:ro" -v "$H:$H:ro" "${ROS#docker:}" bash "$W/ros_side.sh" > /dev/null
  else
    setsid env -i HOME="$HOME" PATH=/usr/bin:/bin LANG=C.UTF-8 bash "$W/ros_side.sh" > "$W/ros_side.log" 2>&1 &
    RPID=$!
  fi
  for i in $(seq 300); do [ -f "$W/ros_ready" ] || [ -f "$W/ros_failed" ] && break; sleep 1; done
  [ -f "$W/ros_ready" ] || { echo "ROS 侧未就绪: $(cat "$W/ros_failed" 2>/dev/null) $(tail -3 "$W/colcon.log" 2>/dev/null)"; return 1; }
}
stop_ros() {
  if [[ "$ROS" == docker:* ]]; then docker stop -t 3 "$CNAME" > /dev/null 2>&1
  elif [ -n "$RPID" ]; then
    stop_group "$RPID" || true
    wait "$RPID" 2>/dev/null || true
    RPID=""
  fi
}

# ------------------------------------------------------------------ Implementation
trap 'stop_ros; stop_daemon' EXIT
trap 'exit 130' INT
trap 'exit 143' TERM
OUT=""
if start_daemon && start_ros; then
  OUT=$(run_tasks to_ros from_ros tensor_to_ros tensor_from_ros loop 2>&1); echo "$OUT"
  sleep 2
fi
stop_ros; collect; stop_daemon
trap - EXIT INT TERM

python3 - "$OUT" "$W" <<'PY'
import json, sys
W = sys.argv[2]
r = {l.split(" ", 1)[0]: json.loads(l.split(" ", 1)[1]) for l in sys.argv[1].splitlines() if l[:1].isalpha() and " {" in l}
def j(n):
    try: return json.load(open("%s/res/%s.json" % (W, n)))
    except Exception: return {}
def text(p):
    try: return open(p, encoding="utf-8", errors="replace").read()
    except Exception: return ""
distro = text(W + "/ros_distro").strip()
bad = [k for k in ("to_ros", "from_ros", "tensor_to_ros", "tensor_from_ros", "loop") if r.get(k, {}).get("status") != "COMPLETED"]
pr = j("probe"); blog = text(W + "/bridge.log")
if pr.get("r2r_twist") != [0.0, 1.0, 3.0, 4.0]: bad.append("to_ros ROS 收到 %s" % pr.get("r2r_twist"))
if "丢弃" not in blog: bad.append("to_ros 桥未记录丢弃 Pose")
fg = j("from_ros").get("got", []); fr = [g["x"] for g in fg]
if len(fr) < 10 or any(b - a != 1.0 for a, b in zip(fr, fr[1:])) or any(g["type"] != "geometry_msgs/msg/Twist" for g in fg):
    bad.append("from_ros R2R 收到 %s" % fr[:12])
sent = j("tensor_pub").get("sent", []); got = [g["sha"] for g in pr.get("r2r_tensor", [])]
if len(sent) != 3 or got != sent or any(g["len"] != 4194304 for g in pr.get("r2r_tensor", [])):
    bad.append("tensor_to_ros 发 %s 收 %s" % (sent, got))
ts = j("tensor_sub").get("got", [])
if len(ts) < 3 or not all(g["sha"] in pr.get("ros_tensor_sent", []) and g["len"] == 4194304 and g["type"] == "r2r_msgs/msg/Tensor" for g in ts):
    bad.append("tensor_from_ros R2R 收到 %d 个 %s" % (len(ts), ts[:1]))
lp = [g["x"] for g in j("loop").get("got", [])]
if lp != [0.0, 1.0, 2.0, 3.0, 4.0] or pr.get("loop") != [0.0, 1.0, 2.0, 3.0, 4.0]:
    bad.append("loop R2R %s / ROS %s" % (lp, pr.get("loop")))
if distro in ("humble", "foxy"):  # Foxy 与 Humble 的 Range 相同（无 variance）
    if "sensor_msgs/msg/Range 两侧结构不同" not in blog: bad.append("%s 上 Range 映射未被拒绝" % distro)
elif "ROS /range <-> R2R demo/range" not in blog:
    bad.append("%s 上 Range 结构应一致却未映射" % (distro or "?"))
print("\n[%s] %s %s" % (distro or "?", "PASS" if not bad else "FAIL", bad))
sys.exit(1 if bad else 0)
PY
rc=$?
[ "$HUNG" -eq 0 ] || rc=1
[ "$rc" -eq 0 ] && rm -rf "$W" || echo "保留现场: $W"
exit $rc
