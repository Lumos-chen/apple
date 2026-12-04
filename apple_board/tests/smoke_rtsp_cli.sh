#!/usr/bin/env bash
# tools/rtsp.sh 的退出码约定。**写进文件而不是在命令行里判 $?** ——
# 通过 wsl.exe 传内联脚本时 $? 会被吃掉（一直读到 0），那种"测出来全对"
# 比不测还危险。放进脚本文件里跑就没有这个问题。
#
# 约定：
#   0 = 自检通过 / 子命令成功
#   1 = 自检发现缺件（环境问题）
#   2 = 用法错（子命令不认、参数没给够）
set -uo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
RTSP="$(cd "$HERE/.." && pwd)/tools/rtsp.sh"

fails=0
total=0
expect() {   # expect <期望码> <说明> <参数...>
    local want="$1" desc="$2"; shift 2
    total=$((total + 1))
    "$RTSP" "$@" >/dev/null 2>&1
    local got=$?
    if [ "$got" = "$want" ]; then
        printf '  [ ok ] %-30s 退出码 %s\n' "$desc" "$got"
    else
        fails=$((fails + 1))
        printf '  [FAIL] %-30s 期望 %s，实际 %s\n' "$desc" "$want" "$got"
    fi
}

echo "rtsp.sh 退出码冒烟"

expect 2 "不认的子命令"        bogus-mode
expect 2 "没有参数"            ""
expect 2 "pipe 缺 H"           pipe 1280
expect 2 "run 缺模型"          run 1280 720

# check 的期望值是**看机器**的：gst 齐了就 0，缺件就 1。
# 两个都算"程序正确" —— 这里刻意不断言具体哪个，否则同一个测试
# 在 WSL（没装 gst）和板子（装齐了）上就不能都过。
"$RTSP" check >/dev/null 2>&1
got=$?
total=$((total + 1))
case "$got" in
    0) printf '  [ ok ] %-30s 退出码 0（gst 齐了）\n' "check" ;;
    1) printf '  [ ok ] %-30s 退出码 1（缺件，已提示怎么装）\n' "check" ;;
    *) fails=$((fails + 1)); printf '  [FAIL] %-30s 期望 0 或 1，实际 %s\n' "check" "$got" ;;
esac

printf '\n========== %d/%d 通过 ==========\n' "$((total - fails))" "$total"
[ "$fails" = 0 ]
