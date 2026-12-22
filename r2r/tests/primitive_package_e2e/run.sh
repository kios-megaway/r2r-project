#!/usr/bin/env bash
# Original package mode E2E: Walk the full process of the developer, based on the tag file written in the primitive in Worker.
#   1. new primitive --package generates official R2R.Test.Pkg and third party R2R.Test.Pkg__acme packages
#   2., both packages have internal modules with the same name helper.py (different from TAG) and assets/msg.txt to verify that the import is non-strength,
#      asset_path locates the respective package directory (cwd not the package directory for Worker)
#   3. pack: assets list missing files to reject; .tar.gz + .sha256 is normally packaged
#   4. install to project source directory; duplicate installation without --force to reject, overwrite, with --force
#   5., get up. daemon, run one task at a time.
#   R2R_E2E_PKG=<'s release root >: daemon and CLI uses insider products.
set -u
H=$(cd "$(dirname "$0")" && pwd); R=$(cd "$H/../.." && pwd)
PKG=${R2R_E2E_PKG:-}; SOCK=/tmp/r2r_pkg_e2e.sock; PORT=7496; MARK=/tmp/r2r_pkg_e2e.log
W=$(mktemp -d /tmp/r2r-pkg-e2e-XXXXXX); cp -r "$H/project" "$W/"; mkdir -p "$W/home" "$W/src" "$W/dist" "$W/project/primitives/python"
ss -ltn 2>/dev/null | grep -q ":$PORT " && { echo "端口 $PORT 已被占用"; exit 2; }
rm -f "$MARK" "$SOCK"
if [ -n "$PKG" ]; then CLI=("$PKG/r2r")
else CLI=(env LD_LIBRARY_PATH="$R/build/lib" "$R/build/bin/r2r_cli"); fi
cli() { "${CLI[@]}" "$@" 2>&1; }
bad=()

# ---1+2. Generate two packages to fill in internal modules and resources ---
mkpkg() {  # mkpkg <id> <author> <tag>
  local mod=${1//./_} dir="$W/src/${1//./_}"
  cli new primitive "$1" --package --author "$2" --dir "$W/src" > /dev/null || { bad+=("new $1"); return; }
  echo "TAG = \"$3\"" > "$dir/helper.py"
  echo "asset-$3" > "$dir/assets/msg.txt"
  sed -i 's/^assets: \[\]/assets: ["assets\/msg.txt"]/' "$dir/r2r_package.yaml"
  cat > "$dir/primitive.py" <<PY
import os
import r2r
from r2r import R2RPrimitiveBase
from .helper import TAG

@r2r.primitive(name="$1", cost=0.05, version="0.1.0", author="$2", spec={
    "summary": "包模式 E2E", "args": [], "inputs": [], "outputs": [], "waits": [], "emits": []})
class $mod(R2RPrimitiveBase):
    def execute(self):
        asset = self.asset_path("assets", "msg.txt").read_text().strip()
        cwd_is_pkg = os.path.realpath(os.getcwd()) == os.path.realpath(str(self.package_dir))
        with open("$MARK", "a") as f:
            f.write("%s:%s:%s\n" % (TAG, asset, "cwd" if cwd_is_pkg else "nocwd"))
        return self.create_result(True, TAG)

UserPrimitive = $mod
PY
}
mkpkg R2R.Test.Pkg "R2R Team" official
mkpkg R2R.Test.Pkg__acme acme acme

# --- 3. pack ---
mv "$W/src/R2R_Test_Pkg__acme/assets/msg.txt" "$W/msg.bak"
cli pack "$W/src/R2R_Test_Pkg__acme" --out "$W/dist/missing.tar.gz" > "$W/pack_missing.log" && bad+=("缺资源的包应拒绝打包")
mv "$W/msg.bak" "$W/src/R2R_Test_Pkg__acme/assets/msg.txt"
for m in R2R_Test_Pkg R2R_Test_Pkg__acme; do
  cli pack "$W/src/$m" --out "$W/dist/$m.tar.gz" > /dev/null || bad+=("pack $m")
  [ -s "$W/dist/$m.tar.gz.sha256" ] || [ -s "$W/dist/$m.sha256" ] || ls "$W/dist" | grep -q "$m.*sha256" || bad+=("$m 无 sha256")
done

# --- 4. install ---
P="$W/project/primitives/python"
for m in R2R_Test_Pkg R2R_Test_Pkg__acme; do
  cli install "$W/dist/$m.tar.gz" --dir "$P" > /dev/null || bad+=("install $m")
done
cli install "$W/dist/R2R_Test_Pkg__acme.tar.gz" --dir "$P" > /dev/null && bad+=("重复安装应拒绝")
cli install "$W/dist/R2R_Test_Pkg__acme.tar.gz" --dir "$P" --force > /dev/null || bad+=("--force 覆盖")
[ -f "$P/R2R_Test_Pkg__acme/assets/msg.txt" ] && [ -f "$P/R2R_Test_Pkg/helper.py" ] || bad+=("安装后文件不全")

# --- 5. up daemon Run ---
envs=(HOME=$HOME PATH=/usr/bin:/bin LANG=C.UTF-8 R2R_STATE_FILE=$W/home/s.json XDG_CONFIG_HOME=$W/home XDG_STATE_HOME=$W/home)
if [ -n "$PKG" ]; then
  env -i "${envs[@]}" timeout 90 "$PKG/run.sh" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
else
  ph=$(python3 -c 'import sys;print(sys.base_prefix)'); [ -d /usr/local/lib/python3.10/encodings ] && ph=/usr/local
  env -i "${envs[@]}" LD_LIBRARY_PATH="$R/build/lib" PYTHONHOME="$ph" \
    timeout 90 "$R/build/bin/r2r_daemon" "$W/project/config/node.yaml" > "$W/daemon.log" 2>&1 &
fi
TPID=$!
for i in $(seq 60); do [ -S "$SOCK" ] && break; sleep 0.5; done
DAEMON=$(pgrep -P "$TPID" -x r2r_daemon)
[ -n "$DAEMON" ] || { echo "daemon 未起来"; tail -20 "$W/daemon.log"; echo "保留现场: $W"; exit 1; }
sleep 2
for t in t_official t_acme; do cli --socket "$SOCK" run $t > /dev/null; sleep 2; done
GOT=$(tr '\n' ' ' < "$MARK" 2>/dev/null)
kill "$TPID" 2>/dev/null; for i in $(seq 100); do kill -0 "$DAEMON" 2>/dev/null || break; sleep 0.1; done
kill -9 "$DAEMON" 2>/dev/null; pkill -9 -P "$DAEMON" -x r2r_worker 2>/dev/null

echo "标记: [$GOT]"
[ "$GOT" = "official:asset-official:nocwd acme:asset-acme:nocwd " ] || bad+=("执行结果不对")
[ ${#bad[@]} -eq 0 ] && echo PASS || echo "FAIL ${bad[*]}"
[ ${#bad[@]} -eq 0 ] && { rm -rf "$W" "$MARK"; exit 0; } || { echo "保留现场: $W"; exit 1; }
