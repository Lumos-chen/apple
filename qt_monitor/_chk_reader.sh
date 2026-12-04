# 用 ffmpeg（独立工具）读 15 秒，看它会不会**中途**断。
# 为什么要和客户端分开测：客户端日志里"读流结束"到底是板端断的还是客户端自己断的，
# 得先让一个第三方工具去读一遍才能分清责任。
set -uo pipefail
URL="${1:-rtsp://172.20.10.2:8554/live}"
SECS="${2:-15}"
echo "开始 $(date +%T)，读 $SECS 秒"
/usr/bin/time -f '实际耗时 %e 秒' \
    ffmpeg -hide_banner -v info -rtsp_transport tcp -i "$URL" -t "$SECS" \
    -f null - 2>&1 |
    grep -viE 'non monotonically|^ *Input #|^ *Duration|^ *Stream #|^ *Metadata|^ *Output #|^ *Stream mapping|^Press ' |
    tail -20
echo "结束 $(date +%T)"
