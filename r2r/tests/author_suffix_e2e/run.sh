#!/usr/bin/env bash
# Author suffix E2E: Official R2R.Test.Echo, single document R2R.Test.Echo__acme, package catalogue R2R.Test.Echo__pkg
# It also exists, running once; the verdict is the tag in which the primitive is written into the tag file, and the id in the list primitives.
#   R2R_E2E_PKG=<'s release root >: daemon and CLI uses insider products.
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../.." && pwd)
PKG=${R2R_E2E_PKG:-}; SOCK=/tmp/r2r_author_e2e.sock; PORT=7497; MARK=/tmp/r2r_author_e2e.log
W=$(mktemp -d /tmp/r2r-author-e2e-XXXXXX); cp -r "$H/project" "$W/"; mkdir -p "$W/home"
ss -ltn 2>/dev/null | grep -q ":$PORT " && { echo "端口 $PORT 已被占用"; exit 2; }
rm -f "$MARK" "$SOCK"
envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home)
if [ -n "$PKG" ]; then
  env -i "${envs[@]}" timeout 90 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
  CLI=("$PKG/r2r")
else
  ph=$(python3 -c 'import sys;print(sys.base_prefix)'); [ -d /usr/local/lib/python3.10/encodings ] && ph=/usr/local
  env -i "${envs[@]}" LD_LIBRARY_PATH="$R/build/lib" PYTHONHOME="$ph" \
    timeout 90 "$R/build/bin/r2r_daemon" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
  CLI=(env LD_LIBRARY_PATH="$R/build/lib" "$R/build/bin/r2r_cli")
fi
TPID=$!
for i in $(seq 60); do [ -S "$SOCK" ] && break; sleep 0.5; done
DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
[ -n "$DAEMON" ] || { echo "daemon 未起来"; tail -20 "$W/daemon.log"; exit 1; }
cli() { "${CLI[@]}" --socket "$SOCK" "$@" 2>&1; }
sleep 2
LIST=$(cli list primitives)
for t in t_official t_acme t_pkg; do cli run $t > /dev/null; sleep 2; done
GOT=$(tr '\n' ' ' < "$MARK" 2>/dev/null)
kill "$TPID" 2>/dev/null; for i in $(seq 100); do kill -0 "$DAEMON" 2>/dev/null || break; sleep 0.1; done
kill -9 "$DAEMON" 2>/dev/null; pkill -9 -P "$DAEMON" -x r2r_worker 2>/dev/null
echo "标记: [$GOT]"
bad=()
[ "$GOT" = "official acme pkg " ] || bad+=("执行的实现不对")
for id in 'R2R.Test.Echo ' R2R.Test.Echo__acme R2R.Test.Echo__pkg; do
  echo "$LIST" | grep -q -- "$id" || bad+=("list 缺 $id")
done
echo "$LIST" | grep -q 'Echo\.\.' && bad+=("出现 ..作者 形式的 id")
grep -q "同名原语" "$W/daemon.log" && bad+=("误报同名冲突")
[ ${#bad[@]} -eq 0 ] && echo PASS || { echo "FAIL ${bad[*]}"; echo "$LIST" | grep -i echo; }
[ ${#bad[@]} -eq 0 ] && { rm -rf "$W" "$MARK"; exit 0; } || { echo "保留现场: $W"; exit 1; }
