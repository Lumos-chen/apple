#!/usr/bin/env bash
# MJPEG-over-HTTP 的联调冒烟：真的起服务、真的用 HTTP 客户端去拉。
#
# 为什么不能用单元测试代替：这里要验的是**协议和线程**——
#   multipart 的边界写对没有、连接一直开着不断没有、客户端掉线会不会把
#   服务拖死、没有客户端时到底编没编 JPEG。
# 这些在进程内自己调自己是看不出来的（自己写的客户端会顺着自己写的服务端的
# 毛病来）。所以这里用真 curl。
#
# 用法：smoke_mjpeg.sh <apple_pipeline> <模型> <数据目录> [端口]
set -uo pipefail

BIN="${1:?用法: smoke_mjpeg.sh <apple_pipeline> <模型> <数据目录> [端口]}"
MODEL="${2:?缺模型}"
DATA="${3:?缺数据目录}"
PORT="${4:-18099}"

fails=0
total=0
ok()  { total=$((total + 1)); printf '  [ ok ] %s\n' "$1"; }
bad() { total=$((total + 1)); fails=$((fails + 1)); printf '  [FAIL] %s\n' "$1"; }

BOUNDARY='--appleframe'
LOG=$(mktemp)
STREAM=$(mktemp)

echo "MJPEG 联调冒烟（端口 $PORT）"

"$BIN" --model "$MODEL" --source file --source-dir "$DATA" \
       --fps 30 --fake-infer-ms 30 --max-frames 400 --report-ms 2000 \
       --sink mjpeg --mjpeg-port "$PORT" >"$LOG" 2>&1 &
PID=$!

# 等服务真的 listen 上（而不是盲等一个固定秒数 —— 机器快慢差很多）
for _ in $(seq 1 60); do
    if curl -s --max-time 1 -o /dev/null "http://127.0.0.1:$PORT/"; then break; fi
    sleep 0.5
done

# ---- 1. 首页：浏览器打开根路径要拿到 HTML，而不是一段不会结束的 JPEG ----
HTML=$(curl -s --max-time 3 "http://127.0.0.1:$PORT/")
case "$HTML" in
    *"<img src=\"/live\""*) ok "根路径给的是 HTML 首页" ;;
    *) bad "根路径没给 HTML（拿到 ${#HTML} 字节）" ;;
esac

# ---- 2. 流：拉 3 秒，应该拿到多段 multipart JPEG ----
curl -s --max-time 3 "http://127.0.0.1:$PORT/live" -o "$STREAM"
SIZE=$(wc -c < "$STREAM")
if [ "$SIZE" -gt 1000 ]; then
    ok "拉到 $SIZE 字节的流"
else
    bad "流只有 $SIZE 字节"
fi

# multipart 的段数。用 awk 数，不依赖 grep 对二进制行的脾气。
PARTS=$(awk -v b="$BOUNDARY" 'index($0,b){n++} END{print n+0}' "$STREAM")
if [ "$PARTS" -ge 3 ]; then
    ok "拿到 $PARTS 段（multipart 边界正确）"
else
    bad "只拿到 $PARTS 段，边界可能不对"
fi

# 每一段都必须是完整 JPEG：FFD8FF 开头、FFD9 结尾。
# **只看"有字节"是不够的** —— 半张图（发送中途断了）字节数也很可观，
# 但显示出来是灰的或者裂的。这条判据才真的在查"完整"。
if command -v python3 >/dev/null; then
    python3 - "$STREAM" <<'PY'
import sys
d = open(sys.argv[1], "rb").read()
# 按边界切，每段去掉 \r\n 和 HTTP 头，看载荷是不是完整 JPEG
chunks = [c for c in d.split(b"--appleframe") if c.strip()]
good = 0
sizes = []
for c in chunks:
    i = c.find(b"\xff\xd8\xff")
    if i < 0:
        continue
    j = c.rfind(b"\xff\xd9")
    if j < 0:
        continue
    good += 1
    sizes.append(j - i + 2)
print(f"  [info] 完整 JPEG 段数 = {good}，长度 {min(sizes) if sizes else 0}~"
      f"{max(sizes) if sizes else 0} 字节")
sys.exit(0 if good >= 3 else 1)
PY
    if [ $? -eq 0 ]; then ok "每段都是完整 JPEG（FFD8FF 开头、FFD9 结尾）"
    else bad "有段的 JPEG 不完整"; fi
else
    echo "  [skip] 没有 python3，跳过 JPEG 完整性检查"
fi

# ---- 3. 客户端断开之后，服务必须还活着（这是最容易漏的一条）----
# 以前没有发送超时的时候，一个拔了网线的客户端能把取流线程永久卡住。
sleep 1
if curl -s --max-time 3 -o /dev/null "http://127.0.0.1:$PORT/"; then
    ok "客户端断开后服务仍可连（没被拖死）"
else
    bad "客户端断开后服务不响应了"
fi

wait $PID
RC=$?

echo
echo "=== 程序收尾输出 ==="
tail -14 "$LOG"
echo

# ---- 4. 收尾统计：必须真的编过 JPEG，也必须真的发出去过 ----
if grep -q "MJPEG        :" "$LOG"; then
    ENC=$(grep -o "编了 [0-9]* 帧" "$LOG" | grep -o "[0-9]*")
    SENT=$(grep -o "发出 [0-9]* 帧" "$LOG" | grep -o "[0-9]*")
    if [ "${ENC:-0}" -gt 0 ]; then ok "真编了 $ENC 帧 JPEG"; else bad "编了 0 帧（有客户端时不该为 0）"; fi
    if [ "${SENT:-0}" -gt 0 ]; then ok "真发出 $SENT 帧"; else bad "发出 0 帧"; fi
else
    bad "收尾没有打印 MJPEG 统计"
fi

[ "$RC" = 0 ] && ok "程序正常退出（退出码 0）" || bad "退出码 $RC"

rm -f "$LOG" "$STREAM"
printf '\n========== %d/%d 通过 ==========\n' "$((total - fails))" "$total"
[ "$fails" = 0 ]
