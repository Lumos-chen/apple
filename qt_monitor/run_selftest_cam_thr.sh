#!/usr/bin/env bash
# M4 判据① 的**相机版**：真摄像头下，"滑块 -> 板端 -> 检测结果变"这条链通不通。
#
# ============ 为什么不能照抄夹具那版 ============
#
# `run_selftest_threshold.sh`（夹具版）的判据是**框数变少**：跑 A 组不下发、
# 跑 B 组下发 conf=0.95，比"每帧多少个框"。它成立的前提是
# **两次跑的是同一批图**（data/lb 那 20 张定死的 .raw）—— 所以唯一的变量是阈值。
#
# 相机是**活的**。两次跑的画面里苹果数、位置、反光都不一样，
# "框变少了"可能只是因为镜头晃了一下。**照抄就等于测了个寂寞。**
#
# 所以这里的判据换成**分数分布**，它和画面内容无关：
#
#     板端把 conf 抬到 0.95 之后，**它吐出来的每一个框分数都必须 >= 0.95**。
#
# 阈值就是干这个的 —— 不管镜头前面是什么，只要板端真的按新阈值过滤了，
# 这一条就必须成立；只要有一个 < 0.95 的框漏过来，就说明阈值没生效。
# 反过来，只有"下发**前**确实收到过 < 0.95 的框"，才说明这个判据不是空转的。
#
# 而且**一次会话之内**就够（不用跑两次）：同一场画面里以"第一次下发阈值"
# 为界切成前后两段，画面本身的漂移影响不到"分数有没有低于阈值"。
#
# ============ 判据成立的两个前提，缺一不可 ============
#
#   ① 两段都**收到过元数据**（所以汇总里记的是"帧数"不只是"框数"）。
#      后段 0 个框有两种原因：阈值滤光了（合格），或者通道断了（失败）。
#      只有帧数能分开 —— 一眼看框数会把通过误判成失败。
#   ② 前段得**真的有低于目标阈值的框**，否则是空转。这是相机版最常撞到的：
#      镜头挪近一点、光照变一点，最低分就从 0.948 涨到 0.961，
#      conf=0.95 于是什么都砍不掉 —— 那**不是**阈值没生效，是这次没得测。
#      撞到它会直接算出**建议的目标阈值**让你重跑，别自己猜。
#   后段一个框都没有也算**通过**（阈值够高、全滤光了），前提是①成立。
#
# ⚠️ 一次会话只能测**一次**阈值变化 —— 窗口是以第一次下发为界切的，
#    再下发一次会把新旧阈值的框混进同一个"后"段里，最低分就没意义了。
#
# 用法: bash run_selftest_cam_thr.sh [总秒数=16] [第几秒下发=4] [目标conf=0.95]
# 退出码: 0 通过 / 1 失败 / 2 判不了（样本挑得不对，不是失败）
set -uo pipefail

SECS="${1:-16}"
AT="${2:-4}"
HIGH_CONF="${3:-0.95}"
IOU=0.45

# ⚠️ **conf 滑块的量程上限是 0.95**（`src/main_window.cpp` 的 `setRange(5, 95)`，
#    "留出两头免得一点检测都没有"）。`--thr-at` 走的是同一条路（设滑块 + 发一次），
#    所以想要 0.99 会被**静默夹到 0.95**。
#    实测踩过：传 0.99 跑出来"还有 0.961 的框漏过来，阈值没生效"——
#    看着像板端不听话，其实是**根本没让它设 0.99**。客户端倒是如实报了
#    "请求 conf=0.95"，但只看结论那行完全看不出来。
#    所以这里直接判掉，不留"看着像生效了其实没有"的口子。
MAX_CONF=0.95
if [ "$(echo "$HIGH_CONF > $MAX_CONF" | bc)" = "1" ]; then
    echo "⚠ 目标 conf=$HIGH_CONF 超过了滑块量程 $MAX_CONF（src/main_window.cpp 的 setRange(5,95)），"
    echo "  会被静默夹到 $MAX_CONF。按 $MAX_CONF 继续 —— 想要更高的阈值得先改滑块量程。"
    HIGH_CONF="$MAX_CONF"
fi
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
HOST="${HOST:-172.20.10.2}"
PORT="${PORT:-9000}"
URL="${URL:-rtsp://$HOST:8554/live}"
BLOG=/tmp/qt_video_test.log
OUT="$HERE/build/cam_thr"
mkdir -p "$OUT"
LOG="$OUT/session.log"

echo "==== 起相机流 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_cam.sh" "$PORT" 640x360 30 2>&1 | tail -4

echo
echo "==== 客户端：${SECS}s，第 ${AT}s 下发 conf=${HIGH_CONF} ===="
# 只下发这一次。前面那 ${AT} 秒就是"阈值前"的样本。
QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
    --host "$HOST" --port "$PORT" --video "$URL" \
    --selftest "$SECS" --thr-at "${AT}:${HIGH_CONF}:${IOU}" >"$LOG" 2>&1
RC=$?
grep -E '阈值滑块设成|阈值下发|板端生效|阈值 ACK|阈值前|阈值后|视频 |解出帧数|配上元数据' "$LOG" | sed 's/^/  /'

# 从汇总里抠出"前/后"两段的**帧数、框数、最低分**。
# 三种打印形态都要认：
#   `96 帧 / 102 个框，最低分 0.961`     正常
#   `80 帧，**一个框都没有**`            阈值把框全滤光了 —— **这是通过的样子**
#   `（这段时间没收到元数据）`            通道断的 —— 这才是失败
# 三者的区别就是这个判据能不能成立的关键，所以帧数必须一起抠出来。
parse_window() {   # parse_window <关键字>  ->  "帧数 框数 最低分"
    local line nf nb mn
    line="$(grep -E "  $1 " "$LOG" | tail -1)"
    if [ -z "$line" ] || echo "$line" | grep -q '没收到元数据'; then
        echo "0 0 -"
        return
    fi
    nf="$(echo "$line" | grep -oE '[0-9]+ 帧' | grep -oE '[0-9]+')"
    nb="$(echo "$line" | grep -oE '[0-9]+ 个框' | grep -oE '[0-9]+')"
    mn="$(echo "$line" | grep -oE '最低分 [0-9.]+' | grep -oE '[0-9.]+')"
    echo "${nf:-0} ${nb:-0} ${mn:--}"
}

read -r fBefore nBefore minBefore <<<"$(parse_window 阈值前)"
read -r fAfter  nAfter  minAfter  <<<"$(parse_window 阈值后)"

echo
echo "==== 板端侧的独立证据 ===="
# 客户端说"板端生效 conf=0.95"是**客户端自己解析**出来的；
# 板端自己日志里的那一行才是板端说的。两个都要有。
bash "$HERE/_push_run.sh" /dev/stdin <<<"grep -E '阈值下发生效' $BLOG | tail -3; echo '(以上为空 = 板端没说自己生效过)'" 2>&1 | sed 's/^/  /'

echo
echo "================ 结果 ================"
printf '  阈值前: %s 帧 / %s 个框，最低分 %s\n' "$fBefore" "$nBefore" "$minBefore"
printf '  阈值后: %s 帧 / %s 个框，最低分 %s   （目标阈值 %s）\n' \
       "$fAfter" "$nAfter" "$minAfter" "$HIGH_CONF"
echo

ok=1
inconclusive=0

# ① 两段都**必须收到过元数据**。收到 0 帧说明这段时间通道是断的 ——
#    那是"实验不成立"，和"阈值把框滤光了"（下面③会当成通过）是两码事。
if [ "$fBefore" -eq 0 ]; then
    echo "  ✗ 下发之前一帧元数据都没收到 —— 通道没通，这次实验不成立"
    ok=0
fi
if [ "$fAfter" -eq 0 ]; then
    echo "  ✗ 下发之后一帧元数据都没收到 —— 不能拿"没框"当"滤干净了"，"
    echo "    通道断的可能更大。先查通道（bash verify_cam.sh）"
    ok=0
fi

# ② 前段必须有**低于目标阈值**的框。没有的话这条判据是**空转**的：
#    "后段全部 >= 0.95"可能只是因为画面里本来就全是高分框，证明不了任何事。
#    这是相机版最常撞到的坑 —— 画面变了（镜头挪近、光照变了）最低分就跟着变，
#    所以这里把**建议的下次目标值**直接算出来，别让人自己猜。
if [ "$fBefore" -gt 0 ] && [ "$nBefore" -eq 0 ]; then
    echo "  ⚠ **判不了**：下发之前一帧都没检出框（画面里可能就没苹果）。"
    echo "     把相机对准苹果再跑。"
    inconclusive=1
elif [ "$minBefore" = "-" ]; then
    if [ "$fBefore" -gt 0 ]; then
        echo "  ✗ 阈值前的窗口没解析出最低分（日志格式变了？）"
        ok=0
    fi
elif [ "$(echo "$minBefore >= $HIGH_CONF" | bc)" = "1" ]; then
    # 建议值 = 前段最低分再往上抬一点，这样它一定**至少能砍掉一个框**。
    # 上限就是 MAX_CONF（滑块量程），不能建议一个根本到不了的值。
    suggest="$(echo "scale=2; if ($minBefore + 0.02 > $MAX_CONF) $MAX_CONF else $minBefore + 0.02" | bc)"
    echo "  ⚠ **判不了**：下发前的框最低分就是 $minBefore，已经 >= $HIGH_CONF 了。"
    echo "     也就是说这个画面里全是高分框，抬到 $HIGH_CONF **本来就砍不掉任何东西** ——"
    echo "     这时候"后段也全 >= $HIGH_CONF"是必然的，说明不了阈值有没有生效。"
    echo "     （相机版最常撞到的就是这个：镜头挪一下、光照变一下，分数分布就变了。）"
    echo "     重跑，目标阈值取 $suggest（比前段最低分高一点）："
    echo "       bash run_selftest_cam_thr.sh $SECS $AT $suggest"
    inconclusive=1
fi

# ③ 核心判据：阈值真的生效 ⇒ 后段**不可能**有低于阈值的框。
#    两种合格形态：
#      a) 后段还有框，且最低分 >= 阈值  —— 信息量最大（能看到边界正好卡住）
#      b) 后段一个框都没有             —— 阈值够高，全滤光了，同样成立
#    b 容易被误当成失败，但配合①（帧数 > 0，通道是通的）就是合格的证据；
#    残余的不确定性是"这期间镜头刚好被挡住"也会是 0 个框 —— 所以下面明说。
if [ "$fAfter" -gt 0 ]; then
    if [ "$nAfter" -eq 0 ]; then
        echo "  ✓ 下发之后 ${fAfter} 帧一个框都没有，全被滤掉了 —— 阈值生效了"
        echo "     （残余可能：这期间镜头正好被挡住也会是 0 个框。"
        echo "       但②已经证明下发前有框，两者同时发生不太可能。）"
    elif [ "$minAfter" != "-" ]; then
        if [ "$(echo "$minAfter < $HIGH_CONF - 0.001" | bc)" = "1" ]; then
            echo "  ✗ 下发 conf=$HIGH_CONF 之后，还有分数 $minAfter 的框漏过来 —— 阈值没生效"
            ok=0
        else
            echo "  ✓ 下发之后收到的框最低分 $minAfter，全部 >= $HIGH_CONF —— 板端确实按新阈值过滤了"
        fi
    fi
fi

# ④ 板端自己说的
if bash "$HERE/_push_run.sh" /dev/stdin <<<"grep -q '阈值下发生效' $BLOG" 2>/dev/null; then
    echo "  ✓ 板端日志里有「阈值下发生效」—— 板端侧独立确认"
else
    echo "  ✗ 板端日志里没有「阈值下发生效」"
    ok=0
fi

echo
echo "==== 收尾 ===="
bash "$HERE/_push_run.sh" "$HERE/_stop_board.sh" 2>&1 | tail -5

if [ "$inconclusive" -eq 1 ] && [ "$ok" -eq 1 ]; then
    echo "===== ⚠️ 判不了（不是失败，是这次样本挑得不对）—— 见上面那条 ⚠ ====="
    exit 2
fi
if [ "$ok" -eq 1 ]; then
    echo "===== 通过：滑块 -> 板端 -> 检测结果，相机这条路整条链通了 ====="
    exit 0
fi
echo "===== 失败 ====="
exit 1
