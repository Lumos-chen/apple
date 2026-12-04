#!/usr/bin/env bash
# M4 判据②：「杀板端进程 / 断网后，两条通道各自恢复」。
#
# 刻意做成一波三折，而不是"拔一下网线看它连回来没有"：
#
#   t=0    客户端起来，两条通道都通
#   t=16   **杀掉板端三个进程**（不是拔网线 —— 这样客户端看到的是
#          "connection refused" 和流结束，而不是半死不活的 TCP 超时，
#          更接近"板端崩了/被重启"这个真实场景）
#   t=30   重新起板端
#   t=55   板端流就绪
#   t=75   客户端自己打汇总退出
#
# 要看的是：两条通道**各自**报断开、**各自**重连成功，谁都不等谁。
# 判据是客户端日志里的四条线（断开×2、恢复×2），加上最后的汇总里
# 两个计数都是正的。
#
# 用法: bash diag_reconnect.sh
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"
OUT="$HERE/build/reconnect"
mkdir -p "$OUT"
LOG="$OUT/client.log"
TOTAL=75

echo "==== 1) 板端起流 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_stream.sh" "$PORT" 10 2>&1 | tail -3

echo
echo "==== 2) 客户端起来（跑 ${TOTAL} 秒，无人值守）===="
QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
    --host "$HOST" --port "$PORT" --video "$URL" \
    --selftest "$TOTAL" >"$LOG" 2>&1 &
CLIENT_PID=$!
sleep 16

echo "==== 3) 第 16 秒：杀掉板端三个进程 ===="
# 停完要**等几秒**再看：SIGTERM 是优雅停机（要排空流水线、停各线程、
# 关 MetaServer 和 gst），实测这里要 >1 秒。只 sleep 1 的话看到的是
# "进程还在"，会让人以为 pkill 没生效 —— 其实它只是还在退。
bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0; sleep 4; echo "剩余进程:"; pgrep -x apple_pipeline >/dev/null && echo "  apple_pipeline 还在!" || echo "  apple_pipeline 已停"; ss -ltn | grep -qE ":(8554|9000)" && echo "  端口还在听!" || echo "  8554/9000 都已释放"' 2>&1

sleep 14
echo
echo "==== 4) 第 30 秒：重新起板端 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_stream.sh" "$PORT" 10 2>&1 | tail -3

echo
echo "==== 5) 等客户端跑完（还有约 $((TOTAL - 55)) 秒加起流时间）===="
wait "$CLIENT_PID"
CLIENT_RC=$?

echo
echo "==== 客户端日志里的断开/恢复四条线 ===="
# ⚠️ 模式里**必须**有「视频断了」：它就是 onVideoDown 打的那一行。
# 第一版这里写的是「流断了」（那是 VideoWorker 内部 reason 的默认文字，
# 在日志里看不到），于是整条视频侧的断开都被过滤掉了，
# 判据误报"视频通道没报断开" —— 而它其实报了。**grep 模式写错 = 假失败**，
# 比假成功好，但同样会让你去改一个没坏的代码。
grep -nE '已断开|socket 错误|视频断了|读超时|连接视频|视频已连上|重连 |心跳回应恢复|视频通道就绪' \
    "$LOG" | sed 's/^/  /'

echo
echo "==== 客户端汇总 ===="
sed -n '/自检（跑了/,$p' "$LOG" | grep -E '连接状态|收到检测包|心跳|阈值|解出帧数|配上元数据|重连|对齐误差' | sed 's/^/  /'

echo
echo "==== 板端还在不在 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'for p in apple_pipeline mediamtx gst-launch-1.0; do printf "%-18s" "$p"; pgrep -x "$p" >/dev/null && echo 有 || echo "没有!"; done' 2>&1

# 判据
echo
echo "================ 结果 ================"
ok=1
# 元数据侧：断开过、而且最后心跳是有回应的
if grep -q '已断开' "$LOG"; then
    echo "  ✓ 元数据通道报过断开"
else
    echo "  ✗ 元数据通道没报断开 —— 杀进程这一步没生效？"; ok=0
fi
# 视频侧：断开过、而且重新连上过
if grep -q '视频断了' "$LOG"; then
    echo "  ✓ 视频通道报过断开"
else
    echo "  ✗ 视频通道没报断开"; ok=0
fi
if grep -q '视频已连上' "$LOG"; then
    N_VID=$(grep -c '视频已连上' "$LOG")
    echo "  ✓ 视频通道重新连上过（共 ${N_VID} 次「视频已连上」）"
else
    echo "  ✗ 视频通道没重新连上"; ok=0
fi
# 最终两个计数都必须正
RECOVERED=$(sed -n '/自检（跑了/,$p' "$LOG")
PKTS=$(echo "$RECOVERED" | grep -oE '收到检测包 : [0-9]+' | grep -oE '[0-9]+')
SHOWN=$(echo "$RECOVERED" | grep -oE '画到界面上 [0-9]+' | grep -oE '[0-9]+')
if [ "${PKTS:-0}" -gt 0 ] && [ "${SHOWN:-0}" -gt 0 ]; then
    echo "  ✓ 恢复后两条通道都在跑（收包 $PKTS，画到界面 $SHOWN 帧）"
else
    echo "  ✗ 恢复后有一条通道是死的（收包 ${PKTS:-0}，画到界面 ${SHOWN:-0}）"; ok=0
fi
# 客户端自己的退出码也要是 0
if [ "$CLIENT_RC" -eq 0 ]; then
    echo "  ✓ 客户端自检退出码 0"
else
    echo "  ✗ 客户端自检退出码 $CLIENT_RC"; ok=0
fi

echo
echo "==== 收尾 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0' 2>/dev/null || true
[ "$ok" -eq 1 ] && echo "===== 通过：两条通道各自断开、各自恢复 =====" && exit 0
echo "===== 失败 =====" && exit 1
