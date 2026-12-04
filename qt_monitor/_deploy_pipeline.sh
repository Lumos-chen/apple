#!/usr/bin/env bash
# 只推 apple_pipeline 这一个二进制，不碰模型和样本。
#
# 为什么不用 tools/deploy.sh：那个是**全量**部署（模型 + 上百张 .raw），
# 板子在 WiFi 上，为改一行 C++ 重推几个 G 不值当。这里只走一条连接
# （板端每次建连 ~8.8 秒，能省一条是一条）：tar 走 stdin，解包和后续命令
# 在同一条连接里做完。
#
# 用法: bash _deploy_pipeline.sh
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
source "$HERE/../apple_board/tools/board_env.sh"

SRC="$HERE/../apple_board/build-board"
if [ ! -x "$SRC/apple_pipeline" ]; then
    echo "[FAIL] 没有 $SRC/apple_pipeline，先跑 apple_board/tools/build_board.sh" >&2
    exit 1
fi

echo "推 apple_pipeline -> ${BOARD_DESC:-板子}:/opt/apple_board/"
tar -cf - -C "$SRC" apple_pipeline | "${BOARD_SSH[@]}" "
    set -e
    cd /opt/apple_board
    tar -xf -
    chmod +x apple_pipeline
    chown ubuntu:ubuntu apple_pipeline
    ls -la apple_pipeline
    echo '---- 新加的开关认不认 ----'
    ./apple_pipeline --help | grep -A2 'no-overlay'
"
echo "[OK] 推完了"
