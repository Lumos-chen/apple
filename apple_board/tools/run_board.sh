#!/usr/bin/env bash
# 板端一键跑：基准测试 + 对拍。
#
# 板子上没有 numpy/cv2，所以对拍用的是 tools/compare.py（纯标准库）。
# 这条路是刻意选的：**板端自己就能判对错**，不用把结果传回 PC 才知道过没过。
#
# 用法（在板子上）：
#     /opt/apple_board/run_board.sh              # 默认：--pre lb 跑 3 遍 + 对拍
#     /opt/apple_board/run_board.sh bench        # 只跑基准
#     /opt/apple_board/run_board.sh orig         # 走完整链路（含 C++ letterbox）
#     /opt/apple_board/run_board.sh cores        # 扫 1/2/3 核，看三核到底快不快
#     /opt/apple_board/run_board.sh cam          # 真摄像头计时（不出图）
#     /opt/apple_board/run_board.sh mjpeg        # 真摄像头 + 浏览器直看（零依赖）
#     /opt/apple_board/run_board.sh rtsp         # 真摄像头 + H.264 硬编 + RTSP
set -euo pipefail

DEST="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
DATA="$DEST/data"
# 默认模型：按字母序第一个 —— 也就是 **best_fp16.rknn**。
#
# ⚠️ 这里必须写 `${MODEL:-...}` 而不是 `MODEL=...`。
#    原来写的是后面那种（普通赋值），环境变量传进来会被**默默覆盖掉**：
#    `MODEL=/opt/apple_board/best_headcut_int8.rknn run_board.sh cam`
#    看起来生效了，实际跑的还是 fp16 —— 而 fp16 和 int8 的帧率差 2 倍多，
#    人会对着"int8 怎么没快"排查半天。默认值仍然保留，只是现在**可以被覆盖**。
MODEL="${MODEL:-$(ls "$DEST"/best_*.rknn 2>/dev/null | head -1)}"

if [ -z "$MODEL" ]; then
    echo "[FAIL] $DEST 下没有 best_*.rknn" >&2
    exit 1
fi

# 板子上 nproc 是 8（4 大核 + 4 小核），但推理钉在 NPU 上，跟 CPU 核数无关。
echo "== 环境 =="
echo "板子      : $(uname -m)  $(nproc) 核"
echo "内核      : $(uname -r)"
echo "模型      : $(basename "$MODEL") ($(stat -c%s "$MODEL") 字节)"
echo ""

MODE="${1:-all}"
KEY="${2:-rknn_fp16}"

# 摄像头设备：**默认 auto，不能写死 /dev/video0。**
#
# ⚠️ 板子上有 46 个 /dev/video*，只有 video41/42 是这颗 USB 摄像头，
#    其余全是 RK3588 自己的 ISP/MIPI 节点。实测：
#        /dev/video0  -> stream_cif_mipi_id0        （ISP 节点，不是摄像头）
#        /dev/video41 -> 1080P USB Camera           （真的那个）
#    原来默认写 /dev/video0，就是去开一个 ISP 节点 —— 报出来的错
#    （格式不支持 / DQBUF 超时）和真因（设备挑错了）完全对不上。
#    这类"提示和真因不匹配"的错最费时间，所以改成让 apple_pipeline 自己挑
#    （`--device auto`：只有一个候选就是它，多个就挑真支持 MJPG 的那个）。
CAM_DEV="${CAM_DEV:-auto}"

# 摄像头的默认档：**720p30 MJPG**。1080p 想要 30fps 必须 MJPG 且驱动真的支持，
# 先用 --list-cameras 确认；720p 是所有 USB2 摄像头都稳的档。
CAM_W="${CAM_W:-1280}"
CAM_H="${CAM_H:-720}"
CAM_FPS="${CAM_FPS:-30}"
CAM_SEC="${CAM_SEC:-30}"          # cam/mjpeg/rtsp 各跑多少秒
MJPEG_PORT="${MJPEG_PORT:-8080}"
CAM_EXTRA="${CAM_EXTRA:-}"

run_bench() {
    local pre="$1"; shift
    local out="/tmp/apple_${pre}_$(date +%s).tsv"
    echo "== apple_bench --pre $pre =="
    "$DEST/apple_bench" --model "$MODEL" --data "$DATA" --pre "$pre" \
        --repeat 3 --warmup 3 --out "$out" "$@"
    echo ""
    echo "== 对拍 --pre $pre =="
    python3 "$DEST/compare.py" --manifest "$DATA/manifest.json" --cpp "$out" --key "$KEY" || true
    echo ""
    echo "结果留在: $out"
}

case "$MODE" in
    bench)
        "$DEST/apple_bench" --model "$MODEL" --data "$DATA" --pre lb --repeat 3 --warmup 3
        ;;
    orig)
        run_bench orig
        ;;
    lb)
        run_bench lb
        ;;
    cores)
        # 三核对这个小模型不一定更快：调度开销可能盖过并行收益。
        # 这个子命令就是用来问一句"到底值不值"，而不是凭感觉设 3。
        for c in 1 2 3; do
            echo "===== NPU 核数 = $c ====="
            "$DEST/apple_bench" --model "$MODEL" --data "$DATA" --pre lb \
                --repeat 5 --warmup 3 --npu-cores "$c" 2>&1 | grep -E "infer|total|FPS|后端"
            echo ""
        done
        ;;
    cam)
        # 真摄像头跑一遍，不出图，只出各阶段耗时和端到端延迟。
        # **先 --list-cameras**：1080p 想要 30fps 必须确认驱动给了 MJPG，
        # 只给 YUYV 的话是 USB2 带宽不够，不是程序慢。
        "$DEST/apple_pipeline" --list-cameras || true
        echo ""
        echo "== 真摄像头计时（$CAM_W x $CAM_H @ ${CAM_FPS}fps，${CAM_SEC}s）=="
        # shellcheck disable=SC2086
        "$DEST/apple_pipeline" --model "$MODEL" --source v4l2 \
            --device "$CAM_DEV" --cam-size "${CAM_W}x${CAM_H}" --cam-fps "$CAM_FPS" \
            --max-frames "$((CAM_FPS * CAM_SEC))" --report-ms 1000 \
            --device-auto-split --sink null $CAM_EXTRA
        ;;
    mjpeg)
        # 摄像头 + MJPEG-over-HTTP：**不依赖任何外部程序**，浏览器直接看。
        # 这是验证"摄像头->推理->画框->网络"整条链路最快的一条路。
        echo "== 起 MJPEG（浏览器打开下面打印的地址；Ctrl-C 停）=="
        # shellcheck disable=SC2086
        "$DEST/apple_pipeline" --model "$MODEL" --source v4l2 \
            --device "$CAM_DEV" --cam-size "${CAM_W}x${CAM_H}" --cam-fps "$CAM_FPS" \
            --device-auto-split --sink mjpeg --mjpeg-port "$MJPEG_PORT" \
            --max-frames "$((CAM_FPS * CAM_SEC))" $CAM_EXTRA
        ;;
    rtsp)
        # 摄像头 + FIFO + gst 硬编 + RTSP。交给 rtsp.sh 一条龙。
        # 它会把 mediamtx 和 gst 起在后台、把流水线跑在前台，Ctrl-C 一起收掉。
        exec "$DEST/rtsp.sh" run "$CAM_W" "$CAM_H" "$MODEL" \
            --source v4l2 --device "$CAM_DEV" --cam-fps "$CAM_FPS" \
            --device-auto-split --max-frames "$((CAM_FPS * CAM_SEC))" $CAM_EXTRA
        ;;
    all|"")
        run_bench lb
        run_bench orig
        ;;
    *)
        echo "用法: $0 [all|bench|lb|orig|cores|cam|mjpeg|rtsp] [参考key]" >&2
        echo "  参考key: onnx | rknn_fp16 | rknn_int8 | rknn_int8_hyb_minimal | ..." >&2
        echo "" >&2
        echo "  摄像头相关（可用环境变量调）：" >&2
        echo "    CAM_DEV=$CAM_DEV  CAM_W=$CAM_W  CAM_H=$CAM_H  CAM_FPS=$CAM_FPS" >&2
        echo "    CAM_SEC=$CAM_SEC（跑多少秒）  MJPEG_PORT=$MJPEG_PORT" >&2
        echo "    CAM_EXTRA='...'（再塞别的 apple_pipeline 参数）" >&2
        exit 2
        ;;
esac
