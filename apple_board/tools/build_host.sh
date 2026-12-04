#!/usr/bin/env bash
# 在 WSL 里编 x86_64 的 ONNX 版，当"参考实现"用。
#
# 这个产物和板端的 RKNN 版**共享 letterbox.cpp / postprocess.cpp 和 apple_bench.cpp**，
# 只有 IBackend 的实现不同。所以两端检测结果对得上，就说明前后处理是等价的，
# 剩下的差异只可能来自量化 —— 这正是要做对拍的原因。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="$ROOT/build-host"

cmake -S "$ROOT" -B "$BUILD" \
    -DAPPLE_BACKEND=onnx \
    -DCMAKE_BUILD_TYPE=Release
cmake --build "$BUILD" -j"$(nproc)"

echo ""
echo "[OK] $BUILD/apple_bench"
echo "     跑对拍（--pre lb 隔离 letterbox）："
echo "     $BUILD/apple_bench --model \"$ROOT/models/best_opset12.onnx\" \\"
echo "         --data \"$ROOT/tests/data\" --pre lb --repeat 3 --out /tmp/onnx.tsv"
