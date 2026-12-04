#!/usr/bin/env bash
# CLI 冒烟测试：把 apple_pipeline 里"参数解析 + 早退路径"这几条走一遍。
#
# 为什么要有这个：这些路径**不经过推理**，所以它们坏了在正常跑的时候
# 完全看不出来 —— 只有真正输错参数的那一刻才会发现报错信息是错的或者
# 干脆静默接受了错值。用脚本钉住比每次手敲一遍可靠。
#
# 判据是**退出码**，不是输出文字。退出码是给脚本用的契约：
# 2 = 参数错误（用法问题），1 = 运行失败（环境问题），0 = 成功。
# 上游脚本（deploy.sh / run_board.sh）靠这个区分"我参数给错了"和
# "板子上出事了"，所以不能含糊。
set -uo pipefail

BIN="${1:-./apple_pipeline}"
fails=0
total=0

# run_in <可接受的退出码，用 | 分隔> <说明> <参数...>
run_in() {
    local want="$1" desc="$2"
    shift 2
    total=$((total + 1))
    local out got
    out="$("$BIN" "$@" 2>&1)"
    got=$?
    # 用 case 匹配而不是字符串相等：有些用例**本来就应该**接受多个答案
    # （见下面的 --list-cameras）。
    case "|$want|" in
        *"|$got|"*)
            printf '  [ ok ] %-34s 退出码 %s\n' "$desc" "$got"
            ;;
        *)
            fails=$((fails + 1))
            printf '  [FAIL] %-34s 期望退出码 %s，实际 %s\n' "$desc" "$want" "$got"
            printf '%s\n' "$out" | sed 's/^/         | /'
            ;;
    esac
}

run() { run_in "$1" "$2" "${@:3}"; }

echo "apple_pipeline CLI 冒烟（$BIN）"

# --list-cameras：**这个用例的期望值取决于机器上有没有摄像头**，所以 0 和 1 都接受。
#   0 = 列出来了；1 = 一台能采集的都没有。两个都是"程序正确工作"，区别只在环境。
#   这里刻意不断言具体是哪个 —— 同一份测试要在 WSL（没有 /dev/video*）和板子
#   （插着摄像头）上都跑得过。真正会在这里暴露的 bug 是**其它退出码**：
#   崩了（139）、或者 2（把环境问题当成了用法问题）。
run_in "0|1" "--list-cameras（有/没有摄像头都算对）" --list-cameras

# 参数错误一律 2，且在**打开模型之前**就报错退出：
# 别让"参数写错了"变成"跑了一半才炸"。
run 2 "--cam-size 少了 x"        --model /dev/null --source v4l2 --cam-size 1280
run 2 "--fifo-format 不认识"     --model /dev/null --source-dir /tmp --sink fifo --fifo-format yuv420
run 2 "--source 不认识"          --model /dev/null --source rtsp --source-dir /tmp
run 2 "--sink 不认识"            --model /dev/null --source-dir /tmp --sink rtsp
run 2 "--source file 缺目录"     --model /dev/null
run 2 "未知参数"                 --model /dev/null --source-dir /tmp --wat
run 2 "--model 后面缺参数"       --model
run 2 "--cam-buffers 1（不够排队）" --model /dev/null --source v4l2 --cam-buffers 1
run 2 "--cam-fps 0"              --model /dev/null --source v4l2 --cam-fps 0

# 不存在的设备节点：这是**环境**问题（1），不是用法问题（2），也不是崩溃（139）。
# 这一条很关键 —— 板子上摄像头没插好时用户看到的就是它，
# 必须是一句人话而不是段错误。
run 1 "设备节点不存在"           --model /dev/null --source v4l2 --device /dev/video99

# -h / --help 是成功路径，退出码 0
run 0 "--help"                   --help

printf '\n========== %d/%d 通过 ==========\n' "$((total - fails))" "$total"
[ "$fails" = 0 ]
