#!/usr/bin/env bash
# 在 WSL 里装 aarch64 交叉编译器（交叉编译那条路的前置）。
#
# **密码从 stdin 读**，不写进任何文件、也不留在命令行里：
#     echo '你的密码' | tools/install_cross_toolchain.sh
#
# 为什么要有这个脚本而不是直接敲 apt：wsl.exe 会把复合内联命令里的
# shell 变量和 $? 吃掉（踩过好几次），所以凡是带逻辑的都写成文件再跑。
set -uo pipefail

if [ "$(id -u)" = 0 ]; then
    SUDO=""
else
    SUDO="sudo -S -p ''"   # -S 从 stdin 读密码；-p '' 去掉提示串
fi

echo "== 装 g++-aarch64-linux-gnu =="
# shellcheck disable=SC2086
$SUDO apt-get install -y g++-aarch64-linux-gnu
rc=$?

echo ""
echo "== 验证 =="
if command -v aarch64-linux-gnu-g++ >/dev/null 2>&1; then
    aarch64-linux-gnu-g++ --version | head -1
    echo "[OK] 交叉编译器就位"
else
    echo "[FAIL] 还是没有 aarch64-linux-gnu-g++（apt 退出码 $rc）"
    exit 1
fi
