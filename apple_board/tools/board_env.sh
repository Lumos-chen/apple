#!/usr/bin/env bash
# 板子的连接参数。被 fetch_sysroot.sh / deploy.sh 这些脚本 source 进来。
#
# ⚠️ 为什么不用 `ssh rk3588` 这个别名：
#   那个别名只写在 **Windows 的** C:/Users/Administrator/.ssh/config 里。
#   WSL 里根本没有 ~/.ssh/config，所以在 WSL 里跑 `ssh rk3588` 会直接
#   "Could not resolve hostname rk3588 Name or service not known"。
#   而交叉编译、打包都必须在本工程里从 WSL 跑，于是脚本就全废了。
#   这个文件自带 IP / 用户 / 私钥参数，两个环境都能用，不依赖任何别名。
#
# 想覆盖就设环境变量：
#   APPLE_BOARD_IP=192.168.1.50 bash tools/deploy.sh

: "${APPLE_BOARD_IP:=172.20.10.2}"
: "${APPLE_BOARD_USER:=root}"
: "${APPLE_BOARD_KEY_SRC:=/mnt/c/Users/Administrator/.ssh/id_ed25519_rk3588}"

# 私钥在 /mnt/c 上（drvfs），权限一律是 0777，ssh 会拒绝加载
# （"Permissions 0777 for '...' are too open"）。所以拷一份到 WSL 自己的
# 文件系统并 chmod 600。只拷一次，之后复用 —— 不放 /tmp，免得被清掉后
# 下次又误以为"板子连不上"。
APPLE_BOARD_KEY=""
if [ -f "$APPLE_BOARD_KEY_SRC" ]; then
    APPLE_BOARD_KEY="$HOME/.ssh/.apple_board_key"
    mkdir -p "$HOME/.ssh"
    if ! cmp -s "$APPLE_BOARD_KEY_SRC" "$APPLE_BOARD_KEY" 2>/dev/null; then
        cp "$APPLE_BOARD_KEY_SRC" "$APPLE_BOARD_KEY"
    fi
    chmod 600 "$APPLE_BOARD_KEY"
fi

BOARD_SSH=(ssh
    -o StrictHostKeyChecking=accept-new
    -o ConnectTimeout=20
    -o ServerAliveInterval=30
    -o BatchMode=yes
)
if [ -n "$APPLE_BOARD_KEY" ]; then
    BOARD_SSH+=(-i "$APPLE_BOARD_KEY")
fi
BOARD_SSH+=("$APPLE_BOARD_USER@$APPLE_BOARD_IP")

BOARD_DESC="$APPLE_BOARD_USER@$APPLE_BOARD_IP"

# 自检：连不上就直接说清楚，别让后面的脚本抛一堆看不懂的错。
#
# ⚠️ **要重试**。板子在 WiFi 上，链路会瞬时抖 —— 实测在板子上跑一次
#   8 分钟的 apt install 期间就断过一次，而 ping 和紧接着的手工 ssh 都是通的。
#   单次失败就报"连不上板子"会把人引去查 IP 和私钥，其实什么都不用改，
#   重试一次就好了。所以这里退避重试 3 次（约 5 秒 + 10 秒）。
#
# ⚠️ **认证失败和连不上必须分开报**。ssh 两种情况都返回非零，只看退出码
#   就会把"私钥没加载上"说成"连不上板子"。实测踩过：在 Git Bash 里跑这个
#   脚本，Git Bash 自己也有个 `/mnt/c`，但它**不是** WSL 那个挂载点，
#   于是 $APPLE_BOARD_KEY_SRC 不存在 → 没有 -i → ssh 退回默认密钥 →
#   Permission denied，而报出来的是「连不上板子（重试 3 次都失败）」，
#   还提示去查网络。ping 明明是通的。这类误诊比直接报错更费时间，
#   所以这里抓 ssh 的 stderr 分类，并把「脚本必须在 WSL 里跑」写在提示里。
board_check() {
    local i err
    err="$(mktemp)"
    for i in 1 2 3; do
        if "${BOARD_SSH[@]}" true 2>"$err"; then
            rm -f "$err"
            return 0
        fi
        if [ "$i" -lt 3 ]; then
            echo "[warn] 第 $i 次连不上 $BOARD_DESC，$((i * 5)) 秒后重试…" >&2
            sleep $((i * 5))
        fi
    done

    echo "[FAIL] 连不上板子 $BOARD_DESC（重试 3 次都失败）" >&2
    echo "       ssh 最后说的是：" >&2
    sed 's/^/         | /' "$err" >&2
    echo >&2

    if grep -qi 'permission denied\|no such identity\|too open' "$err"; then
        echo "       → 这是**认证失败**，不是网络问题（板子是通的）。" >&2
        if [ -z "$APPLE_BOARD_KEY" ]; then
            echo "         私钥没加载：$APPLE_BOARD_KEY_SRC 不存在。" >&2
            echo "         ⚠️ 本脚本必须在 **WSL** 里跑。Git Bash 里也有个 /mnt/c，" >&2
            echo "            但那不是 WSL 的挂载点，私钥在它眼里不存在。" >&2
            echo "            从 Git Bash 起 WSL：MSYS_NO_PATHCONV=1 wsl -d Ubuntu-22.04 -- bash -c 'cd <本工程> && bash tools/xxx.sh'" >&2
        else
            echo "         私钥加载了（$APPLE_BOARD_KEY）但板子不认。" >&2
            echo "         板子上执行：cat /root/.ssh/authorized_keys | wc -l" >&2
            echo "         再看本机公钥在不在里面：ssh-keygen -y -f $APPLE_BOARD_KEY" >&2
        fi
    elif grep -qi 'timed out\|no route\|unreachable\|refused' "$err"; then
        echo "       → 这是**网络/服务**问题。" >&2
        echo "         1) 板子开机了吗：ping $APPLE_BOARD_IP" >&2
        echo "         2) 和电脑在同一网络吗（现在是手机热点网段 172.20.10.x）" >&2
        echo "         3) 换个地址试试：APPLE_BOARD_IP=... bash $0" >&2
    else
        echo "       → 原因没归类，看上面的 ssh 原话。" >&2
    fi
    rm -f "$err"
    return 1
}
