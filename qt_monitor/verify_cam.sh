#!/usr/bin/env bash
# 相机这条路验一遍：起流（相机）→ 客户端跑 N 秒 → 查"框的坐标是不是落在
# 视频自身的坐标系里"。
#
# **为什么必须要查这一条。** 模型输入是 640x640 的方形，而相机画面是
# 640x360 的长方形，中间隔着一个 letterbox：先把 640x360 上下各垫 70 像素黑边
# 凑成 640x640 喂进去，出来的框坐标是在**垫过黑边**的那个坐标系里的，
# 要减去 70 才是真画面的坐标。这条"减回去"的路在夹具上是**空转**的
# （夹具本来就是 640x640，垫 0 像素），所以相机是它第一次真的执行。
# 减错了不会报错，只会**整体上移或下移 70 像素** —— 看起来像"框偏了一点"，
# 很容易被当成模型不准。所以这里直接查数：框高度方向的最大值有没有超过 360。
set -uo pipefail
HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
SECS="${1:-20}"
LOG=/tmp/cam_verify.log

echo "==== 1) 起相机流 ===="
bash "$HERE/_push_run.sh" "$HERE/board_start_cam.sh" 9000 640x360 30 2>&1 | tail -6

echo
echo "==== 2) 客户端（$SECS 秒）===="
QT_QPA_PLATFORM=offscreen "$HERE/build/qt_monitor" \
    --host 172.20.10.2 --port 9000 --video rtsp://172.20.10.2:8554/live \
    --selftest "$SECS" >"$LOG" 2>&1
RC=$?
grep -E '视频|解出帧数|配上元数据|解码帧率|对齐误差|心跳|收到检测包|累计' "$LOG" | sed 's/^/  /'

echo
echo "==== 3) 坐标空间检查（这是这次的重点）===="
echo "视频帧尺寸："
grep -oE 'h264 [0-9]+x[0-9]+' "$LOG" | head -1 | sed 's/^/  /'

# 从元数据回显里抠出所有框的四个边界，看纵向有没有溢出 360。
# 溢出的含义很具体：letterbox 的 70 像素黑边没减掉。
BOXES="$(grep -oE '\(([0-9]+),([0-9]+)\)-\(([0-9]+),([0-9]+)\)' "$LOG" | head -400)"
if [ -z "$BOXES" ]; then
    echo "  （日志里没有框坐标 —— 用 --selftest 跑时坐标不一定每条都打）"
else
    echo "  抽到 $(echo "$BOXES" | wc -l) 个框，边界范围："
    echo "$BOXES" | sed 's/[()]//g' | awk -F'[,-]' '
        { if ($1<minx||N==0) minx=$1; if ($2<miny||N==0) miny=$2;
          if ($3>maxx) maxx=$3; if ($4>maxy) maxy=$4;
          if ($2<0) neg++; N++ }
        END { printf "    x: %d .. %d    y: %d .. %d\n", minx, maxx, miny, maxy;
              if (maxy>360) printf "    ❌ y 最大 %d > 360：letterbox 的黑边没减干净\n", maxy;
              else if (maxy>0) printf "    ✅ y 全在 0..360 内，坐标空间是对的\n"; }'
fi

echo
echo "==== 4) 板端此刻 ===="
bash "$HERE/_push_run.sh" "$HERE/_chk.sh" 2>&1 | tail -16

echo
echo "（退出码 $RC；板端还开着，要停：bash _push_run.sh /dev/stdin <<< "
echo "  'pkill -x apple_pipeline; pkill -x mediamtx; pkill -x gst-launch-1.0'）"
