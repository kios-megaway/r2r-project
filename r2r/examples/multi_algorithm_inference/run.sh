#!/usr/bin/env bash
# Keep demo project state/audit away from the user's default daemon.
set -euo pipefail
HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(cd -- "$HERE/../.." && pwd)"
mkdir -p "$HERE/logs/state" "$HERE/logs/config" "$HERE/logs/audit"
export R2R_STATE_FILE="$HERE/logs/state/current.json"
export XDG_STATE_HOME="$HERE/logs/state"
export XDG_CONFIG_HOME="$HERE/logs/config"
export R2R_OPERATION_AUDIT_DIR="$HERE/logs/audit"
if [[ -n "${R2R_INFERENCE_PYTHON_HOME:-}" ]]; then
    export PYTHONHOME="$R2R_INFERENCE_PYTHON_HOME"
fi
if [[ ! -x "$ROOT/build/bin/r2r_daemon" ]]; then
    echo "Build R2R first: $ROOT/build/bin/r2r_daemon is missing" >&2
    exit 1
fi
exec "$ROOT/build/bin/r2r_daemon" "$HERE/config/node.yaml"
