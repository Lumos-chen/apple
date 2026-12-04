#!/usr/bin/env bash
# **在板子上跑**（不是在本机跑）：起 RTSP 流 + 元数据通道，给 Qt 客户端拉。
#
# 用法（本机侧，在 WSL 里）:
#     bash _push_run.sh board_start_stream.sh [端口] [fps] [烧不烧框]
#   例：bash _push_run.sh board_start_stream.sh 9000 10      # 干净流，给 Qt 端
#       bash _push_run.sh board_start_stream.sh 9000 10 1    # 带框，给 VLC 看
#
# ⚠️ 为什么做成"推到远端 stdin 跑"的独立文件，而不是把命令拼在 ssh 参数里：
#    拼字符串要过三层引号（本机 bash -> ssh -> 远端 bash），里面还有 awk、
#    变量、管道。实际踩过：写错一个引号，**整段命令静默不执行**，
#    而外层脚本照样往下走 —— 表现是"客户端连上了但一帧都没解出来"，
#    看起来像解码器坏了，其实是板端压根没起流。
#    stdin 这条路上没有引号，拼不出来。
set -uo pipefail

PORT="${1:-9000}"
FPS="${2:-10}"
# 第 3 个参数 = 要不要**保留**板端烧框（1 = 保留，默认 0 = 加 --no-overlay）。
# ⚠️ 为什么做成参数而不是读环境变量：这脚本是**推到板子上跑的**
#    （`_push_run.sh` 走 stdin），而 board_env.sh 的 ssh 没有 SendEnv，
#    本机的 `OVERLAY=1 bash _push_run.sh ...` **传不过去** —— 本机设了、
#    板端读不到，于是"看着像生效了其实没有"。参数是跟着命令行走的，没有这个问题。
#    直接在板子上跑时环境变量仍然管用（下面的默认值就是它）。
OVERLAY="${3:-${OVERLAY:-0}}"

# 板端默认会把检测框**烧进**推出去的那路画面（它自己用 RTSP 看的时候得有框）。
# 但给 Qt 监控端的流必须是**干净**的：框由 Qt 端画，板端再烧一遍就是两层框，
# 而且烧进去的框和像素焊死在**同一帧**、Qt 端画的那层受视频链路延迟影响会偏，
# 两层不重合 —— 看起来像"检测在抖"，实际是两条路的时间差。
# 所以默认加 --no-overlay（见 apple_board/src/apple_pipeline.cpp 的 usage）。
#
# 反过来，想拿"烧进去的框"当尺子（它天然和像素同帧，是唯一不撒谎的参照）
# 就带上第 3 个参数 1（见下面 OVERLAY）—— README 第 5.9 / 第 6 节那两个
# 问题就是这么查出来的。想看带框画面时也用这个（VLC 直接开那个 RTSP 地址）。
OVERLAY_ARG=()
[ "$OVERLAY" = "1" ] || OVERLAY_ARG=(--no-overlay)

# 先停干净的旧实例。
# ⚠️ 用 pkill -x 不用 pkill -f：-f 会匹配到**远程 shell 自己的命令行**
#    （里面有这些名字），shell 把自己杀了，ssh 返回 255 且一行输出都没有。
# ⚠️ 停完要**等端口真的释放**：SIGTERM 是优雅停机（要排空流水线），
#    实测 >0.5 秒。抢着起会 bind "Address already in use"，
#    而探测端会连到**正在死的旧进程**上 —— 表现和"正常断线"一模一样。
pkill -x apple_pipeline 2>/dev/null
pkill -x mediamtx 2>/dev/null
pkill -x gst-launch-1.0 2>/dev/null
for _ in $(seq 1 80); do
    ss -ltn | grep -qE ":(8554|$PORT)" || break
    sleep 0.25
done
rm -f /tmp/apple_board.fifo

cd /opt/apple_board || exit 1

# FIFO 要求尺寸恒定，所以用 data/lb/（20 张 640x640 的 letterbox 样本），
# 不用 data/orig/（原图 318x159 到 3072x3072 都有，会被挑成 4 张 3072x3072，
# 一张 28 MB 根本推不动）。
# manifest 必须**尺寸对得上**：data/manifest.txt 里写的是 orig 尺寸，
# 拿它切 640x640 的文件会读出乱码。单独生成一份，不碰原有文件。
: > /opt/apple_board/data/lb_manifest.txt
for f in /opt/apple_board/data/lb/*.raw; do
    b="$(basename "$f" .raw)"
    printf '%s\t640\t640\n' "$b" >> /opt/apple_board/data/lb_manifest.txt
done
echo "manifest 行数: $(wc -l < /opt/apple_board/data/lb_manifest.txt)"

# setsid 是必须的：ssh 会话结束时 sshd 会给会话进程组发 SIGTERM，
# nohup 只忽略 SIGHUP、挡不住。见 apple_board/README §7。
start_stream() {
    rm -f /tmp/mediamtx.log /tmp/gst.log
    setsid nohup /opt/apple_board/rtsp.sh run 640 640 \
        /opt/apple_board/best_headcut_int8.rknn \
        --source file --source-dir /opt/apple_board/data/lb \
        --manifest /opt/apple_board/data/lb_manifest.txt --fps "$FPS" \
        "${OVERLAY_ARG[@]}" \
        --max-frames 1000000 --meta-port "$PORT" --report-ms 5000 \
        >/tmp/qt_video_test.log 2>&1 </dev/null &
}

# ⚠️ **必须等 8554 真的监听**，不能"睡 8 秒然后祈祷"。
#    mediamtx 起不来是**静默**的：rtsp.sh 把它放后台、输出进
#    /tmp/mediamtx.log，自己照样往下走起 gst 和流水线。
#    于是板端三个进程里两个还活着、元数据通道也正常监听，
#    只有 8554 没有 —— 客户端于是"连上了元数据但视频一帧都解不出来"，
#    看起来像解码器坏了。实际遇到过：同样的脚本，一次好一次不好，
#    就是没等它起来。所以这里等到确认，不确认就重来一次，再不行就报错。
wait_listen() {
    for _ in $(seq 1 60); do
        ss -ltn | grep -q ":$1" && return 0
        sleep 0.25
    done
    return 1
}

start_stream
if ! wait_listen 8554; then
    echo '[WARN] 8554 没起来，重来一次'
    pkill -x mediamtx 2>/dev/null
    pkill -x gst-launch-1.0 2>/dev/null
    pkill -x apple_pipeline 2>/dev/null
    sleep 2
    start_stream
fi

# 再等 gst 把流推上去（mediamtx 要等发布者才 path online），以及流水线报尺寸。
wait_listen "$PORT" || echo "[WARN] $PORT 没起来"
for _ in $(seq 1 60); do
    grep -q 'is publishing to path' /tmp/mediamtx.log 2>/dev/null && break
    sleep 0.25
done
sleep 1

echo '---- 三个进程 ----'
for p in apple_pipeline mediamtx gst-launch-1.0; do
    printf '%-18s' "$p"
    pgrep -x "$p" >/dev/null && echo 有 || echo '没有!'
done
echo -n '8554 监听: '
wait_listen 8554 && echo 是 || echo '不是!'
echo -n "$PORT 监听: "
wait_listen "$PORT" && echo 是 || echo '不是!'
grep -E '帧来源|帧去处' /tmp/qt_video_test.log
echo '---- mediamtx 日志尾部 ----'
tail -4 /tmp/mediamtx.log 2>/dev/null

# 起不来就**明确失败**，不要让它带着一个没流的板子往下跑 ——
# 那样客户端报的是"视频解不出来"，把人往解码器上引。
if ! wait_listen 8554 || ! pgrep -x apple_pipeline >/dev/null; then
    echo '[FAIL] 板端没起干净，日志如下：'
    tail -20 /tmp/qt_video_test.log
    tail -20 /tmp/mediamtx.log
    exit 1
fi
echo '[OK] 板端就绪'

