#!/usr/bin/env bash
# 端到端自检：板端起元数据通道 -> Qt 客户端连上去 -> 验数据真的走到 UI 层。
#
# 这是 M2 的判据。**不打开窗口**（QT_QPA_PLATFORM=offscreen），所以在没有人
# 盯屏幕的地方也能跑；它验的是"连上、收到、解析对、累计统计动了"这些数字，
# 不能替代肉眼看窗口，但能证明窗口里那些控件拿到的数据是真的。
#
# 用法: bash run_selftest.sh [秒数]
set -uo pipefail

SECS="${1:-12}"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BOARD_DIR="$(cd "$HERE/../apple_board" && pwd)"

echo "===== 1) 板端起元数据通道（file 源，摄像头没插也能验整条数据路）====="
# setsid 是必须的：ssh 会话结束时 sshd 会给会话进程组发 SIGTERM，
# nohup 挡不住（nohup 只忽略 SIGHUP）。见 apple_board/README §7。
# 先等端口真的释放 —— SIGTERM 是优雅停机，要排空流水线，>0.5 秒。
bash -c "source '$BOARD_DIR/tools/board_env.sh'
\"\${BOARD_SSH[@]}\" \"pkill -x apple_pipeline 2>/dev/null
for i in \\\$(seq 1 60); do ss -ltn | grep -q ':$PORT' || break; sleep 0.25; done
cd /opt/apple_board
setsid nohup ./apple_pipeline --model /opt/apple_board/best_headcut_int8.rknn \\
  --source file --source-dir /opt/apple_board/data/orig --fps 30 --sink null \\
  --meta-port $PORT --max-frames 3000 --report-ms 5000 >/tmp/qt_selftest.log 2>&1 </dev/null &
sleep 3
echo -n '  进程: '; pgrep -x apple_pipeline || echo '没起来!'
echo -n '  监听 9000: '; ss -ltn | grep -c ':$PORT'
grep 'tcp://' /tmp/qt_selftest.log | head -1\""

echo
echo "===== 2) Qt 客户端自检（offscreen，跑 $SECS 秒）====="
QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
    --host "$HOST" --port "$PORT" --selftest "$SECS"
RC=$?

echo
echo "===== 3) 板端收尾 ====="
bash -c "source '$BOARD_DIR/tools/board_env.sh'
\"\${BOARD_SSH[@]}\" \"grep -E '客户端接入|接入过 1' /tmp/qt_selftest.log | head -2; pkill -x apple_pipeline\""

echo
if [ "$RC" = 0 ]; then
    echo "===== 通过（客户端退出码 0）====="
else
    echo "===== 失败（客户端退出码 $RC）====="
fi
exit "$RC"
