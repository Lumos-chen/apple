#!/usr/bin/env bash
# 编 qt_monitor。从 WSL 里跑。
#
#   bash build.sh          # 编译 + 跑测试
#   bash build.sh clean    # 从头重编
set -euo pipefail

HERE="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd)"
BUILD="$HERE/build"

if [ "${1:-}" = "clean" ]; then
    rm -rf "$BUILD"
fi

cmake -S "$HERE" -B "$BUILD" -G Ninja -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" -j"$(nproc)"

echo
echo "================ 测试 ================"
cd "$BUILD" && ctest --output-on-failure
