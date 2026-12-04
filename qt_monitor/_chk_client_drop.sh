# 抓"客户端连上去之后视频掉一次"的现场。
#
# 前面对照组已经做完了：
#   - 板子单独跑 50 秒：0 丢帧、三个进程都在
#   - 板子刚起流就**立刻**用 ffmpeg 读 15 秒：一次读到底，没断
# 所以这次把**客户端**接上去，然后把两边的日志摆在一起对时间。
# 板端是 UTC（05:5x），PC 是 +8（13:5x），对的时候记着减 8 小时。
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SECS="${1:-12}"

echo "==== 1) 起板端 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_stream.sh" 9000 10 2>&1 | tail -2

echo
echo "==== 2) 客户端（带视频，跑 $SECS 秒）===="
QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
    --host 172.20.10.2 --port 9000 --video rtsp://172.20.10.2:8554/live \
    --selftest "$SECS" 2>&1 |
    grep -E '视频|解出帧数|重连|配上元数据|解码帧率'

echo
echo "==== 3) 板端此刻 ===="
bash "$HERE/_push_run.sh" "$HERE/_chk.sh" 2>&1 | tail -30

echo
echo "==== 4) 收尾 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0' 2>/dev/null || true
