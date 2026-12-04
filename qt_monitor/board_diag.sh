#!/usr/bin/env bash
# **在板子上跑**：按 board_start_stream.sh 的同一套方式起流，然后把
# mediamtx 自己的日志倒出来。上一轮的现象是 mediamtx 没起来（8554 没监听），
# 但它**单独跑是好的** —— 所以要看它在 rtsp.sh 里是怎么死的，不要猜。
set -uo pipefail

PORT="${1:-9000}"
pkill -x apple_pipeline 2>/dev/null
pkill -x mediamtx 2>/dev/null
pkill -x gst-launch-1.0 2>/dev/null
for _ in $(seq 1 80); do
    ss -ltn | grep -qE ":(8554|$PORT)" || break
    sleep 0.25
done
rm -f /tmp/apple_board.fifo /tmp/mediamtx.log /tmp/gst.log
cd /opt/apple_board || exit 1

: > /opt/apple_board/data/lb_manifest.txt
for f in /opt/apple_board/data/lb/*.raw; do
    b="$(basename "$f" .raw)"
    printf '%s\t640\t640\n' "$b" >> /opt/apple_board/data/lb_manifest.txt
done

setsid nohup /opt/apple_board/rtsp.sh run 640 640 \
    /opt/apple_board/best_headcut_int8.rknn \
    --source file --source-dir /opt/apple_board/data/lb \
    --manifest /opt/apple_board/data/lb_manifest.txt --fps 10 \
    --max-frames 1000000 --meta-port "$PORT" --report-ms 5000 \
    >/tmp/qt_video_test.log 2>&1 </dev/null &

sleep 10
echo "==== 进程 ===="
for p in apple_pipeline mediamtx gst-launch-1.0; do
    printf '%-18s' "$p"
    pgrep -x "$p" >/dev/null && echo 有 || echo '没有!'
done
echo "==== 端口 ===="
ss -ltn | grep -E ':(8554|9000)' || echo '都没监听'

echo
echo "==== /tmp/mediamtx.log ===="
cat /tmp/mediamtx.log 2>&1 | head -20
echo
echo "==== /tmp/gst.log ===="
cat /tmp/gst.log 2>&1 | head -20
echo
echo "==== /tmp/mediamtx.pid / gst.pid ===="
cat /tmp/mediamtx.pid /tmp/gst.pid 2>&1
echo
echo "==== qt_video_test.log 头 25 行 ===="
head -25 /tmp/qt_video_test.log
