#!/usr/bin/env bash
set -euo pipefail

HERE="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)"
CONFIG="$HERE/config/r2r_config.yaml"
if [ "$#" -gt 0 ] && [[ "$1" != --* ]]; then
    CONFIG="$1"
    shift
fi

[ -f "$CONFIG" ] || { echo "配置文件不存在: $CONFIG" >&2; exit 1; }
exec "$HERE/bin/r2r_daemon" "$CONFIG" "$@"
