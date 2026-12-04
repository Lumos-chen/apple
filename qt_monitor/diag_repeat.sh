#!/usr/bin/env bash
# 把 diag_link.sh 连跑 N 次，专门抓那个**偶发**的元数据断开。
#
# 只跑一次抓到的是"好"的那次（心跳 7 发 7 回、0 重连）——这类偶发问题
# 一次通过说明不了任何事，得连着跑、并且每次都把板端那两行日志留下来：
#   [WARN] 静默 N ms，断开  -> 板端真的 5 秒没收到我们的字节
#   只有 [INFO] 断开        -> 板端的读路径出错退出，不是超时
# 这两种的修法完全不同，先分清再动手。
#
# 用法: bash diag_repeat.sh [次数=5] [每次秒数=12]
set -uo pipefail
N="${1:-5}"
SECS="${2:-12}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

for i in $(seq 1 "$N"); do
    echo "############ 第 $i / $N 次 ############"
    bash "$HERE/diag_link.sh" "$SECS" 2>&1 |
        grep -E '心跳|重连 [0-9]+ 次|对齐误差|最大|元数据客户端|静默|通过|失败|^  解出帧数'
    echo
done
