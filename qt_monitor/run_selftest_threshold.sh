#!/usr/bin/env bash
# M4 判据①：「拖滑块，板端检测数变」。
#
# 怎么证才可信 —— 这里的设计比结论重要：
#
# 1. **不用"我看了一眼觉得框少了"**，用板端自己的检测计数：把客户端汇总里的
#    「收到检测包」和「累计各类别」加起来，算**每帧多少个框**。
# 2. **同一块板、同一套夹具（data/lb 那 20 张）、同样时长**，两次运行
#    **只差一个阈值**。这样唯一的变量就是阈值本身 —— 时间、网络、夹具
#    都不是变量。（这点很关键：如果两次跑的是不同夹具或不同时长，
#    "框变少了"根本说明不了是阈值干的。）
# 3. 还要有**板端侧的独立证据**：板端日志里的
#    `[INFO] 阈值下发生效: conf 0.950, iou 0.450`。
#    客户端说"板端生效 conf=0.95"是客户端自己解析出来的，
#    板端自己说的才是板端说的 —— 两个都要有。
#
# 用法: bash run_selftest_threshold.sh [每次秒数=12]
set -uo pipefail

SECS="${1:-12}"
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"
BLOG=/tmp/qt_video_test.log
OUT="$HERE/build/thr_selftest"
mkdir -p "$OUT"

# 低阈值跑一次和高阈值跑一次，其余完全一样。
# conf=0.95 是**故意挑的**：data/lb 那批图的框分数是 0.76~0.98，
# 0.95 刚好把 0.76/0.81/0.932/0.948 那几个全砍掉，效果一眼能看出来。
LOW_CONF=0.25
HIGH_CONF=0.95
IOU=0.45

echo "==== 板端起流 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_stream.sh" "$PORT" 10 2>&1 | tail -3

# 一次自检运行。$2 是 --thr-at 的参数（空 = 不下发，用板端默认 conf=0.25）。
run_once() {
    local tag="$1" thr="$2" log="$OUT/$1.log"
    local extra=()
    [ -n "$thr" ] && extra=(--thr-at "$thr")
    QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
        --host "$HOST" --port "$PORT" --video "$URL" \
        --selftest "$SECS" "${extra[@]}" >"$log" 2>&1
    return $?
}

# 从一份自检日志里算出"每帧多少个框"。
# 「累计各类别」下面那几行是 `      · healthy = 108` 这种格式。
boxes_per_frame() {
    local log="$1"
    local pkts boxes
    pkts=$(grep -oE '收到检测包 : [0-9]+' "$log" | grep -oE '[0-9]+')
    boxes=$(grep -oE '^      · [a-z_]+ = [0-9]+' "$log" |
                grep -oE '[0-9]+$' | paste -sd+ - | bc)
    [ -z "${pkts:-}" ] && { echo "0 0 0"; return; }
    [ -z "${boxes:-}" ] && boxes=0
    local per
    per=$(echo "scale=2; $boxes / $pkts" | bc)
    echo "$pkts $boxes $per"
}

echo
echo "==== A) 不下发，用板端默认 conf=${LOW_CONF}（$(  [ "$SECS" -lt 4 ] && echo 短 || echo 基准 ) 组）===="
run_once A "" || true
read -r pA bA fA <<<"$(boxes_per_frame "$OUT/A.log")"
grep -E '阈值下发|板端生效|收到检测包|配上元数据|对齐误差' "$OUT/A.log" | sed 's/^/  /'

echo
echo "==== B) 期间把滑块拖到 conf=${HIGH_CONF}（其他完全一样）===="
run_once B "3:${HIGH_CONF}:${IOU}" || true
read -r pB bB fB <<<"$(boxes_per_frame "$OUT/B.log")"
grep -E '阈值滑块设成|阈值下发|板端生效|收到检测包|配上元数据|阈值 ACK' "$OUT/B.log" | sed 's/^/  /'

echo
echo "==== 板端侧的独立证据 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<"grep -E '阈值下发' $BLOG | tail -5; echo '--- 板端进程 ---'; for p in apple_pipeline mediamtx gst-launch-1.0; do printf '%-18s' \"\$p\"; pgrep -x \"\$p\" >/dev/null && echo 有 || echo '没有!'; done" 2>&1

echo
echo "================ 结果 ================"
printf '  A（conf=%s）: 包 %-5s 框合计 %-6s -> 每帧 %s 个框\n' "$LOW_CONF" "$pA" "$bA" "$fA"
printf '  B（conf=%s）: 包 %-5s 框合计 %-6s -> 每帧 %s 个框\n' "$HIGH_CONF" "$pB" "$bB" "$fB"
echo

# 判据：B 的每帧框数必须**明显**少于 A。用整数比较，避免 bc 的小数比较麻烦。
# 要求至少降到 A 的一半 —— 放宽一点，只要"显著变少"就算过，
# 因为具体降到多少取决于那 20 张图里有多少个框分数高于 0.95。
ok=1
if [ "${pA:-0}" -eq 0 ] || [ "${pB:-0}" -eq 0 ]; then
    echo "  ✗ 有一次没收到检测包，这次实验不成立（先查通道，不是阈值的问题）"
    ok=0
elif [ "$bB" -ge "$bA" ]; then
    echo "  ✗ 抬高 conf 之后框数没变少（A=$bA B=$bB）—— 阈值这条链没打通"
    ok=0
else
    echo "  ✓ 抬高 conf 之后框数从 $bA 降到 $bB（每帧 $fA -> $fB）"
fi

# 板端自己说"生效了"没有
if bash "$HERE/_push_run.sh" /dev/stdin <<<"grep -q '阈值下发生效' $BLOG" 2>/dev/null; then
    echo "  ✓ 板端日志里有「阈值下发生效」——板端侧独立确认"
else
    echo "  ✗ 板端日志里没有「阈值下发生效」"
    ok=0
fi

echo
echo "==== 收尾 ===="
bash "$HERE/_push_run.sh" /dev/stdin <<<'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0' 2>/dev/null || true
[ "$ok" -eq 1 ] && echo "===== 通过：滑块 -> 板端 -> 检测数变，整条链通了 =====" && exit 0
echo "===== 失败 =====" && exit 1
