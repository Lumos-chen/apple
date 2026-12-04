#!/usr/bin/env bash
# 诊断：**元数据通道为什么被板端断掉**。
#
# 背景：窗口截图那次跑了 9 秒，报"对齐误差 520 ms"，而无人值守那两次
# （18 秒）报 11 ms。第一反应是"启动暂态，跑久了就收敛"——**这个解释是错的**，
# 而且错得很危险，因为它的结论是"不用管"。真实原因是那 9 秒里元数据
# 通道被板端断过一次（日志里有 "The remote host closed the connection"），
# 中间约 1.1 秒一条元数据都没有；落在这段里的视频帧当然配不到近的元数据。
#
# 所以要对齐误差，得先弄清楚这次断开是什么性质的。板端有两种断开路径，
# 日志能分开：
#   a) [WARN] 元数据客户端 ... 静默 N ms，断开   -> 板端**真的** 5 秒没收到我们的字节
#   b) 只有 [INFO] 元数据客户端断开               -> pump_recv 返回了假（读出错），不是超时
# 这两种原因完全不同：a 是我们没发出去（客户端侧的问题），
# b 是板端读坏了（板端侧的问题）。
#
# 用法: bash diag_link.sh [秒数=16]
set -uo pipefail

SECS="${1:-16}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"
BLOG=/tmp/qt_video_test.log

echo "==== 板端起流 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_stream.sh" "$PORT" 10 2>&1 | tail -8

# 记下客户端连上去之前板端日志有多少行，方便只看这次连接产生的部分。
BEFORE=$(bash "$HERE/_push_run.sh" /dev/stdin <<<"wc -l < $BLOG" 2>/dev/null | tr -d '\r ')
echo
echo "板端日志起始行数: ${BEFORE:-?}"

echo
echo "==== 开真窗口跑 ${SECS} 秒（和截图那条路完全一样，只是不截图）===="
"$HERE/build/qt_monitor" --host "$HOST" --port "$PORT" --video "$URL" \
    --selftest "$SECS" 2>&1 |
    grep -vE 'propagateSizeHints|wrong permissions'

echo
echo "==== 板端日志（这次连接期间新增的部分）===="
bash "$HERE/_push_run.sh" /dev/stdin <<<"tail -n +$(( ${BEFORE:-0} + 1 )) $BLOG | grep -E '元数据客户端|静默|publish' | tail -40" 2>&1

echo
echo "==== 板端还在不在 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'for p in apple_pipeline mediamtx gst-launch-1.0; do printf "%-18s" "$p"; pgrep -x "$p" >/dev/null && echo 有 || echo "没有!"; done' 2>&1

echo
echo "==== 收尾 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0' 2>/dev/null || true
