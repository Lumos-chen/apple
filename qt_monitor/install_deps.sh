#!/usr/bin/env bash
# qt_monitor 的系统依赖。装过一次就不用再跑。
#
# 分两组，**两组都需要**：
#
#   ① 编译期：qt6-base-dev 的 Qt6Widgets 依赖 WrapOpenGL，
#      而它来自 libgl-dev / libopengl-dev。这两个是 qt6-base-dev 的
#      Recommends —— 用 `apt install --no-install-recommends` 装 Qt 的时候
#      不会被带上，现象是 cmake 报
#      "Qt6Gui could not be found because dependency WrapOpenGL could not be found"
#      （不是 Qt 没装，是它的一个依赖缺了）。
#
#   ② 运行期：Qt 的 xcb 平台插件是**运行时动态加载**的，缺哪个 .so 就在
#      启动时报 "Could not load the Qt platform plugin xcb"，
#      而在 cmake/编译期一声不吭。所以编译过了不等于跑得起来。
set -uo pipefail

export DEBIAN_FRONTEND=noninteractive
echo '123456' | sudo -S -p '' apt-get update -qq 2>&1 | tail -2

echo "=== 编译期依赖 ==="
echo '123456' | sudo -S -p '' apt-get install -y --no-install-recommends \
    libgl-dev libopengl-dev libglx-dev 2>&1 | tail -6

echo
echo "=== 运行期依赖（xcb 平台插件）==="
echo '123456' | sudo -S -p '' apt-get install -y --no-install-recommends \
    libxcb-icccm4 libxcb-image0 libxcb-keysyms1 libxcb-randr0 \
    libxcb-render-util0 libxcb-shape0 libxcb-xinerama0 libxcb-xkb1 \
    libxkbcommon-x11-0 libgl1-mesa-dri 2>&1 | tail -6

echo
echo "=== 检查 ==="
for p in libgl-dev libopengl-dev libxcb-xinerama0 libxkbcommon-x11-0; do
    printf '  %-22s %s\n' "$p" "$(dpkg -s "$p" 2>/dev/null | awk '/^Status/{print $3}')"
done
echo "=== 完成 ==="
