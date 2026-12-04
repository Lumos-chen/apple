#!/usr/bin/env bash
# 元数据通道的联调冒烟：真的起服务、真的用 TCP 客户端收发。
#
# 和 smoke_mjpeg.sh 一个道理：这里验的是**协议和线程**，它们自己测不了自己。
#   - 一次 recv 真的会拿到半包吗（环回上几乎总是一包一次，写错了也测不出来）；
#   - 服务端真的按推理帧在发吗（帧号连不连续）；
#   - 阈值下发真的改到流水线了吗 —— 这一条跨了 TCP 线程 -> 锁 -> 推理线程
#     三层，任何一层断了，前面"收得到包"的检查**全是绿的**。
#
# 用法：smoke_meta.sh <apple_pipeline> <模型> <数据目录> [端口]
set -uo pipefail

BIN="${1:?用法: smoke_meta.sh <apple_pipeline> <模型> <数据目录> [端口]}"
MODEL="${2:?缺模型}"
DATA="${3:?缺数据目录}"
PORT="${4:-18098}"

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

fails=0
total=0
ok()  { total=$((total + 1)); printf '  [ ok ] %s\n' "$1"; }
bad() { total=$((total + 1)); fails=$((fails + 1)); printf '  [FAIL] %s\n' "$1"; }

LOG=$(mktemp)

echo "元数据通道联调冒烟（端口 $PORT）"

# --sink null：**故意不推视频**。这条通道的存在意义之一就是
# "不依赖图像通道" —— 检测结果该照发不误。
"$BIN" --model "$MODEL" --source file --source-dir "$DATA" \
       --fps 30 --max-frames 400 --report-ms 2000 \
       --sink null --meta-port "$PORT" --meta-status-ms 1000 >"$LOG" 2>&1 &
PID=$!

# ---- 1. 启动横幅里要打出连接地址（这行是给人抄的）----
for _ in $(seq 1 60); do
    if grep -q "检测结果通道" "$LOG"; then break; fi
    sleep 0.5
done
if grep -q "tcp://" "$LOG"; then
    ok "启动时打印了检测结果通道地址"
else
    bad "启动横幅里没有 tcp:// 地址"
fi

# ---- 2. 探针：连上去收包 + 下发阈值 ----
if ! command -v python3 >/dev/null; then
    bad "没有 python3，跑不了探针"
else
    python3 "$HERE/meta_probe.py" 127.0.0.1 "$PORT" 8
    RC=$?
    [ "$RC" = 0 ] && ok "探针全部通过" || bad "探针有失败项（退出码 $RC）"
fi

wait $PID
RC=$?

echo
echo "=== 程序收尾输出 ==="
tail -16 "$LOG"
echo

# ---- 3. 收尾统计：必须真的发过包、真的收过心跳和下发 ----
if grep -q "元数据通道" "$LOG"; then
    PUB=$(grep -o "发了 [0-9]* 包" "$LOG" | grep -o "[0-9]*")
    HB=$(grep -o "收到心跳 [0-9]* 次" "$LOG" | grep -o "[0-9]*")
    APP=$(grep -o "生效 [0-9]* 次" "$LOG" | grep -o "[0-9]*")
    if [ "${PUB:-0}" -gt 0 ]; then ok "真发了 $PUB 包检测结果"; else bad "一包都没发"; fi

    # 心跳和阈值下发**必须**真的在板端被处理过 —— 只看客户端那边的
    # "我发出去了"是不够的（UDP 是那样，TCP 上也可能发完就断）。
    if [ "${HB:-0}" -gt 0 ]; then ok "板端真收到 $HB 次心跳"; else bad "板端没收到心跳"; fi
    if [ "${APP:-0}" -ge 2 ]; then ok "阈值下发真的生效 $APP 次"; else bad "阈值下发没生效（收到 $APP 次）"; fi
    RC2=$(grep -o "接入过 [0-9]* 个客户端" "$LOG" | grep -o "[0-9]*")
    [ "${RC2:-0}" -ge 1 ] && ok "接入过 $RC2 个客户端" || bad "板端没记录到客户端接入"
else
    bad "收尾没有打印元数据通道统计"
fi

[ "$RC" = 0 ] && ok "程序正常退出（退出码 0）" || bad "退出码 $RC"

rm -f "$LOG"
printf '\n========== %d/%d 通过 ==========\n' "$((total - fails))" "$total"
[ "$fails" = 0 ]
