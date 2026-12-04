#!/usr/bin/env python3
"""生成 YUYV->RGB 的对拍数据。

为什么要对拍而不是只看代码对不对：
  YUYV 的色度是 4:2:2（U/V 两个像素共用），而且 U 和 V 谁在前、系数用哪一组
  （BT.601 还是 BT.709）都有讲究。写错了**不会崩**，只会"颜色有点怪"——
  最典型的是 U/V 顺序反了，画面偏绿/偏紫。自己盯着代码看很难发现，
  拿 OpenCV 的结果一对就现形了。

  这段代码在默认配置（MJPG）下**根本不会被执行**，也就是"平时不跑、
  一跑就错"的那种。所以专门给它做一份离线对拍。

关于 YUYV 字节是怎么来的：
  cv2 4.5.5 **没有** RGB->YUYV 的编码方向（只有 YUV2RGB_YUYV 解码），
  所以这里直接**手工造 Y/U/V 三个平面**再按 Y0 U Y1 V 打包。
  这样反而更好：可以精确控制采样范围，让亮度覆盖 0~255 的全部取值
  （包括 Y<16 和 Y>235 这两个需要裁剪的区间）、色度覆盖 0~255
  的整个范围（包括会算出负值/超 255 的越界组合）——
  编码器造出来的数据是"合法"的，反而测不到裁剪分支。

产出（写到 tests/data/yuyv/）：
    in.raw   —— 64x48 的 YUYV 原始字节，**带 stride padding**
    ref.raw  —— cv2.cvtColor(..., COLOR_YUV2RGB_YUYV) 的结果（64*48*3 字节）
    meta.txt —— 尺寸和 stride

在 WSL 的 apple 环境跑：
    /home/lumos/miniconda3/envs/apple/bin/python tests/gen_yuyv_ref.py
"""

import os
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
OUT = os.path.join(HERE, "data", "yuyv")

W, H = 64, 48
# 故意让每行带 padding：64*2=128 本来就是 16 的倍数，真实驱动多半不会补。
# 这里强制补到 160，就是为了让"按 width*2 取行"的写法**必然**出错 ——
# 否则这个测试在 stride 这件事上等于没测。
PADDED_STRIDE = 160


def build_yuyv() -> np.ndarray:
    """手工造 YUYV：Y 全覆盖，U/V 全覆盖。"""
    hw = W // 2

    # 亮度：从左到右 0..255 的全量程渐变（**不**限制在 16..235），
    # 这样 Y<16 和 Y>235 的裁剪路径都会被走到。上面再叠几条竖带，
    # 让相邻两行的内容不同 —— 万一 stride 算错，画面会斜掉，一看就知道。
    Y = np.zeros((H, W), np.uint8)
    ramp = np.linspace(0, 255, W)
    for y in range(H):
        Y[y, :] = ramp.astype(np.uint8)
    Y[:, 0:8] = 0
    Y[:, 8:16] = 255

    # 色度：U 从 0 到 255 横向渐变，V 从 255 到 0 —— 两者**相反**。
    # 这是关键：如果 U/V 被读反了，画面颜色会整体翻掉（红<->蓝），
    # 而如果 U/V 相同，读反了根本看不出来。
    U = np.zeros((H, hw), np.uint8)
    V = np.zeros((H, hw), np.uint8)
    for y in range(H):
        U[y, :] = np.linspace(0, 255, hw).astype(np.uint8)
        V[y, :] = np.linspace(255, 0, hw).astype(np.uint8)
    # 再放几条极端色度带：全 0 和全 255 都会让 R/B 算出越界值而必须裁剪
    U[0:4, :] = 0
    V[0:4, :] = 255
    U[4:8, :] = 255
    V[4:8, :] = 0

    # 打包成 Y0 U Y1 V
    yuyv = np.zeros((H, W * 2), np.uint8)
    yuyv[:, 0::4] = Y[:, 0::2]
    yuyv[:, 1::4] = U
    yuyv[:, 2::4] = Y[:, 1::2]
    yuyv[:, 3::4] = V
    return yuyv


def main() -> int:
    try:
        import cv2
    except ImportError:
        print("[FAIL] 需要 cv2（在 WSL 的 apple 环境里跑）", file=sys.stderr)
        return 1

    yuyv = build_yuyv()
    assert yuyv.shape == (H, W * 2), f"意外形状 {yuyv.shape}"

    # 带 stride padding 的一份：把每行 128 字节搬进 160 字节的行，尾部填 0xAB。
    # 0xAB 是故意的非零值 —— 万一 C++ 那边把 padding 当像素读了，
    # 输出会带上明显的 0xAB 痕迹，而不是"恰好也是黑"看不出来。
    padded = np.full((H, PADDED_STRIDE), 0xAB, np.uint8)
    padded[:, 0:W * 2] = yuyv

    # ⚠️ cv2 要的是**双通道**数组（每个"像素"是一对 (Y,U) / (Y,V)），
    #    形状 (H, W, 2)。直接喂 (H, W*2) 单通道会报
    #    "Invalid number of channels in input image: scn is 1"。
    #    reshape 是零拷贝的 —— 字节布局完全一样，只是换个看法。
    #    这也顺便确认了打包顺序就是 Y0 U Y1 V（配对成 (Y0,U) 和 (Y1,V)）。
    ref = cv2.cvtColor(yuyv.reshape(H, W, 2), cv2.COLOR_YUV2RGB_YUYV)
    assert ref.shape == (H, W, 3), f"意外形状 {ref.shape}"

    os.makedirs(OUT, exist_ok=True)
    padded.tofile(os.path.join(OUT, "in.raw"))
    ref.tofile(os.path.join(OUT, "ref.raw"))
    with open(os.path.join(OUT, "meta.txt"), "w", encoding="utf-8") as f:
        f.write("# width\theight\tstride\n")
        f.write(f"{W}\t{H}\t{PADDED_STRIDE}\n")

    # 量一下"U/V 读反了"的代价。这个数字是 C++ 那边测试判据的来源：
    # 只要实测误差远小于它，就说明顺序没反。
    swapped = yuyv.copy()
    swapped[:, 1::4], swapped[:, 3::4] = yuyv[:, 3::4].copy(), yuyv[:, 1::4].copy()
    swapped_rgb = cv2.cvtColor(swapped.reshape(H, W, 2), cv2.COLOR_YUV2RGB_YUYV)
    swap_rmse = float(np.sqrt(np.mean((ref.astype(np.float64) - swapped_rgb.astype(np.float64)) ** 2)))

    # 顺便量一下"整行错位"（stride 算成 width*2）的代价 —— 另一类经典错误
    shifted = yuyv.copy()
    shifted[:, 0:W * 2 - 2] = yuyv[:, 2:W * 2]
    shift_rgb = cv2.cvtColor(shifted.reshape(H, W, 2), cv2.COLOR_YUV2RGB_YUYV)
    shift_rmse = float(np.sqrt(np.mean((ref.astype(np.float64) - shift_rgb.astype(np.float64)) ** 2)))

    print(f"[OK] 写到 {OUT}")
    print(f"     in.raw   {padded.shape} = {padded.nbytes} 字节（stride {PADDED_STRIDE}，尾部填 0xAB）")
    print(f"     ref.raw  {ref.shape} = {ref.nbytes} 字节（cv2 的 YUV2RGB_YUYV 结果）")
    print()
    print(f"     判据来源：U/V 互换 -> RMSE {swap_rmse:.1f}")
    print(f"               整行错位 -> RMSE {shift_rmse:.1f}")
    print(f"     C++ 实测误差必须远小于上面这两个数")
    print(f"     参考亮度均值 = {ref.mean():.1f}（不是全黑/全白，说明数据有效）")
    return 0


if __name__ == "__main__":
    sys.exit(main())
