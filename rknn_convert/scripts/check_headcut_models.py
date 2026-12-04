"""切完 DFL 尾巴之后，三个模型在**同一批图**上对拍。

比的不是"能不能加载"，而是"分数还活着吗"——旧 INT8 的失败模式是
输出层量化的 scale 被框坐标（0~640）带跑，分数被压成 0。

切完尾巴之后输出变成 [1,68,8400]，前 64 行框 logits、后 4 行类别 logits，
量级同质得多。**这个脚本就是来验证那句"int8 有可能活"到底成不成立。**

参与对拍：
    best_headcut.onnx        —— 参考（float32，onnxruntime）
    best_headcut_fp16.rknn   —— 模拟器
    best_headcut_int8.rknn   —— 模拟器

用法:
    python scripts/check_headcut_models.py [--n 8]
"""

import argparse
import os
import sys

import cv2
import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

REG_MAX = 16
NC = 4
PAD = 114


def letterbox(img_bgr, size=640):
    """和 C++ 侧同契约：scale=min(s), INTER_LINEAR, pad 114, 居中。"""
    h, w = img_bgr.shape[:2]
    s = min(size / h, size / w)
    nh, nw = int(round(h * s)), int(round(w * s))
    resized = cv2.resize(img_bgr, (nw, nh), interpolation=cv2.INTER_LINEAR)
    canvas = np.full((size, size, 3), PAD, dtype=np.uint8)
    top, left = (size - nh) // 2, (size - nw) // 2
    canvas[top : top + nh, left : left + nw] = resized
    return canvas  # BGR uint8


def to_rgb(chw_or_hwc, already_hwc=False):
    return chw_or_hwc if already_hwc else chw_or_hwc[:, :, ::-1]


def dfl_decode(out):
    """[1,68,8400] -> [1,8,8400]（框 xywh 像素 + 分数 sigmoid），和 C++ 要写的一致。"""
    boxes = out[0, : 4 * REG_MAX, :]
    scores = out[0, 4 * REG_MAX :, :]

    b = boxes.reshape(4, REG_MAX, 8400)
    b = b - b.max(axis=1, keepdims=True)
    e = np.exp(b)
    p = e / e.sum(axis=1, keepdims=True)
    dist = (p * np.arange(REG_MAX, dtype=np.float32).reshape(1, REG_MAX, 1)).sum(axis=1)

    # anchors: 80x80(s8), 40x40(s16), 20x20(s32)，每格 +0.5
    pts, strides = [], []
    for grid, st in ((80, 8), (40, 16), (20, 32)):
        gx, gy = np.meshgrid(
            np.arange(grid, dtype=np.float32) + 0.5,
            np.arange(grid, dtype=np.float32) + 0.5,
        )
        pts.append(np.stack([gx.ravel(), gy.ravel()], axis=0))
        strides.append(np.full(grid * grid, st, dtype=np.float32))
    a = np.concatenate(pts, axis=1)          # 2x8400
    st = np.concatenate(strides)             # 8400

    lt, rb = dist[0:2], dist[2:4]
    x1y1, x2y2 = a - lt, a + rb
    c_xy = (x1y1 + x2y2) / 2.0
    wh = x2y2 - x1y1
    dbox = np.concatenate([c_xy, wh], axis=0) * st.reshape(1, 8400)

    return np.concatenate([dbox, 1.0 / (1.0 + np.exp(-scores))], axis=0)[None]


def summarize(name, decoded):
    """只看分数行——这是旧 INT8 挂掉的地方。"""
    sc = decoded[0, 4:, :]
    bx = decoded[0, :4, :]
    print(f"  {name:22s} 分数: max={sc.max():.4f} 均值={sc.mean():.4f} "
          f"标准差={sc.std():.4f} >0.25 的个数={(sc > 0.25).sum():5d}"
          f"   框: max={bx.max():8.2f} px")
    return sc


def run_onnx(path, imgs_rgb_uint8):
    import onnxruntime as ort

    sess = ort.InferenceSession(path, providers=["CPUExecutionProvider"])
    inp = sess.get_inputs()[0].name
    out = []
    for img in imgs_rgb_uint8:
        x = img.astype(np.float32) / 255.0
        x = np.transpose(x, (2, 0, 1))[None]
        out.append(sess.run(None, {inp: x})[0])
    return out


def run_rknn_sim(onnx_path, quant, dataset, imgs_rgb_uint8):
    """模拟器只吃 load_onnx + build 现场重建的模型。

    ⚠️ 不能用 load_rknn + init_runtime()：RKNN 1.5.2 明确拒绝
       「load_rknn 出来的模型跑模拟器」。所以这里从 ONNX 重建，
       用的量化配置和 convert_rknn.py 完全一致（尤其 mean=0/std=255）。
    """
    from rknn.api import RKNN

    r = RKNN(verbose=False)
    r.config(
        mean_values=[[0, 0, 0]],
        std_values=[[255, 255, 255]],
        target_platform="rk3588",
    )
    if r.load_onnx(model=onnx_path) != 0:
        raise RuntimeError(f"load_onnx 失败: {onnx_path}")
    kw = {"do_quantization": quant}
    if quant:
        kw["dataset"] = dataset
    if r.build(**kw) != 0:
        raise RuntimeError(f"build 失败 (quant={quant})")
    if r.init_runtime() != 0:   # 不传 target -> PC 模拟器
        raise RuntimeError("init_runtime 失败")

    out = []
    for img in imgs_rgb_uint8:
        res = r.inference(inputs=[img[None]], data_format="nhwc")
        out.append(np.asarray(res[0]))
    r.release()
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--n", type=int, default=8, help="用几张图")
    args = ap.parse_args()

    img_dir = os.path.join(ROOT, "calib", "images")
    files = sorted(f for f in os.listdir(img_dir) if f.lower().endswith((".jpg", ".jpeg", ".png")))
    files = files[: args.n]
    print(f"用图: {len(files)} 张  ({img_dir})\n")

    lb_bgr = [letterbox(cv2.imread(os.path.join(img_dir, f))) for f in files]
    lb_rgb = [c[:, :, ::-1].copy() for c in lb_bgr]   # HWC RGB uint8

    onnx_path = os.path.join(ROOT, "models", "best_headcut.onnx")
    dataset = os.path.join(ROOT, "calib", "dataset.txt")

    models = [
        ("ONNX", onnx_path, "onnx", False),
        ("RKNN fp16", onnx_path, "rknn", False),
        ("RKNN int8", onnx_path, "rknn", True),
    ]

    raws = {}
    for label, path, kind, quant in models:
        print(f"跑 {label} ...")
        if kind == "onnx":
            raws[label] = run_onnx(path, lb_rgb)
        else:
            raws[label] = run_rknn_sim(path, quant, dataset, lb_rgb)

    # ---- 输出张量的形状和原始范围 ----
    print("\n===== 原始输出张量 =====")
    for label, outs in raws.items():
        a = np.asarray(outs[0])
        print(f"  {label:22s} shape={a.shape} dtype={a.dtype} "
              f"范围=[{a.min():.3f}, {a.max():.3f}]")

    # ---- 统一解码后对比 ----
    print("\n===== 解码后的分数分布（关键）=====")
    dec = {}
    for label, outs in raws.items():
        arr = [np.asarray(o).reshape(1, 4 * REG_MAX + NC, -1) for o in outs]
        dec[label] = [dfl_decode(a) for a in arr]
        summarize(label, dec[label][0])

    ref_label = "ONNX"
    if ref_label in dec:
        ref = dec[ref_label]
        print("\n===== 与 ONNX 的差异 =====")
        for label, ds in dec.items():
            if label == ref_label:
                continue
            print(f"\n  --- {label} ---")
            ious, sdiffs, ndet_ref, ndet = [], [], 0, 0
            for r, d in zip(ref, ds):
                # 取 ONNX 里分数 > 0.25 的 anchor，比同类别的框 IoU
                rs, ds_ = r[0, 4:, :], d[0, 4:, :]
                for c in range(NC):
                    idx = np.where(rs[c] > 0.25)[0]
                    if len(idx) == 0:
                        continue
                    ndet_ref += len(idx)
                    ndet += int((ds_[c][idx] > 0.25).sum())
                    for i in idx[:400]:
                        b1, b2 = r[0, :4, i], d[0, :4, i]
                        x1 = max(b1[0] - b1[2] / 2, b2[0] - b2[2] / 2)
                        y1 = max(b1[1] - b1[3] / 2, b2[1] - b2[3] / 2)
                        x2 = min(b1[0] + b1[2] / 2, b2[0] + b2[2] / 2)
                        y2 = min(b1[1] + b1[3] / 2, b2[1] + b2[3] / 2)
                        inter = max(0, x2 - x1) * max(0, y2 - y1)
                        u = b1[2] * b1[3] + b2[2] * b2[3] - inter
                        if u > 0:
                            ious.append(inter / u)
                    sdiffs.append(np.abs(rs[c][idx] - ds_[c][idx]).max())
            if ious:
                print(f"      框 IoU       : 均值 {np.mean(ious):.4f}  最小 {np.min(ious):.4f}  (n={len(ious)})")
                print(f"      |Δscore| 最大: {np.max(sdiffs):.4f}")
                print(f"      超阈 anchor  : ONNX {ndet_ref} -> {label} {ndet}")
            else:
                print("      （ONNX 在这批图上没有超阈 anchor，无法比）")

    return 0


if __name__ == "__main__":
    sys.exit(main())
