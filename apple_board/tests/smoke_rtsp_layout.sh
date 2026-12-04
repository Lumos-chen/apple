#!/usr/bin/env bash
# rtsp.sh 在**两种目录布局**下都要能找到 apple_pipeline：
#   源码树：tools/rtsp.sh + ../build-host/apple_pipeline
#   板子上：平铺（rtsp.sh 和 apple_pipeline 同目录，deploy.sh 的约定）
# 写成"上一层"就会在板子上指到 /opt —— 那种错只有在板子上才发现，最费时间。
#
# 顺手验 gst 命令行里那两处**删掉不会报错、只会表现成"画面不对"**的地方：
#   - blocksize 必须是一整帧的字节数
#   - 必须有 do-timestamp=true（没有就是 2.4 倍快放，见下面 check3）
set -uo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"

# 挑**能在这台机器上真正跑起来**的那个 apple_pipeline。
#
# ⚠️ 不能只用 [ -x ] 判断：build-board/ 里是交叉编译出来的 aarch64 二进制，
#    在 x86_64 上可执行位为真、一运行却报 "Exec format error"（rc=126）。
#    于是测试"找到了二进制"却拿不到任何输出，最后报的是"没找到二进制" ——
#    提示和真因对不上，最费时间。所以这里**真的跑一下**再认它。
BIN=""
for c in "$ROOT/build-host/apple_pipeline" "$ROOT/build-board/apple_pipeline"; do
    if [ -x "$c" ] && "$c" --print-gst >/dev/null 2>&1; then
        BIN="$c"; break
    fi
done
if [ -z "$BIN" ]; then
    echo "[跳过] 没有能在这台机器上跑的 apple_pipeline，先跑 tools/build_host.sh"
    exit 2
fi
echo "用的二进制: $BIN"

fails=0
total=0
ok()  { total=$((total + 1)); echo "  [ ok ] $1"; }
bad() { total=$((total + 1)); fails=$((fails + 1)); echo "  [FAIL] $1"; }

echo "rtsp.sh 布局冒烟"

# ---- 布局一：源码树 ----
OUT1="$(bash "$ROOT/tools/rtsp.sh" pipe 640 480 2>&1)"
if printf '%s' "$OUT1" | grep -q 'blocksize=921600'; then
    ok "源码树布局：找到二进制并算出 blocksize=640*480*3"
else
    bad "源码树布局：没找到二进制，或 blocksize 不对（期望 921600）"
fi

# ---- 布局二：板子上的平铺 ----
T="$(mktemp -d)"
trap 'rm -rf "$T"' EXIT
cp "$BIN" "$T/apple_pipeline"
cp "$ROOT/tools/rtsp.sh" "$T/rtsp.sh"
OUT2="$(cd "$T" && bash ./rtsp.sh pipe 1280 720 2>&1)"
if printf '%s' "$OUT2" | grep -q 'blocksize=2764800'; then
    ok "平铺布局：找到同目录的二进制"
else
    bad "平铺布局：没找到同目录的二进制，或 blocksize 不对（期望 2764800）"
fi

# ---- check3：媒体时钟护栏 ----
# filesrc 的 do-timestamp=true 决定时间戳是按"到达时间"还是按 caps 的
# framerate 生成。流水线实际只有 ~13fps，而 caps 写的是 30/1（编码器要用），
# 所以少了它，媒体时钟就是真实的 2.4 倍 —— 播放器快放。
# 实测抓到过一次：12 秒的流时间戳只跨了 5.17 秒。
# 这一条不需要板子、不需要真的推流，却能在 PC 上直接拦住这个回归。
total=$((total + 1))
if printf '%s' "$OUT1" | grep -q 'do-timestamp=true'; then
    echo "  [ ok ] gst 命令含 do-timestamp=true（媒体时钟跟真实时钟一致）"
else
    fails=$((fails + 1))
    echo "  [FAIL] gst 命令里没有 do-timestamp=true —— 时间戳会按 caps 的"
    echo "         framerate=30/1 生成，而流水线只有 ~13fps，播放器会 2.4 倍快放。"
    echo "         见 src/sources.cpp 的 gst_rtsp_command() 里那段注释。"
fi

printf '\n========== %d/%d 通过 ==========\n' "$((total - fails))" "$total"
[ "$fails" = 0 ]
