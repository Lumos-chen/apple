#!/usr/bin/env bash
# **人眼**那一步：在 WSLg 里真的开一个窗口，跑几秒，把窗口存成 PNG。
#
# --selftest 能证明"数据走到了 UI 层"，证明不了"框画在苹果上" ——
# 那要看图。这个脚本就是产出那张图的。
#
# 注意**不带 QT_QPA_PLATFORM=offscreen**：要的就是真的 xcb 窗口，
# 走 WSLg 显示到 Windows 桌面上。如果 xcb 平台插件有问题，这里会直接失败
# （而 offscreen 自检照样能过 —— 这正是要单独跑一次的原因）。
set -uo pipefail

SECS="${1:-9}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
OUT="${OUT:-$HERE/build/snapshot.png}"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"

# 起流用哪个脚本：默认夹具（可复现，做回归用）；换成真相机就
#     STARTER=board_start_cam.sh STARTER_ARGS="9000 640x360 30" bash snapshot.sh 9
# 两个都留着的原因见 board_start_cam.sh 顶部 —— 夹具能复现、相机才作数。
STARTER="${STARTER:-board_start_stream.sh}"
STARTER_ARGS="${STARTER_ARGS:-$PORT 10}"

echo "==== 板端起流（$STARTER $STARTER_ARGS）===="
# shellcheck disable=SC2086
bash "$HERE/_push_run.sh" "$HERE/$STARTER" $STARTER_ARGS 2>&1 | tail -6

echo
echo "==== 开真窗口，跑 ${SECS} 秒后截图 ===="
echo "   （WSLg 会把窗口显示到 Windows 桌面上，同时存一张 $OUT）"
# 显式指定 xcb：WSLg 下 Qt 会先试 wayland 插件、找不到再回落到 xcb，
# 回落是成功的，但会打一行 "Could not find the Qt platform plugin \"wayland\""
# 看起来像个错误，容易让人以为窗口没正常起来。我们要的就是 xcb。
export QT_QPA_PLATFORM=xcb
"$HERE/build/qt_monitor" --host "$HOST" --port "$PORT" --video "$URL" \
    --snapshot "$OUT" --snapshot-at "$SECS" 2>&1 |
    grep -vE 'propagateSizeHints|wrong permissions'

echo
# KEEP=1 就不收尾 —— 调相机的时候要连着截好几张，每次都把流杀了再重新等
# 摄像头出图，白等十几秒，而且相机每次重新协商格式都要再赌一次。
if [ "${KEEP:-0}" = "1" ]; then
    echo "==== 板端留着（KEEP=1）===="
else
    echo "==== 板端收尾 ===="
    bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0' 2>/dev/null || true
fi

ls -la "$OUT" 2>&1
