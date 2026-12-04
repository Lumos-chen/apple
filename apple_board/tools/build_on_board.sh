#!/usr/bin/env bash
# 把源码推上板子，在**板子上**原生编 aarch64 的 RKNN 版，再跑起来。
#
# 为什么需要这条路（而不是只用 WSL 交叉编译）：
#   交叉编译要在 WSL 里装 g++-aarch64-linux-gnu，那一步要输密码；
#   而 ssh 上板是 root，板端 `apt install build-essential cmake` 不需要密码。
#   两条路的产物二进制**等价**（同一份源码，只是链接的库一个来自
#   third_party/sysroot、一个来自板子自己的 /usr）。
#   见 CMakeLists.txt 里的 APPLE_NATIVE 开关。
#
# ⚠️ 一条 ssh 连接 ~8.8 秒（WiFi 握手开销，不是带宽），所以这里
#    **只建一条连接**：打包 -> 解包 -> cmake -> make -> 归位，全在里面。
#    千万别写成"传一次、编一次、再查一次"。
#
# 用法：
#     tools/build_on_board.sh            # 推 5 张样本（够 bench 用，省 WiFi）
#     tools/build_on_board.sh 0          # 不推样本，只编
#     tools/build_on_board.sh 20         # 推全部 20 张（orig 每张 28 MB，很慢）
#     APPLE_BOARD_IP=192.168.1.50 tools/build_on_board.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="${APPLE_BOARD_DEST:-/opt/apple_board}"
LIMIT="${1:-5}"
SRC_DIR="$DEST/src"

# shellcheck source=./board_env.sh
. "$ROOT/tools/board_env.sh"
board_check

MODEL="${APPLE_MODEL:-$ROOT/models/best_fp16.rknn}"
DATA="$ROOT/tests/data"
MANIFEST="$DATA/manifest.txt"

[ -e "$MODEL" ] || { echo "[FAIL] 缺模型 $MODEL" >&2; exit 1; }

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT

# ---- 源码：只带编译真正需要的东西 ----
mkdir -p "$STAGE/src"
cp -r "$ROOT/include" "$ROOT/src" "$ROOT/cmake" "$STAGE/src/"
cp "$ROOT/CMakeLists.txt" "$STAGE/src/"
# native 模式不需要 sysroot（用板子的 /usr），但 rknn_api.h 还是要 ——
# 板子上没有这个头，只有运行时的 .so。头来自 SDK，不随板端 apt 走。
mkdir -p "$STAGE/src/third_party"
cp "$ROOT/third_party/rknn_api.h" "$STAGE/src/third_party/" 2>/dev/null \
    || echo "[WARN] 没有 third_party/rknn_api.h，编译八成会失败" >&2

# ---- 板端要用的脚本（平铺到 $DEST 根下，和 deploy.sh 的约定一致）----
# build_on_board.sh 原来只推源码+模型+样本，结果板子上没有 run_board.sh，
# 编完了却跑不起来 —— 装到一半的东西比没装更误导人。
for f in run_board.sh rtsp.sh compare.py mediamtx.yml; do
    if [ -f "$ROOT/tools/$f" ]; then cp "$ROOT/tools/$f" "$STAGE/$f"; fi
done

# ---- 模型 + 样本 ----
# 注意这里用 if 而不是 `[ -f x ] && cp`：后者在条件为假时整个列表返回 1，
# 配上 set -e 会直接退出 —— 文件"不在"反而变成了致命错误。
mkdir -p "$STAGE/data/lb" "$STAGE/data/orig"
cp "$MODEL" "$STAGE/$(basename "$MODEL")"
if [ -f "$MANIFEST" ]; then cp "$MANIFEST" "$STAGE/data/manifest.txt"; fi
if [ -f "$DATA/manifest.json" ]; then cp "$DATA/manifest.json" "$STAGE/data/manifest.json"; fi

# APPLE_SKIP_DATA=1 只推代码，不动 155 MB 的样本 —— 改代码重新编译时用，
# 不然每改一行都要重传一遍 WiFi。
n=0
if [ "${APPLE_SKIP_DATA:-0}" = "1" ]; then
    rm -rf "$STAGE/data"
    echo "[跳过] APPLE_SKIP_DATA=1，这次不动 data/（板上原有的会被保留）"
elif [ "$LIMIT" -gt 0 ] && [ -f "$MANIFEST" ]; then
    while IFS= read -r stem; do
        [ -z "$stem" ] && continue
        [ "$n" -ge "$LIMIT" ] && break
        cp "$DATA/lb/$stem.raw"   "$STAGE/data/lb/"   2>/dev/null || echo "[WARN] 缺 lb/$stem.raw" >&2
        cp "$DATA/orig/$stem.raw" "$STAGE/data/orig/" 2>/dev/null || echo "[WARN] 缺 orig/$stem.raw" >&2
        n=$((n + 1))
    done < <(grep -v '^#' "$MANIFEST" | cut -f1)
fi

echo "板子      : $BOARD_DESC"
echo "安装到    : $DEST"
echo "样本      : $n 张"
echo "打包大小  : $(du -sh "$STAGE" | cut -f1)"
echo ""

# ---- 一条连接干完所有事 ----
# ⚠️ 编译那两步**不能**写成 `cmake ... | tail -12`：管道的退出码是 tail 的，
#    永远是 0，配上 set -e 就变成一个"编挂了也报成功"的陷阱。
#    所以这里改成先重定向到日志文件、再 tail 出来、最后显式查退出码。
tar -cf - -C "$STAGE" . | "${BOARD_SSH[@]}" "
    set -e
    mkdir -p '$DEST'
    tar -xf - -C '$DEST'
    chmod +x '$DEST'/*.sh 2>/dev/null || true

    echo '===== 1/3 环境 ====='
    nproc; g++ --version | head -1; cmake --version | head -1
    echo

    echo '===== 2/3 cmake ====='
    cd '$SRC_DIR'
    if cmake -S . -B '$SRC_DIR/build' -DAPPLE_BACKEND=rknn -DAPPLE_NATIVE=ON \\
             -DAPPLE_BUILD_TESTS=OFF \\
             -DCMAKE_BUILD_TYPE=Release > /tmp/cmake.log 2>&1; then
        tail -12 /tmp/cmake.log
    else
        echo '[FAIL] cmake 配置失败，日志尾部：'
        tail -30 /tmp/cmake.log
        exit 1
    fi
    echo

    echo '===== 3/3 make ====='
    if cmake --build '$SRC_DIR/build' -j\"\$(nproc)\" > /tmp/make.log 2>&1; then
        tail -8 /tmp/make.log
        grep -ci warning /tmp/make.log | sed 's/^/warning 行数: /'
    else
        echo '[FAIL] 编译失败，日志尾部：'
        tail -40 /tmp/make.log
        exit 1
    fi
    echo

    # 二进制归位到 $DEST 根下：rtsp.sh / run_board.sh 都按"平铺"找它们。
    # ⚠️ 目标路径要写成 '$DEST'/\$b —— 不能写成 '$DEST/\$b'。
    #    后者在**单引号里**，远程 shell 不会展开 \$b，于是两个二进制
    #    都被拷到一个名字就叫 \$b 的文件里（后一个覆盖前一个），
    #    而 [OK] 那行还是照打不误，看着像成功了。踩过。
    #
    # ⚠️ 这段远程脚本整体包在双引号里，所以**注释里也不能出现裸的双引号** ——
    #    一个没转义的引号会提前结束字符串，后面的 \$b 就变成在本地展开，
    #    配上 set -u 直接报 b: unbound variable。踩过。
    for b in apple_bench apple_pipeline; do
        if [ -x \"$SRC_DIR/build/\$b\" ]; then
            cp \"$SRC_DIR/build/\$b\" '$DEST'/\$b
            chmod +x '$DEST'/\$b
            echo \"[OK] \$b -> $DEST/\$b\"
        else
            echo \"[FAIL] 没编出 \$b\"
        fi
    done
    # 清掉早期版本留下的、名字真叫 \$b 的垃圾文件（远程单引号里才是字面量）。
    rm -f '$DEST'/'\$b' 2>/dev/null || true
    chown -R ubuntu:ubuntu '$DEST' 2>/dev/null || true
    echo
    echo '===== 结果 ====='
    ls -la '$DEST' | head -15
    file '$DEST/apple_bench' 2>/dev/null || true
"

echo ""
echo "[OK] 编完了。板子上跑："
echo "     ssh $BOARD_DESC '$DEST/run_board.sh bench'"
echo "     ssh $BOARD_DESC '$DEST/apple_pipeline --list-cameras'"
