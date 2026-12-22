#!/usr/bin/env bash
# Local presentation portal called outside the project; not part of the primitive package or distributed with the primitive package.
set -euo pipefail
HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
TOKEN_FILE="$HERE/.runtime/config/r2r/token__tmp_r2r_multi_algorithm_workspace_sock"
if [[ ! -r "$TOKEN_FILE" ]]; then
  echo "未找到 daemon 本地 token：$TOKEN_FILE（请先在另一终端执行 ./run.sh）" >&2
  exit 1
fi
export R2R_DAEMON_TOKEN="$(<"$TOKEN_FILE")"
exec "${R2R_DEMO_PYTHON_BIN:-python3}" "$HERE/tools/demo_client.py" --websocket ws://127.0.0.1:31929 "$@"
