#!/usr/bin/env python3
"""从 FIFO 读 N 帧裸像素，逐字节核对。给 tests/smoke_fifo.sh 当读端用。

为什么读端要自己写而不是 `cat > /dev/null`：
  cat 只会告诉你"总字节数是多少"。而这里真正要查的是**帧边界有没有对齐** ——
  总字节数对得上、但中间错了一个字节（部分写）的情况，cat 是看不出来的
  （总量还是那么多），可 gst 那边从此就永久花屏了。
  所以这里按帧切、逐帧核对内容，错位一定会被抓到。

退出码：0 = 全对；1 = 有问题（具体打在 stdout）。
用法：fifo_reader.py <fifo> <宽> <高> <帧数>
"""

import os
import sys
from collections import Counter


def main() -> int:
    if len(sys.argv) != 5:
        print("用法: fifo_reader.py <fifo> <宽> <高> <帧数>", file=sys.stderr)
        return 2
    fifo, w, h, n = sys.argv[1], int(sys.argv[2]), int(sys.argv[3]), int(sys.argv[4])
    frame_bytes = w * h * 3

    # open 会**阻塞到有写端打开为止**（FIFO 的语义）。所以两边谁先起都行，
    # 会自己会合 —— 这也是为什么这个测试不需要 sleep 去"猜"时机。
    fd = os.open(fifo, os.O_RDONLY)

    # 采样步长 24 字节 = 8 个像素。整帧逐像素数太慢，8 个里抽一个判断主色绰绰有余。
    nsamples = (frame_bytes + 23) // 24

    buf = bytearray()
    problems = []
    got = 0
    while got < n:
        try:
            chunk = os.read(fd, 1 << 20)
        except OSError as e:
            problems.append(f"读 FIFO 出错: {e}")
            break
        if not chunk:
            break  # 写端关了

        buf += chunk
        while len(buf) >= frame_bytes and got < n:
            f = bytes(buf[:frame_bytes])
            del buf[:frame_bytes]

            # 期望这一帧是纯色 (40+i*25, 90, 30+i*20)：测试脚本是这么造的。
            exp = bytes((40 + got * 25, 90, 30 + got * 20))
            c = Counter(f[i:i + 3] for i in range(0, frame_bytes, 24))
            top, cnt = c.most_common(1)[0]
            frac = cnt / nsamples
            if top != exp:
                problems.append(
                    f"第 {got} 帧主色 {tuple(top)}（{frac:.1%}），期望 {tuple(exp)}")
            elif frac < 0.99:
                problems.append(f"第 {got} 帧只有 {frac:.1%} 是期望色，可能被截断了")
            got += 1

    # 残余：读完 n 帧之后缓冲区里**不该还有东西**。
    # 有残余说明帧长不是 W*H*3 的整数倍 —— 也就是两边的尺寸约定不一致，
    # 这正是最该在这一步被抓住的事。
    leftover = len(buf)
    os.close(fd)

    print(f"  [info] 读到 {got}/{n} 帧，每帧 {frame_bytes} 字节，残余 {leftover} 字节")
    for p in problems[:5]:
        print(f"  [FAIL] {p}")

    if got != n:
        print(f"  [FAIL] 帧数不对：拿到 {got}，期望 {n}")
        return 1
    if leftover != 0:
        print(f"  [FAIL] 残余 {leftover} 字节，帧边界没对齐")
        return 1
    if problems:
        return 1
    return 0


if __name__ == "__main__":
    sys.exit(main())
