#!/usr/bin/env bash
# **在板子上跑**：真摄像头 → RTSP 流 + 元数据通道，给 Qt 客户端拉。
#
# 和 `board_start_stream.sh` 的区别只有一个：帧来源。那个用 `data/lb` 里的
# .raw 当**合成摄像头**（20 张定死的图循环播，可复现，做回归用）；
# 这个开真的 `/dev/video41`。**两个都留着** —— 夹具那套能在没有任何硬件
# 的情况下复现问题，相机这套才能验真相机。
#
# 用法（本机侧，在 WSL 里）:
#     bash _push_run.sh board_start_cam.sh [端口] [WxH] [fps] [烧不烧框]
#   例：bash _push_run.sh board_start_cam.sh 9000 640x360 30      # 给 Qt 端
#       bash _push_run.sh board_start_cam.sh 9000 640x360 30 1    # 带框，给 VLC
#
# ⚠️ **尺寸必须是 640x360，不要贪 720p。** 实测板子→PC 这条 WiFi 原始 TCP
#    只有 1.95 Mbps，720p 的流是 3.25 Mbps —— **超了**，PC 侧每秒丢 320+ 帧，
#    最后只能拉到 ~1 fps。640x360 是 1/4 的像素，约 0.8 Mbps，有充裕余量。
#    而且精度不掉：模型输入 640x640，720p 走 letterbox 缩 0.5 倍变 640x360、
#    360 走 1.0 倍还是 640x360 —— **两条路喂给模型的像素完全一样**
#    （见 rk-qt-monitor-design.md 的"前提②"）。所以降分辨率是白赚的。
set -uo pipefail

PORT="${1:-9000}"
SIZE="${2:-640x360}"
CAM_FPS="${3:-30}"
OVERLAY="${4:-${OVERLAY:-0}}"

W="${SIZE%x*}"
H="${SIZE#*x}"

# 摄像头节点交给程序自己挑。**不要写死 /dev/video0** —— 板子上 46 个
# /dev/video*，只有 video41/42 是这颗 USB 摄像头，其余是 RK3588 的 ISP 节点。
# 开错了报的是"格式不支持 / DQBUF 超时"，和真因（设备挑错了）完全对不上。
CAM_DEV="${CAM_DEV:-auto}"

# **必须钉死 MJPG。** 这颗摄像头 640x360 同时提供 YUYV 和 MJPG，
# 而 YUYV 是未压缩的：640*360*2*30 = 13.8 Mbps，USB2 根本喂不动，
# 表现是帧率掉到个位数。程序默认就是"优先 MJPG"，这里再钉一遍是为了
# 把这件事写进命令行，而不是靠一个藏在代码里的默认值。
CAM_FOURCC="${CAM_FOURCC:-MJPG}"

# 框烧不烧进输出画面。和夹具那套同理：Qt 端自己画框，板端再烧一遍就是两层。
OVERLAY_ARG=()
[ "$OVERLAY" = "1" ] || OVERLAY_ARG=(--no-overlay)

# 先停干净的旧实例。**相机这条尤其要紧**：V4L2 设备是独占的，
# 上一个进程还握着 /dev/video41 就起不来，而报出来的可能是
# "格式不支持"之类看着像硬件问题的错。
# ⚠️ 用 pkill -x 不用 pkill -f（-f 会匹配到远程 shell 自己的命令行）。
pkill -x apple_pipeline 2>/dev/null
pkill -x mediamtx 2>/dev/null
pkill -x gst-launch-1.0 2>/dev/null
for _ in $(seq 1 80); do
    ss -ltn | grep -qE ":(8554|$PORT)" || break
    sleep 0.25
done
# 进程没了，但驱动释放设备节点还要一下。**不等就开，会 EBUSY。**
sleep 1
rm -f /tmp/apple_board.fifo

cd /opt/apple_board || exit 1

start_stream() {
    rm -f /tmp/mediamtx.log /tmp/gst.log
    # 第一次跑相机要**先 --list-cameras 确认 MJPG 640x360 在支持列表里**，
    # 这里把结论直接打出来，省得回头再单独跑一遍。
    ./apple_pipeline --list-cameras 2>&1 | grep -E "video|640x360|能采集" | head -6

    # setsid 是必须的：ssh 会话结束时 sshd 会给会话进程组发 SIGTERM，
    # nohup 只忽略 SIGHUP、挡不住。见 apple_board/README §7。
    #
    # --max-frames 给一个大数 = 一直跑（客户端是要一直监控的，
    # 不是跑 30 秒就看完了）。
    setsid nohup /opt/apple_board/rtsp.sh run "$W" "$H" \
        /opt/apple_board/best_headcut_int8.rknn \
        --source v4l2 --device "$CAM_DEV" \
        --cam-size "${W}x${H}" --cam-fps "$CAM_FPS" --cam-fourcc "$CAM_FOURCC" \
        --device-auto-split \
        "${OVERLAY_ARG[@]}" \
        --max-frames 100000000 --meta-port "$PORT" --report-ms 5000 \
        >/tmp/qt_video_test.log 2>&1 </dev/null &
}

# 等到 8554 真的监听。**不能"睡 8 秒然后祈祷"** —— mediamtx 起不来是静默的，
# rtsp.sh 照样往下走，只有 8554 没有，表现是"连上了元数据但视频一帧都解不出来"，
# 看着像解码器坏了。见 qt_monitor/README §5.5。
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
wait_listen "$PORT" || echo "[WARN] $PORT 没起来"

# ⚠️ **还要等 gst 真的发布出去**，不能只等 8554 监听。mediamtx 在监听 ≠
#    path 'live' 存在 —— 要等推流端连上来才有。这一步漏掉的后果是脚本提前返回、
#    客户端抢在发布之前去连，吃一个 `404 Not Found`，日志里记成"重连 1 次"。
#    实测过：漏了这句就是 重连 1 次，加上就是 0 次（见 README 5.10，
#    那个查了很久的"每次重连 1 次"就是这些等待没做全）。
for _ in $(seq 1 60); do
    grep -q 'is publishing to path' /tmp/mediamtx.log 2>/dev/null && break
    sleep 0.25
done
sleep 1

# 等流水线把"帧来源"那行打出来 —— 那行里带着**摄像头实际协商到的格式和尺寸**。
for _ in $(seq 1 80); do
    grep -q '帧来源' /tmp/qt_video_test.log 2>/dev/null && break
    sleep 0.25
done

echo '---- 三个进程 ----'
for p in apple_pipeline mediamtx gst-launch-1.0; do
    printf '%-18s' "$p"
    pgrep -x "$p" >/dev/null && echo 有 || echo '没有!'
done
echo -n '8554 监听: '
wait_listen 8554 && echo 是 || echo '不是!'
echo -n "$PORT 监听: "
wait_listen "$PORT" && echo 是 || echo '不是!'

echo '---- 帧来源（**看这里的尺寸**）----'
SRC_LINE="$(grep -m1 '帧来源' /tmp/qt_video_test.log 2>/dev/null)"
echo "${SRC_LINE:-（没有这行：流水线没起来）}"
grep -m1 '帧去处' /tmp/qt_video_test.log 2>/dev/null
grep -m1 '>>> 检测结果通道' -A1 /tmp/qt_video_test.log 2>/dev/null

echo '---- mediamtx 尾部 ----'
tail -4 /tmp/mediamtx.log 2>/dev/null

# ⚠️ **尺寸对不上必须当场失败，不能往下走。**
#     gst 那头 rawvideoparse 的 caps 是按我们**要**的尺寸写死的，
#     摄像头**实际**给的尺寸要是被驱动改成了别的（这种情况真实存在：
#     请求的档位不在支持列表里，驱动会挑一个最近的），
#     解出来的不是报错，是**花屏或者斜着的画面** ——
#     人会去怀疑编码器、怀疑网络，而真因在这一行。
if [ -n "$SRC_LINE" ] && ! echo "$SRC_LINE" | grep -q "${W}x${H}"; then
    echo "[FAIL] 摄像头实际给的尺寸不是 ${W}x${H}，但 gst 按 ${W}x${H} 解 —— 画面会花。"
    echo "       先 ./apple_pipeline --list-cameras 看这颗摄像头支持哪些档。"
    exit 1
fi

if ! wait_listen 8554 || ! pgrep -x apple_pipeline >/dev/null; then
    echo '[FAIL] 板端没起干净，日志如下：'
    tail -25 /tmp/qt_video_test.log
    tail -15 /tmp/mediamtx.log
    exit 1
fi
echo "[OK] 板端就绪（相机 ${SIZE}@${CAM_FPS}，干净流给 Qt 端）"
