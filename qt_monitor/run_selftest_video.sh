#!/usr/bin/env bash
# M3 的端到端自检：板端起 RTSP 流 + 元数据通道 -> Qt 客户端两路同时收 ->
# 验"画面解出来了、而且和元数据对上了"。
#
# 和 run_selftest.sh 的区别：那个只验 TCP 元数据（M2），这个把视频也拉起来。
# **故意分成两个脚本**：计划里写了 M2 和 M3 不要同时动 —— 出问题时要能
# 一口咬定是哪条通道的错。
#
# 用法: bash run_selftest_video.sh [秒数]
set -uo pipefail

SECS="${1:-16}"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOARD_DIR="$(cd "$HERE/../apple_board" && pwd)"

# 板端那半放在 board_start_stream.sh 里，用 stdin 推过去跑。
# **不在 ssh 参数里拼命令**：那要过三层引号，错一个引号就整段静默不执行，
# 而外层照样往下走 —— 表现成"客户端连上了但一帧没解出来"，很容易误诊成
# 解码器的问题。踩过。
echo "===== 1) 板端起 RTSP + 元数据通道 ====="
bash -c "source '$BOARD_DIR/tools/board_env.sh'
\"\${BOARD_SSH[@]}\" bash -s -- $PORT 10 < '$HERE/board_start_stream.sh'" 2>&1 | tail -12

echo
echo "===== 2) 先确认 PC 能拉到流（用 ffmpeg，不是我们自己的解码器）====="
# 拿一个**独立**的工具先量一遍。自己写的解码器还没验，用它去量链路会把
# "我的解码器有问题"和"链路有问题"混在一起。
ffprobe -v error -rtsp_transport tcp -select_streams v:0 \
    -show_entries stream=codec_name,width,height,r_frame_rate \
    -of default=noprint_wrappers=1 "$URL" 2>&1 | sed 's/^/  /' | head -6

echo
echo "===== 3) Qt 客户端自检（offscreen，跑 $SECS 秒，带视频）====="
QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
    --host "$HOST" --port "$PORT" --video "$URL" --selftest "$SECS" 2>&1 |
    grep -vE 'propagateSizeHints|wrong permissions'
RC=${PIPESTATUS[0]}

echo
echo "===== 4) 板端收尾 ====="
bash -c "source '$BOARD_DIR/tools/board_env.sh'
\"\${BOARD_SSH[@]}\" 'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0'"

echo
if [ "$RC" = 0 ]; then
    echo "===== 通过（客户端退出码 0）====="
else
    echo "===== 失败（客户端退出码 $RC）====="
fi
exit "$RC"
