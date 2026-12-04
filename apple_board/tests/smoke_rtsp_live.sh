#!/usr/bin/env bash
# 真拉一路 RTSP 流，数帧 + 验媒体时钟。
#
# **默认 SKIP**（退出码 2）：这个测试需要一个正在推流的服务端，
# 不是自包含的。没有流的时候报失败，只会让人以为代码坏了。
#
# 怎么真跑（板端已经 `rtsp.sh run` 起来之后）：
#     APPLE_RTSP_PROBE_URL=rtsp://172.20.10.2:8554/live \
#         ctest -R rtsp_live --output-on-failure
# 或直接跑：
#     python3 tools/rtsp_probe.py rtsp://172.20.10.2:8554/live 12
#
# 它验三件事：
#   1) 连得上、有 RTP 包（服务端在推东西）
#   2) 有 SPS/PPS（码流内或 SDP 带外都算）和 IDR 片 —— 是**能解码的视频**，
#      不是一堆空包
#   3) **媒体时钟和真实时钟一致**（比值在 0.75~1.33 之间）
#      这条是回归护栏：gst 命令里那个 filesrc do-timestamp=true 一旦被删掉，
#      时间戳就会按 caps 的 framerate=30 生成，而流水线实际只有 ~13fps，
#      于是播放器 2.4 倍快放 —— 画面看着"有流"，只是速度不对，
#      用肉眼盯 VLC 很难发现。实测抓到过一次（5.17 秒 vs 12.01 秒）。
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
ROOT="$(dirname "$HERE")"
PROBE="$ROOT/tools/rtsp_probe.py"

URL="${APPLE_RTSP_PROBE_URL:-}"
SECS="${APPLE_RTSP_PROBE_SECS:-12}"

if [ -z "$URL" ]; then
    echo "[SKIP] 没给 APPLE_RTSP_PROBE_URL —— 这个测试要一路真在推的流。"
    echo "       板端起好 rtsp.sh 之后这样跑："
    echo "         APPLE_RTSP_PROBE_URL=rtsp://<板子IP>:8554/live ctest -R rtsp_live -V"
    exit 2
fi

if [ ! -f "$PROBE" ]; then
    echo "[FAIL] 找不到 $PROBE" >&2
    exit 1
fi

# 用 python3；没有就 SKIP 而不是失败（缺解释器不是被测代码的问题）
if ! command -v python3 >/dev/null 2>&1; then
    echo "[SKIP] 没有 python3"
    exit 2
fi

python3 "$PROBE" "$URL" "$SECS"
rc=$?
if [ "$rc" = 0 ]; then
    echo "[PASS] rtsp_live"
else
    echo "[FAIL] rtsp_live（probe 退出码 $rc）"
fi
exit "$rc"
