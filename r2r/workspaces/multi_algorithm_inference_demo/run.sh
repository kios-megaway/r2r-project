#!/usr/bin/env bash
# Starts an independent workspace without reading the project restoration status of the user's main daemon.
set -euo pipefail
HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
R2R_ROOT="$(cd -- "$HERE/../.." && pwd)"
DAEMON="$R2R_ROOT/build/bin/r2r_daemon"
WORKER="$R2R_ROOT/build/bin/r2r_worker"
if [[ ! -x "$DAEMON" || ! -x "$WORKER" ]]; then
  echo '请先构建 R2R：需要 build/bin/r2r_daemon 和 build/bin/r2r_worker' >&2
  exit 1
fi
mkdir -p "$HERE/.runtime/config" "$HERE/.runtime/state" "$HERE/.runtime/sessions"
export XDG_CONFIG_HOME="$HERE/.runtime/config"
export XDG_STATE_HOME="$HERE/.runtime/state"
export R2R_STATE_FILE="$HERE/.runtime/state/current_project.json"
export R2R_OPERATION_AUDIT_DIR="$HERE/.runtime/audit"
# Locally constructed Python bound by Worker may differ from the system python3; priority is given to respecting user coverage.
if [[ -n "${R2R_WORKSPACE_PYTHON_HOME:-}" ]]; then
  export PYTHONHOME="$R2R_WORKSPACE_PYTHON_HOME"
elif [[ -z "${PYTHONHOME:-}" ]]; then
  linked_lib="$(ldd "$WORKER" | awk '$1 ~ /^libpython3/ && $2 == "=>" {print $3; exit}')"
  library_name="${linked_lib##*/}"
  if [[ "$library_name" =~ ^libpython([0-9]+\.[0-9]+) ]]; then
    version="${BASH_REMATCH[1]}"
    prefix="$(dirname "$(dirname "$linked_lib")")"
    if [[ -f "$prefix/lib/python$version/os.py" ]]; then
      export PYTHONHOME="$prefix"
    fi
  fi
fi
printf '工程: %s\nWS: ws://127.0.0.1:31929\nUnix socket: /tmp/r2r_multi_algorithm_workspace.sock\n' "$HERE"
if [[ -n "${PYTHONHOME:-}" ]]; then printf 'Worker PYTHONHOME: %s\n' "$PYTHONHOME"; fi
printf '日志/状态: %s/.runtime/\n退出: Ctrl+C\n' "$HERE"
exec "$DAEMON" "$HERE/config/node.yaml"
