#!/usr/bin/env bash
# 从板子上把交叉编译需要的头文件和库拉回来，搭出一个最小 aarch64 sysroot。
#
# 为什么从板子拉而不是从网上下：
#   转换工具 → 模型 → 板端 librknnrt.so 三者有硬规则「运行时版本 ≥ 模型版本」。
#   直接拿板子自己的 .so，版本天然对齐，不可能搭错。
#
# 为什么 sysroot 这么小（只有十几个文件）：
#   本工程刻意不用 OpenCV / RGA / FFmpeg，所以不需要它们的整套 -dev 和传递依赖。
#   哪天要引入它们，这个脚本就得重写成 apt-get download + dpkg-deb -x 那一套。
#
# ⚠️ 为什么要用 tar 管道而不是一条条 scp：
#   这块板子走 WiFi，每次新建 SSH 连接要 ~9 秒（是握手开销，不是带宽 ——
#   一个 4.5KB 的头文件也要 8.8 秒）。十几条 scp 就是三分钟起步。
#   这里从头到尾只建 **一条** 连接：版本号用 stderr 捎回来，不另开一条。
#
# 连不上板子？先看 tools/board_env.sh 顶部的说明 —— 从 WSL 里不能用
# `ssh rk3588` 那个别名（它只写在 Windows 的 ssh config 里）。
#
# 用法：bash tools/fetch_sysroot.sh [地址或 user@地址，覆盖默认值]

set -uo pipefail

HERE="$(cd "$(dirname "$0")" && pwd)"
ROOT="$(dirname "$HERE")"
SYS="$ROOT/third_party/sysroot"

# shellcheck source=./board_env.sh
. "$HERE/board_env.sh"

# 位置参数直接覆盖地址（用 IP 或 user@ip，别用 Windows 的别名）
if [ $# -ge 1 ] && [ -n "${1:-}" ]; then
    _last=$((${#BOARD_SSH[@]} - 1))
    BOARD_SSH=("${BOARD_SSH[@]:0:$_last}" "$1")
    BOARD_DESC="$1"
fi

board_check || exit 1

# 保持板子上的原始目录结构（usr/lib/... usr/include/...），
# 这样 CMake 里只要把 $SYS/usr/include 和 $SYS/usr/lib 加进搜索路径就行，
# 不会和交叉编译器自带的 glibc sysroot 搅在一起。
mkdir -p "$SYS"

# 要从板子上拿的文件（绝对路径）
#
# ⚠️ jconfig.h 在 **multiarch 目录**（/usr/include/aarch64-linux-gnu/）里，
#   不在 /usr/include/ 下。Debian 系把它们按架构分开放，所以交叉编译时
#   除了 $SYS/usr/include 还要把 $SYS/usr/include/aarch64-linux-gnu 也加进
#   搜索路径（CMakeLists.txt 里已经加了）。按 /usr/include/jconfig.h 去找
#   会永远 MISS，而报错要到交叉编译时才会以 "jconfig.h: No such file" 的
#   形式冒出来 —— 那时已经离原因很远了。
FILES="
/usr/lib/librknnrt.so
/usr/lib/aarch64-linux-gnu/librockchip_mpp.so.0
/usr/include/rockchip/rk_mpi.h
/usr/include/rockchip/rk_mpi_cmd.h
/usr/include/rockchip/mpp_frame.h
/usr/include/rockchip/mpp_buffer.h
/usr/include/rockchip/mpp_err.h
/usr/include/rockchip/mpp_task.h
/usr/include/rockchip/mpp_meta.h
/usr/include/rockchip/mpp_packet.h
/usr/include/rockchip/mpp_log.h
/usr/include/rockchip/mpp_rc_api.h
/usr/include/rockchip/mpp_rc_defs.h
/usr/include/linux/videodev2.h
/usr/include/jpeglib.h
/usr/include/jmorecfg.h
/usr/include/jerror.h
/usr/include/aarch64-linux-gnu/jconfig.h
/usr/lib/aarch64-linux-gnu/libjpeg.so
/usr/lib/aarch64-linux-gnu/libjpeg.so.8
/usr/lib/aarch64-linux-gnu/libjpeg.so.8.2.2
"
LIST="$(echo $FILES)"

echo "=== sysroot <- $BOARD_DESC ==="
echo

# 一条 SSH 干完两件事：
#   1) 版本号 -> **stderr**，带 [VER] 前缀
#   2) 存在的文件列给 tar -> **stdout**，本地解开
# 版本号必须走 stderr：stdout 整条都是 tar 流，往里写一个字就把包搞坏了
# （tar 会报 "unexpected EOF" 或者更糟 —— 静默解开一个残包）。
#
# ⚠️ "哪些文件缺了"**不**从远端 stderr 拿，而是解开之后在本地对着 $FILES 数。
#   一开始是在远端 `echo '[MISS] ...' >&2` 的，实测被截断成 `[MISS] /usr/inc`
#   —— 5 个缺失只报出来 3 个，还有一个是半截路径。ssh 把两条流复用在一个
#   channel 上，会话收尾时远端 stderr 会丢尾巴。文件列表本来就是确定性的，
#   本地数一遍既准确又不用管道，没有理由相信一个会丢字的通道。
ERRLOG="$(mktemp)"
trap 'rm -f "$ERRLOG"' EXIT

"${BOARD_SSH[@]}" "
    grep -a -o 'librknnrt version: [^ ]*' /usr/lib/librknnrt.so 2>/dev/null \
        | head -1 | sed 's/^/[VER] /' >&2 || true
    cd /
    for f in $LIST; do
        [ -e \"\$f\" ] && echo \"\${f#/}\"
    done | tar -cf - -T - 2>/dev/null
" 2>"$ERRLOG" | tar -C "$SYS" -xf -

echo "=== 缺失的（板子上没有）==="
MISSING=""
for f in $LIST; do
    [ -e "$SYS/${f#/}" ] || MISSING="$MISSING $f"
done
if [ -n "$MISSING" ]; then
    for f in $MISSING; do echo "  [MISS] $f"; done
else
    echo "（无，全拿到了）"
fi

# ⚠️ **悬空符号链接**必须单独查。
#    `[ -e ... ]` 对悬空链接返回假，所以上面那个 MISSING 循环**查不出**
#    这种情况：文件"在"（作为链接），但它指向的目标没拉下来。
#    板上的 /usr/lib/aarch64-linux-gnu/libjpeg.so 是个链接 → libjpeg.so.8，
#    只拉链接本身就会得到一个指向不存在文件的名字，而 CMake 的 find_library
#    拿到它会当作"找不到库"，报的却是"sysroot 里没有 libjpeg.so" ——
#    看着像没拉，其实拉了个空壳。踩过。
echo
echo "=== 悬空符号链接（拉了链接但没拉目标）==="
DANGLING=""
for l in $(find "$SYS" -type l 2>/dev/null); do
    if [ ! -e "$l" ]; then
        echo "  [DANGLING] ${l#$SYS/} -> $(readlink "$l")"
        DANGLING="$DANGLING $l"
    fi
done
if [ -z "$DANGLING" ]; then echo "（无）"; fi

echo
echo "=== 本地结果 ==="
find "$SYS" -type f -printf '%10s  %p\n' 2>/dev/null | sed "s|$SYS/||" | sort -k2

[ -f "$SYS/usr/lib/librknnrt.so" ] && chmod 755 "$SYS/usr/lib/librknnrt.so"

echo
echo "=== 板端 RKNN 版本（必须满足：运行时 ≥ 模型，模型是 1.5.2 转的）==="
grep -a '^\[VER\]' "$ERRLOG" | sed 's/^\[VER\] //' || echo "（没取到）"

echo
if [ -n "$DANGLING" ]; then
    cat <<EOF
=== 下一步 ===
有悬空符号链接 —— 链接拉下来了但目标没有。板子上确认一下这几个文件在不在：
    ssh $BOARD_DESC 'ls -l /usr/lib/aarch64-linux-gnu/libjpeg.so*'
如果 libjpeg.so.8 / libjpeg.so.8.2.2 存在，把它们补进本脚本的 FILES 列表。
EOF
elif [ -n "$MISSING" ]; then
    cat <<EOF
=== 下一步 ===
上面带 [MISS] 的板上没装。libjpeg 那几个是 MJPG 解码要用的（M3 摄像头才需要，
M1 的离线对拍用不到），板上装一下再重跑本脚本：
    ssh $BOARD_DESC 'apt-get install -y libjpeg-turbo8-dev'
EOF
else
    echo "=== sysroot 齐了，可以跑 tools/build_board.sh ==="
fi
