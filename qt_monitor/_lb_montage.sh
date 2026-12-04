#!/usr/bin/env bash
# 把 data/lb 那 20 张夹具缩略图拼成一张，用来**看清夹具本身长什么样**。
#
# 为什么需要这个：快照里出现了蓝色的 "BURN OTHER 98%" 标签，格式和我们
# 画框的格式（"wound_bite 0.98"）完全不一样。要么是夹具自带的、要么是
# 别的地方画的。这个必须分清楚 —— 否则"框画在苹果上"这个判断会被
# 夹具里烧进去的框污染（拿它当自己的成果就闹笑话了）。
set -euo pipefail

LB=/mnt/c/Users/Administrator/Desktop/linux应用/apple_board/tests/data/lb
OUT=/mnt/c/Users/Administrator/Desktop/linux应用/qt_monitor/build/lb_tile.png

rm -rf /tmp/lbshow && mkdir -p /tmp/lbshow
i=0
for f in "$LB"/*.raw; do
    i=$((i + 1))
    ffmpeg -y -hide_banner -loglevel error -f rawvideo -pix_fmt rgb24 -s 640x640 \
        -i "$f" -vf scale=256:256 "$(printf '/tmp/lbshow/%02d.png' "$i")"
done
echo "转换了 $i 张"

cd /tmp/lbshow
ffmpeg -y -hide_banner -loglevel error -i '%02d.png' -frames:v 1 \
    -filter_complex 'tile=5x4' "$OUT"
ls -la "$OUT"
