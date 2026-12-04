#!/usr/bin/env bash
# 把板端要用的东西一次性推上去。
#
# ⚠️ 为什么是"一次性"：板子在 WiFi 上，**每建一条 ssh 连接要 ~8.8 秒**
#    （实测：传一个 4.5 KB 的头文件也要 8.8 秒 —— 是握手开销，不是带宽）。
#    所以二三十次 scp 被压成 **一条** ssh：先 tar 过去解开，接着在**同一条
#    连接里**继续 chmod/chown/ls —— tar 的 stdin 用完就完了，后面几条命令
#    不需要 stdin。改文件权限这点小事再开一条连接纯属白扔 9 秒。
#    要加文件就往 STAGE 里放，别再另起连接。
#
# 做法：先在 /tmp 攒一个 staging 目录，内容就是板端 /opt/apple_board 的样子，
# 然后整包 tar 过去解。这样"推什么"一眼能从 staging 的布局看出来，
# 也不用跟 tar 的多个 -C 和缺文件时的报错打交道。
#
# 连不上板子？先看 tools/board_env.sh 顶部的说明 —— 从 WSL 里不能用
# `ssh rk3588` 那个别名（它只写在 Windows 的 ssh config 里）。
#
# 用法：
#     tools/deploy.sh              # 全量
#     tools/deploy.sh 5            # 只推 manifest 里前 5 张（省 WiFi 时间）
# 换地址：APPLE_BOARD_IP=192.168.1.50 tools/deploy.sh
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
DEST="${APPLE_BOARD_DEST:-/opt/apple_board}"
LIMIT="${1:-0}"

# shellcheck source=./board_env.sh
. "$ROOT/tools/board_env.sh"
board_check

BUILD="$ROOT/build-board"
BIN="$BUILD/apple_bench"
# 流水线是**可选**的：只想跑对拍（apple_bench）的时候不必先把它编出来。
# 有就带上，没有就跳过并说一声 —— 不因为一个可选件把整个部署卡住。
PIPE="$BUILD/apple_pipeline"
DATA="$ROOT/tests/data"
MODEL="${APPLE_MODEL:-$ROOT/models/best_fp16.rknn}"
MANIFEST="$DATA/manifest.txt"

for f in "$BIN" "$MODEL" "$MANIFEST"; do
    if [ ! -e "$f" ]; then
        echo "[FAIL] 缺 $f" >&2
        case "$f" in
            "$BIN")      echo "       先跑 tools/build_board.sh" >&2 ;;
            "$MANIFEST") echo "       先跑 tools/dump_raw.py（在 WSL 的 apple 环境里）" >&2 ;;
            *)           echo "       检查 \$APPLE_MODEL 或 models/ 目录" >&2 ;;
        esac
        exit 1
    fi
done

STAGE="$(mktemp -d)"
trap 'rm -rf "$STAGE"' EXIT
mkdir -p "$STAGE/data/lb" "$STAGE/data/orig"

cp "$BIN" "$STAGE/apple_bench"
if [ -x "$PIPE" ]; then
    cp "$PIPE" "$STAGE/apple_pipeline"
else
    echo "[WARN] 没有 $PIPE，这次不推流水线（只推对拍工具）" >&2
    echo "       要摄像头/推流就先跑 tools/build_board.sh" >&2
fi
cp "$MODEL" "$STAGE/$(basename "$MODEL")"
cp "$ROOT/tools/compare.py" "$STAGE/compare.py"
[ -f "$ROOT/tools/run_board.sh" ] && cp "$ROOT/tools/run_board.sh" "$STAGE/run_board.sh"
[ -f "$ROOT/tools/rtsp.sh" ] && cp "$ROOT/tools/rtsp.sh" "$STAGE/rtsp.sh"
# mediamtx 是可选的外部二进制（不随本仓库走版本管理）。
# 有就顺路带上去 —— 板子上没网的时候，这是唯一能拿到它的途径。
for m in "$ROOT/third_party/mediamtx" "$ROOT/tools/mediamtx"; do
    if [ -x "$m" ]; then cp "$m" "$STAGE/mediamtx"; echo "带上 mediamtx（$m）"; break; fi
done
# mediamtx 的配置**必须一起带**，而且必须由 rtsp.sh 显式把路径传给它。
# 少了这个文件，mediamtx 会以空配置启动，客户端一连就报
# "path 'live' is not configured"（详见 tools/mediamtx.yml 顶部的说明）。
if [ -f "$ROOT/tools/mediamtx.yml" ]; then
    cp "$ROOT/tools/mediamtx.yml" "$STAGE/mediamtx.yml"
fi

cp "$MANIFEST" "$STAGE/data/manifest.txt"
[ -f "$DATA/manifest.json" ] && cp "$DATA/manifest.json" "$STAGE/data/manifest.json"

# 挑样本。用 if 而不是 `[ ... ] && break` —— 后者在条件为假时整个列表返回 1，
# 配上 set -e 会直接退出，是个很隐蔽的坑。
n=0
total=0
while IFS= read -r stem; do
    total=$((total + 1))
    [ -z "$stem" ] && continue
    if [ "$LIMIT" -gt 0 ] && [ "$n" -ge "$LIMIT" ]; then
        break
    fi
    cp "$DATA/lb/$stem.raw" "$STAGE/data/lb/" 2>/dev/null || echo "[WARN] 缺 lb/$stem.raw"
    cp "$DATA/orig/$stem.raw" "$STAGE/data/orig/" 2>/dev/null || echo "[WARN] 缺 orig/$stem.raw"
    n=$((n + 1))
done < <(grep -v '^#' "$MANIFEST" | cut -f1)

echo "板子      : $BOARD_DESC"
echo "样本      : $n / $total"
echo "打包大小  : $(du -sh "$STAGE" | cut -f1)"
echo ""

# 一条连接：解包 -> 权限 -> 属主 -> 列目录。
# 板子上 ssh 进来是 root（home 是 /root），推过去的文件属主会是 root，
# 所以统一 chown 成 ubuntu。
tar -cf - -C "$STAGE" . | "${BOARD_SSH[@]}" "
    set -e
    mkdir -p '$DEST'
    tar -xf - -C '$DEST'
    chmod +x '$DEST/apple_bench' '$DEST/compare.py' 2>/dev/null || true
    chmod +x '$DEST/apple_pipeline' 2>/dev/null || true
    chmod +x '$DEST/run_board.sh' '$DEST/rtsp.sh' 2>/dev/null || true
    chown -R ubuntu:ubuntu '$DEST' 2>/dev/null || true
    echo '--- $DEST ---'
    ls -la '$DEST'
    echo '--- data ---'
    ls '$DEST/data'
    du -sh '$DEST' 2>/dev/null
"

echo ""
echo "[OK] 推完了。板子上跑："
echo "     ssh $BOARD_DESC '$DEST/run_board.sh'                 # 对拍/基准"
echo "     ssh $BOARD_DESC '$DEST/apple_pipeline --list-cameras' # 先看摄像头支不支持 MJPG"
echo "     ssh $BOARD_DESC '$DEST/rtsp.sh check'                 # RTSP 链路自检"
