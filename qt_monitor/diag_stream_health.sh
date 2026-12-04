#!/usr/bin/env bash
# **用一个和我无关的解码器**（ffmpeg CLI）连续探测板端的流，看它到底是什么时候坏。
#
# 要回答的问题：客户端那 1/3 的"一帧都解不出来"，到底是
#   a) 流本身坏的 —— 那 ffmpeg 也解不出来，是板端/mediamtx 的问题；
#   b) 我的客户端坏的 —— 那 ffmpeg 能解，问题在我的 RTSP 会话上。
# 这两条路的修法完全不同，所以**不能拿自己的解码器去判**（一开始就是这么
# 混过去的：自己的解码器还没验，拿它量链路，两种原因混在一个 0 里面）。
#
# 第二个要回答的：坏是"只在流开头坏、之后自愈"还是"随机坏"。
# 办法是从流刚起来就连续切 4 秒一段去探，把每一段的结果都打出来。
#
# 用法: bash diag_stream_health.sh [段数=8] [每段秒数=4]
set -uo pipefail

N="${1:-8}"
SECS="${2:-4}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"

echo "==== 板端起流 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_stream.sh" "$PORT" 10 2>&1 | tail -4

echo
echo "==== 连续探测（每段 ${SECS} 秒，共 $N 段，用的是 ffmpeg CLI）===="
for i in $(seq 1 "$N"); do
    t0=$(date +%s)
    out=$(timeout $((SECS + 15)) ffmpeg -hide_banner -rtsp_transport tcp \
              -i "$URL" -t "$SECS" -f null - 2>&1)
    # frame= 那一行是解出来的帧数；"error while decoding" 是坏包；
    # "Could not find codec parameters" 是连流参数都没探出来（更严重，
    # 说明开头的 GOP 就不可用）。
    fr=$(echo "$out" | grep -oE 'frame=[ ]*[0-9]+' | tail -1 | tr -dc 0-9)
    mb=$(echo "$out" | grep -c 'error while decoding')
    params=$(echo "$out" | grep -c 'Could not find codec parameters')
    other=$(echo "$out" | grep -E 'error|Error|Invalid|failed' |
                grep -vE 'error while decoding' | head -2 | tr '\n' ' ')
    printf '第 %d 段（流龄约 %2d s）: 解出 %-4s 帧  坏宏块行 %-3s  探不到参数 %-2s  %s\n' \
        "$i" "$(( $(date +%s) - t0 + (i - 1) * SECS ))" "${fr:-?}" "$mb" "$params" "$other"
done

echo
echo "==== 板端 gst 日志（编码/推流这侧有没有报错）===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'tail -15 /tmp/gst.log 2>/dev/null; echo "---- mediamtx ----"; grep -iE "err|warn|disc|close" /tmp/mediamtx.log 2>/dev/null | tail -10' 2>&1

echo
echo "==== 收尾 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0' 2>/dev/null || true
