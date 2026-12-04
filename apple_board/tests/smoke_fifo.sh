#!/usr/bin/env bash
# FIFO -> 读端 的字节级冒烟：确认写进管道的**确实是** WxHxC 的连续裸像素。
#
# 为什么这条值得单独测：gst 那边是按**固定 blocksize** 读的，只要有一帧
# 少了或多了一个字节，从那里往后整条流永久错位 —— 表现是花屏，而且不会自愈，
# 看起来像"编码器坏了"。而这里最容易出问题的地方恰恰是最不显眼的：
# 管道写满时的**部分写**（write 返回半帧）、退出时最后一帧被截断。
# 这两样在正常跑的时候都看不出来，只有在读端逐字节数的时候才现形。
#
# 这个测试**不用真图片**：自己造 8 张纯色（每张颜色不同）的小图当"摄像头"。
# 好处是判据可以非常硬 —— 每一帧的像素应该正好等于那个颜色，
# 于是"帧有没有错位/重复/丢一半"全都能查出来。
# 源帧率压到 5fps、推理 30ms 以内，邮箱就不会丢帧，读到的应该是**完整 8 帧**。
#
# 这里**故意**把 conf 抬到 0.99，让这一路一个框都不画。不是偷懒：
# 画框会改像素，而画在哪儿取决于模型 —— 那样"帧内容对不对"的判据就变成
# 概率性的了。这个测试查的是**字节对齐**，画框走的是另一条路径（overlay.cpp），
# 两者混在一起只会互相掩盖。要测画框看 tests/ 里别的用例和实测截图。
#
# 用法：smoke_fifo.sh <apple_pipeline> <模型> [宽度] [高度]
set -uo pipefail

BIN="${1:?用法: smoke_fifo.sh <apple_pipeline> <模型> [W] [H]}"
MODEL="${2:?缺模型}"
W="${3:-96}"
H="${4:-64}"

fails=0
total=0
ok()  { total=$((total + 1)); printf '  [ ok ] %s\n' "$1"; }
bad() { total=$((total + 1)); fails=$((fails + 1)); printf '  [FAIL] %s\n' "$1"; }

TMP=$(mktemp -d)
FIFO="$TMP/frames.fifo"
LOG="$TMP/pipeline.log"
NFRAMES=8

cleanup() { rm -rf "$TMP"; }
trap cleanup EXIT

echo "FIFO 字节级冒烟（${W}x${H}，${NFRAMES} 帧）"

# ---- 造数据：NFRAMES 张纯色 RGB + 一份 manifest ----
python3 - "$TMP" "$W" "$H" "$NFRAMES" <<'PY'
import os, sys
d, w, h, n = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
os.makedirs(os.path.join(d, "raw"), exist_ok=True)
rows = ["# stem\torig_w\torig_h"]
for i in range(n):
    # 每帧一个明显不同的颜色；i 也编进 B 通道，方便人肉看第几帧
    r, g, b = 40 + i * 25, 90, 30 + i * 20
    name = f"f{i:02d}"
    with open(os.path.join(d, "raw", name + ".raw"), "wb") as f:
        f.write(bytes((r, g, b)) * (w * h))
    rows.append(f"{name}\t{w}\t{h}")
open(os.path.join(d, "manifest.txt"), "w").write("\n".join(rows) + "\n")
print(f"  [info] 造了 {n} 张 {w}x{h} 纯色图，颜色从 (40,90,30) 递增")
PY

mkfifo "$FIFO"

# ---- 读端先起（C++ 那边会卡在 open 上等它）----
# 判据全在读端这边：字节数、每帧颜色、有没有多出来的半个帧。
READER="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)/fifo_reader.py"
python3 "$READER" "$FIFO" "$W" "$H" "$NFRAMES" > "$TMP/reader.out" 2>&1 &
RPID=$!

sleep 0.3
"$BIN" --model "$MODEL" --source file --source-dir "$TMP/raw" \
       --manifest "$TMP/manifest.txt" --fps 5 --max-frames "$NFRAMES" \
       --conf 0.99 --report-ms 500 --sink fifo --fifo "$FIFO" --fifo-size "${W}x${H}" \
       >"$LOG" 2>&1 &
PIPE_PID=$!

wait $RPID
RC_READ=$?
cat "$TMP/reader.out"
wait $PIPE_PID
RC_PIPE=$?

# 读端退出码约定：0 = 8 帧全对，非 0 = 具体哪里不对（下面逐条打印）
if [ "$RC_READ" = 0 ]; then ok "读端逐字节核对通过（帧数/颜色/无残余都对）"
else bad "读端核对失败（退出码 $RC_READ），详情见上"; fi

# ---- 程序这边的账：写进去的帧数应该和读端拿到的一致 ----
STREAMED=$(grep -o "取流         : [0-9]* 帧" "$LOG" | grep -o "[0-9]*" | head -1)
if [ "${STREAMED:-0}" = "$NFRAMES" ]; then
    ok "程序自报取流 $STREAMED 帧，和读端一致"
else
    bad "程序自报取流 ${STREAMED:-?} 帧，读端拿到的是 $NFRAMES 帧"
fi

if grep -q "尺寸定为" "$LOG" || grep -q "FifoSink" "$LOG"; then
    ok "打印了 FifoSink 的相关信息"
else
    bad "没有 FifoSink 的输出"
fi

echo
echo "=== 程序收尾（尾部 8 行）==="
tail -8 "$LOG"
echo

printf '========== %d/%d 通过 ==========\n' "$((total - fails))" "$total"
[ "$fails" = 0 ]
