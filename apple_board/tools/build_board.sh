#!/usr/bin/env bash
# 编 aarch64 的 RKNN 版。
#
# 默认走交叉编译（WSL 的 aarch64-linux-gnu-g++ + third_party/sysroot）。
# --native 换到板子上原生编 —— 两条路产物等价，只是链接的库来源不同：
#   交叉：find_library 从 third_party/sysroot/usr/lib 取 librknnrt.so
#   原生：从板子的 /usr/lib 取（版本天然对，不会错配）
# 交叉编译卡住超过半小时就直接换 --native，别硬耗。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
MODE="${1:-cross}"

if [ "$MODE" = "--native" ] || [ "$MODE" = "native" ]; then
    BUILD="$ROOT/build-board-native"
    echo "== 板端原生编译（在板子上跑，用板子自己的 /usr）=="
    cmake -S "$ROOT" -B "$BUILD" \
        -DAPPLE_BACKEND=rknn \
        -DAPPLE_NATIVE=ON \
        -DCMAKE_BUILD_TYPE=Release
else
    BUILD="$ROOT/build-board"
    if ! command -v aarch64-linux-gnu-g++ >/dev/null 2>&1; then
        echo "[FAIL] 没有 aarch64-linux-gnu-g++。先装（需要你的密码）：" >&2
        echo "       sudo apt install g++-aarch64-linux-gnu" >&2
        echo "       或者在板子上跑本脚本 --native" >&2
        exit 1
    fi
    echo "== 交叉编译 aarch64 =="
    cmake -S "$ROOT" -B "$BUILD" \
        -DAPPLE_BACKEND=rknn \
        -DCMAKE_TOOLCHAIN_FILE="$ROOT/cmake/aarch64-toolchain.cmake" \
        -DCMAKE_BUILD_TYPE=Release
fi

cmake --build "$BUILD" -j"$(nproc)"

echo ""
file "$BUILD/apple_bench" 2>/dev/null || true
echo "[OK] $BUILD/apple_bench"
