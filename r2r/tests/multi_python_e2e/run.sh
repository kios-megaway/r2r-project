#!/usr/bin/env bash
# Multi-Python version E2E (run-out package only): Each package-packed version creates a named environment, each with an primitive.
# The primitive is written in Worker, sys.version, PYTHONHOME and venvsite-packages in sys.path; the verdict is that each task really runs on the corresponding version.
#   R2R_E2E_PKG=< release package root > (mandatory) R2R_E2E_PYS="3.9 3.10" (VERSION in default reading package)
set -u
PKG=${R2R_E2E_PKG:?需要 R2R_E2E_PKG=<发布包根>}
PYS=${R2R_E2E_PYS:-$(sed -n 's/^python_versions=//p' "$PKG/VERSION")}
SOCK=/tmp/r2r_mpy_e2e.sock; PORT=7495; MARK=/tmp/r2r_mpy_e2e.log
W=$(mktemp -d /tmp/r2r-mpy-e2e-XXXXXX); mkdir -p "$W/home" "$W/project/config" "$W/project/primitives/python" "$W/venvs"
rm -f "$MARK" "$SOCK"
cli() { "$PKG/r2r" "$@" 2>&1; }
bad=()
envs_yaml=""; caps=""; tasks=""
for v in $PYS; do
  tag=${v//./}; id="R2R.Test.Py$tag"; mod="R2R_Test_Py$tag"
  if [ "$v" = 3.8 ]; then dir="$W/project/primitives/python"
  else
    cli env create "py$tag" --python "$v" --venvs-dir "$W/venvs" > "$W/env-$tag.log" || { bad+=("env create $v"); continue; }
    dir="$W/venvs/py$tag/primitives"; mkdir -p "$dir"
    envs_yaml+="    - { name: py$tag, python_worker_bin: \"$PKG/bin/r2r_worker_py$tag\", venv_site: \"$W/venvs/py$tag/lib/python$v/site-packages\", python_home: \"$PKG/python/$v\", primitive_dir: \"$dir\", pool_size: 1 }
"
  fi
  cat > "$dir/$mod.py" <<PY
import sys
import r2r
from r2r import R2RPrimitiveBase

@r2r.primitive(name="$id", cost=0.05, version="0.1.0", author="R2R Team", spec={
    "summary": "多版本 E2E", "args": [], "inputs": [], "outputs": [], "waits": [], "emits": []})
class P(R2RPrimitiveBase):
    def execute(self):
        with open("$MARK", "a") as f:
            venv = [x for x in sys.path if "/venvs/" in x and x.endswith("site-packages")]
            f.write("$v=%d.%d:%s:%s\n" % (sys.version_info[0], sys.version_info[1], sys.prefix,
                                           venv[0] if venv else "-"))
        return self.create_result(True, "ok")

UserPrimitive = P
PY
  caps+="  - id: \"$id\"
    description: \"x\"
    implementations:
      - { name: \"I\", driver: \"python\", profiles: [ { name: \"Default\", quality: 1.0, params: {}, costs: { energy: 0.0, compute: 0.1, latency: 0.1 } } ] }
"
  tasks+="  - { id: \"t$tag\", type: \"graph\", steps: [ { step_id: \"run\", action: \"$id\" } ] }
"
done
cat > "$W/project/config/node.yaml" <<Y
node: { manifest_path: "manifest.yaml", log_level: "info" }
network: { interface_ip: "127.0.0.1", zenoh: { mode: "peer", connect: [], listen_port: $PORT }, visualization: { port: 30995 } }
collaboration: { bidding_window_ms: 300, silent_threshold: 0.1 }
tasks: { config_path: "tasks.yaml" }
time_sync: { enabled: false }
extensions:
  python_primitive_dir: "../primitives/python"
  cpp_primitive_dir: "../primitives/cpp"
  type_check: strict
  worker_pool_size: 1
  environments:
$envs_yaml
daemon: { socket_path: "$SOCK" }
Y
{ echo 'uuid: "mpy_e2e"'; echo 'morphology: { type: "Humanoid" }'; echo 'capabilities:'; printf '%s' "$caps"; } > "$W/project/config/manifest.yaml"
{ echo 'tasks:'; printf '%s' "$tasks"; } > "$W/project/config/tasks.yaml"

envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home)
env -i "${envs[@]}" timeout 240 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
TPID=$!
for i in $(seq 120); do [ -S "$SOCK" ] && break; sleep 0.5; done
DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
[ -n "$DAEMON" ] || { echo "daemon 未起来"; tail -20 "$W/daemon.log"; echo "保留现场: $W"; exit 1; }
sleep 3
for v in $PYS; do cli --socket "$SOCK" run "t${v//./}" > /dev/null; sleep 3; done
kill "$TPID" 2>/dev/null; for i in $(seq 100); do kill -0 "$DAEMON" 2>/dev/null || break; sleep 0.1; done
kill -9 "$DAEMON" 2>/dev/null; pkill -9 -P "$DAEMON" 2>/dev/null

for v in $PYS; do
  line=$(grep "^$v=" "$MARK" 2>/dev/null | head -1)
  echo "$v -> ${line:-（没跑）}"
  case "$line" in "$v=$v:"*) ;; *) bad+=("$v 没跑在 $v 上");; esac
  if [ "$v" != 3.8 ]; then case "$line" in *"/venvs/py${v//./}"*) ;; *) bad+=("$v 没用对应 venv");; esac; fi
done
[ ${#bad[@]} -eq 0 ] && echo PASS || echo "FAIL ${bad[*]}"
[ ${#bad[@]} -eq 0 ] && { rm -rf "$W" "$MARK"; exit 0; } || { echo "保留现场: $W"; exit 1; }
