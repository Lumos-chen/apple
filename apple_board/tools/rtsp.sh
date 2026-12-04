#!/usr/bin/env bash
# RTSP 推流的一键准备与自检（**在板子上跑**）。
#
# 这条链路有四个东西，任何一环没装对都推不出去：
#     mediamtx（RTSP 服务端） ← rtspclientsink（gst 的推流端）
#         ← mpph264enc（H.264 硬编）← rawvideoparse（把裸像素当视频）
# 所以这个脚本的第一件事不是推流，而是**把四样一一报清楚**，
# 缺什么、怎么装，直接打出来。而不是等 gst 报一句
# "no element rtspclientsink" 让人去猜。
#
# 用法（板子上）：
#     rtsp.sh check                     只自检，不推流
#     rtsp.sh server                    起 mediamtx（前台，另一个终端）
#     rtsp.sh pipe 1280 720             起 gst 读端（前台，等 C++ 写 FIFO）
#     rtsp.sh run 1280 720 <模型> [源参数...]
#                                       一条龙：起 mediamtx + gst + 流水线
#
# 建议的手工顺序（出问题时好定位）：
#     终端1: rtsp.sh server
#     终端2: rtsp.sh pipe 1280 720
#     终端3: apple_pipeline --sink fifo --fifo-size 1280x720 ...
#     PC   : VLC 打开 rtsp://<板子IP>:8554/live
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"

# apple_pipeline 在哪儿？**两种布局都要能跑**：
#   板子上是**平铺**的（deploy.sh 把 tools/ 下的东西都放在 /opt/apple_board/ 根下，
#   run_board.sh 也是这个约定），源码树里则在 tools/ 下、二进制在 build-*/ 里。
# 写成"上一层"就会在板子上指到 /opt 去 —— 那种错在板子上才发现最费时间。
#
# ⚠️ 候选之间必须**真的试跑一下**，不能只看 [ -x ]。
#   build-board/ 里是交叉编译出来的 aarch64 二进制，在 x86_64 上可执行位为真、
#   一运行就 "Exec format error"（rc=126）。源码树里两个 build 目录都存在时，
#   按顺序挑会挑中那个跑不起来的，表现是 rtsp.sh 一个字符都打不出来，
#   而人会去怀疑 gst 或者 FIFO —— 真因只是挑错了二进制。
#   （板子上没有 build-* 目录，所以这条只在源码树里咬人。）
# 另外顺序把 build-host 放前面：能在本机跑起来的优先。
DEST=""
for d in "$HERE" "$HERE/../build-host" "$HERE/../build-board"; do
    if [ -x "$d/apple_pipeline" ] && "$d/apple_pipeline" --print-gst >/dev/null 2>&1; then
        DEST="$(cd "$d" && pwd)"
        break
    fi
done
if [ -z "$DEST" ]; then
    # 一个都跑不起来也照样往下走：check 子命令还要能报告"缺什么"，
    # 直接退出反而让人不知道哪里不对。只是 pipe/run 会明确报错。
    DEST="$HERE"
fi

FIFO="${APPLE_FIFO:-/tmp/apple_board.fifo}"
RTSP_URL="${APPLE_RTSP_URL:-rtsp://127.0.0.1:8554/live}"
PORT="${APPLE_RTSP_PORT:-8554}"

# apple_pipeline 会打印它自己那条 gst 命令（用 C++ 里的同一个函数生成）。
# 这样 shell 这边**不需要**再拼一遍 rawvideoparse 的 caps —— 两边各拼一份
# 迟早会漂移，而漂移的结果是花屏，不是报错。
pipeline_bin() { echo "$DEST/apple_pipeline"; }

gst_cmd_for() {   # gst_cmd_for <W> <H>
    local w="$1" h="$2"
    if [ -x "$(pipeline_bin)" ]; then
        "$(pipeline_bin)" --print-gst --fifo "$FIFO" --fifo-size "${w}x${h}"
    else
        echo ""
    fi
}

cmd_check() {
    local bad=0 cfg bin
    echo "== RTSP 链路自检 =="
    printf '%-28s' "板子"
    echo "$(uname -m)，$(nproc) 核，内核 $(uname -r)"

    printf '%-28s' "gst-launch-1.0"
    if command -v gst-launch-1.0 >/dev/null; then
        gst-launch-1.0 --version | head -1
    else
        echo "缺 → sudo apt install gstreamer1.0-tools"; bad=1
    fi

    # 四个元素缺一不可，逐个查（gst-inspect-1.0 是最快的查法）
    for el in mpph264enc h264parse rtspclientsink rawvideoparse; do
        printf '%-28s' "gst 元素 $el"
        if command -v gst-inspect-1.0 >/dev/null && gst-inspect-1.0 "$el" >/dev/null 2>&1; then
            echo "有"
        else
            case "$el" in
                rtspclientsink) echo "缺 → sudo apt install gstreamer1.0-rtsp"; bad=1 ;;
                mpph264enc)     echo "缺 → sudo apt install gstreamer1.0-rockchip1（MPP 硬编）"; bad=1 ;;
                *)              echo "缺 → sudo apt install gstreamer1.0-plugins-good"; bad=1 ;;
            esac
        fi
    done

    printf '%-28s' "mediamtx"
    if bin="$(mediamtx_bin)"; then
        echo "有（$bin）"
    else
        echo "没有 → 见下面说明"; bad=1
    fi

    # ⚠️ 这一项单列，因为它是**唯一一个"服务端看着正常但客户端连不上"的坑**：
    #    mediamtx 没有配置文件时照样启动、照样监听 8554，只有客户端连进来
    #    才报 path 'live' is not configured。只看"进程在不在"是查不出来的。
    printf '%-28s' "mediamtx.yml（live 路径）"
    if cfg="$(mediamtx_cfg)"; then
        if grep -qE '^[[:space:]]+live:' "$cfg"; then
            echo "有（$cfg）"
        else
            echo "有 $cfg，但**里面没有 live 路径** → 客户端会报 path 'live' is not configured"; bad=1
        fi
    else
        echo "没有 → mediamtx 会以空配置启动，live 路径不存在"; bad=1
    fi

    printf '%-28s' "librknnrt"
    grep -a -o 'librknnrt version: [^ ]*' /usr/lib/librknnrt.so 2>/dev/null | head -1 || echo "查不到"

    echo
    if [ "$bad" = 0 ]; then
        echo "[OK] RTSP 这条链路五样都齐了：mediamtx + 配置 + mpph264enc + "
        echo "     rtspclientsink + rawvideoparse。"
    else
        echo "[FAIL] 上面标了'缺'的先补上再回来。"
    fi

    # 只在真缺的时候才讲"怎么弄到 mediamtx"。已经有了还讲一遍，
    # 会让人以为自己漏装了什么。
    if [ -z "$(mediamtx_bin 2>/dev/null)" ] || [ -z "$(mediamtx_cfg 2>/dev/null)" ]; then
        echo
        echo "关于 mediamtx："
        echo "  RTSP 需要一个**服务端**，它不需要装任何依赖，就一个静态二进制："
        echo "     a) 板子上有网：直接拉（见 build_on_board.sh 里那条 curl 的写法）"
        echo "     b) 板子上没网：PC 上下好再 scp 到 $DEST/"
        echo "  ⚠️ 二进制和 mediamtx.yml **必须一起有**。少了 yml，mediamtx 照样"
        echo "     启动、照样监听 8554，但客户端连上就是 path 'live' is not configured。"
    fi

    echo
    echo "⚠️ PC 要能连上板子才能用 VLC 拉流："
    echo "   板子 IP: $(ip -4 addr show scope global 2>/dev/null | grep -o 'inet [0-9.]*' | head -1 | cut -d' ' -f2)"
    echo "   先在同一台 PC 上 ping 一下这个地址。板子现在在手机热点网段，PC 也得在同一个热点上。"
    return "$bad"
}

# mediamtx 的配置文件在哪儿？**必须找到，而且必须显式传给它。**
#
# ⚠️ 不传的后果很隐蔽：mediamtx 只依次找 ./mediamtx.yml、
#    /usr/local/etc/、/usr/etc/、/etc/mediamtx/ —— 都不匹配时它**照样启动**，
#    只在日志里留一行 WAR，然后以空配置跑。客户端一连就报
#    "path 'live' is not configured"，而 gst 那边看到的是
#    "Got error response: 400 (Bad Request)"。报的是推流失败，
#    真因在服务端的路径配置上，中间隔了两层。踩过。
mediamtx_cfg() {
    local c
    for c in "$DEST/mediamtx.yml" "$HERE/mediamtx.yml" "$HERE/../tools/mediamtx.yml"; do
        if [ -f "$c" ]; then echo "$c"; return 0; fi
    done
    return 1
}

# mediamtx 二进制在哪儿？PATH 里优先，其次本目录（板上是平铺的）。
mediamtx_bin() {
    if command -v mediamtx >/dev/null 2>&1; then
        command -v mediamtx
    elif [ -x "$DEST/mediamtx" ]; then
        echo "$DEST/mediamtx"
    else
        return 1
    fi
}

cmd_server() {
    local bin
    if ! bin="$(mediamtx_bin)"; then
        echo "[FAIL] 没有 mediamtx。" >&2
        echo "       要么 scp 一个 aarch64 的 mediamtx 到 $DEST/，" >&2
        echo "       要么用 ffmpeg 当服务端（见 rtsp.sh 顶部注释）。" >&2
        return 1
    fi

    local cfg
    if ! cfg="$(mediamtx_cfg)"; then
        echo "[FAIL] 找不到 mediamtx.yml。" >&2
        echo "       没有它 mediamtx 会以空配置启动，客户端连上就是" >&2
        echo "       \"path 'live' is not configured\"。" >&2
        echo "       它应该在 $DEST/mediamtx.yml（由 deploy.sh / build_on_board.sh 推上来）。" >&2
        return 1
    fi
    echo "[OK] mediamtx 配置: $cfg"
    exec "$bin" "$cfg"
}

cmd_pipe() {
    # ⚠️ 不要用 ${1:?}：bash 遇到它是以**退出码 1** 结束的，
    # 而 1 在这套约定里是"环境有问题"（比如 gst 没装）。参数没给够是**用法错**，
    # 必须是 2 —— 上游脚本靠这个区分"我命令写错了"和"板子上缺东西"，
    # 混在一起就会把人往错的方向引（去装包，其实是少打了个参数）。
    if [ "$#" -lt 2 ]; then
        echo "[FAIL] pipe 要两个参数：宽 高" >&2
        echo "       例: $0 pipe 1280 720" >&2
        return 2
    fi
    local w="$1" h="$2"
    [ -p "$FIFO" ] || { mkfifo "$FIFO" && echo "[OK] 建了 $FIFO"; }
    local cmd
    cmd="$(gst_cmd_for "$w" "$h")"
    if [ -z "$cmd" ]; then
        echo "[FAIL] 拿不到 gst 命令（$DEST/apple_pipeline 不在？）" >&2
        return 1
    fi
    echo "== 起读端（会一直等 C++ 那边写进来）=="
    echo "$cmd"
    echo
    # 用 exec 让 gst 接管这个进程，Ctrl-C 直接停它，不留后台孤儿。
    exec $cmd
}

cmd_run() {
    if [ "$#" -lt 3 ]; then
        echo "[FAIL] run 至少要三个参数：宽 高 模型（后面可以跟流水线的其它参数）" >&2
        echo "       例: $0 run 1280 720 /opt/apple_board/best_fp16.rknn \\" >&2
        echo "               --source v4l2 --device /dev/video0" >&2
        return 2
    fi
    local w="$1" h="$2"
    shift 2
    local model="$1"; shift

    echo "== 1/3 起 mediamtx =="
    ( cmd_server >/tmp/mediamtx.log 2>&1 & echo $! > /tmp/mediamtx.pid )
    sleep 1

    echo "== 2/3 起 gst 读端 =="
    [ -p "$FIFO" ] || mkfifo "$FIFO"
    local cmd
    cmd="$(gst_cmd_for "$w" "$h")"
    echo "$cmd"
    ( $cmd >/tmp/gst.log 2>&1 & echo $! > /tmp/gst.pid )
    sleep 1

    echo "== 3/3 起流水线（Ctrl-C 停）=="
    echo "   VLC 拉: rtsp://<板子IP>:$PORT/live"
    "$(pipeline_bin)" --model "$model" --sink fifo --fifo "$FIFO" \
        --fifo-size "${w}x${h}" "$@"
    local rc=$?

    echo
    echo "== 收尾 =="
    kill "$(cat /tmp/gst.pid 2>/dev/null)" 2>/dev/null && echo "  已停 gst"
    kill "$(cat /tmp/mediamtx.pid 2>/dev/null)" 2>/dev/null && echo "  已停 mediamtx"
    echo "  gst 日志尾部（有错就在这儿）:"
    tail -5 /tmp/gst.log 2>/dev/null | sed 's/^/    /'
    return "$rc"
}

case "${1:-}" in
    check)  cmd_check ;;
    server) shift; cmd_server "$@" ;;
    pipe)   shift; cmd_pipe "$@" ;;
    run)    shift; cmd_run "$@" ;;
    *)
        echo "用法: $0 check|server|pipe <W> <H>|run <W> <H> <模型> [参数...]" >&2
        echo "  check            自检：gst 元素/mediamtx/版本，缺什么怎么装" >&2
        echo "  server           前台起 mediamtx" >&2
        echo "  pipe W H         前台起 gst 读端（等 C++ 写 FIFO）" >&2
        echo "  run W H 模型 ... 一条龙（后台起服务端+读端，前台跑流水线）" >&2
        exit 2
        ;;
esac
