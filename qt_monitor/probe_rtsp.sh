#!/usr/bin/env bash
# 从 PC 侧量一下 RTSP 流：能不能连上、什么编码、多少帧、多少码率。
#
# 这是 M3 的前置判据（计划里的验证表：CAM 降到 640 后要 ≥20 fps）。
# 用 ffmpeg 而不是自己写代码 —— 自己写的解码器还没验，
# 拿它去量链路会把"我的解码器有问题"和"链路有问题"混在一起。
set -uo pipefail

URL="${1:-rtsp://172.20.10.2:8554/live}"
SECS="${2:-10}"

echo "==== ffprobe（流信息）===="
ffprobe -v error -rtsp_transport tcp -select_streams v:0 \
    -show_entries stream=codec_name,width,height,r_frame_rate,bit_rate \
    -show_entries format=format_name -of default=noprint_wrappers=1 "$URL" 2>&1 | head -20

echo
echo "==== ffmpeg 收 ${SECS} 秒（实测帧数和码率）===="
ffmpeg -hide_banner -rtsp_transport tcp -i "$URL" -t "$SECS" -f null - 2>&1 \
    | grep -E 'Stream #|frame=|Lsize|video:' | tail -6

echo
echo "==== 换算：流码率 vs 链路能力（PC 侧原始 TCP 实测约 1.95 Mbps）===="
ffmpeg -hide_banner -rtsp_transport tcp -i "$URL" -t "$SECS" -f null - 2>&1 \
    | tail -2 | sed 's/^/  /'
