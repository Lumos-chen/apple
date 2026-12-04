#!/usr/bin/env bash
# 把某个脚本推到板子上、用 stdin 跑（不拼引号）。
#   bash _push_run.sh <本地脚本> [参数...]
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$HERE/../apple_board/tools/board_env.sh"
SCRIPT="$1"; shift
"${BOARD_SSH[@]}" bash -s -- "$@" < "$SCRIPT"
