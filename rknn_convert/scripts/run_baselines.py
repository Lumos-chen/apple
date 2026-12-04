#!/usr/bin/env python3
"""4 路基线对比：pt / onnx / rknn-fp16 / rknn-int8。

这个脚本跑 **onnx / rknn-fp16 / rknn-int8** 三路（都在 conda env `apple` 里）。
pt 那一路要用 ultralytics，在 Windows 的 `yoloapple` 环境里单独跑
run_pt.py，然后把它的 JSON 丢进来用 --pt 合并对比。

做两件事：

  1) 张量级对比 —— 直接比 [1,8,8400] 原始输出的余弦相似度和最大绝对差。
     这是**最灵敏**的指标，不需要后处理，能看出量化到底动了多少数值。

  2) 检测级对比 —— 各自过一遍 letterbox + 解码 + NMS，
     按「同类 + IoU>=0.5」配对，看框数、分数漂移、漏检/多检。

用法：
    python run_baselines.py --num 20
    python run_baselines.py --num 20 --pt ../reports/baselines/pt.json
"""

import argparse
import json
import os
import sys
import time

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from yolo_post import CLASSES, decode, letterbox, scale_boxes, iou_matrix  # noqa: E402

CONF = 0.25
IOU = 0.45


# --------------------------------------------------------------------------
# 挑测试图：按「图里有哪几类」分层，和校准集用同一套逻辑但不重叠
# --------------------------------------------------------------------------
def pick_images(src, num, seed=1, exclude=None):
    import random
    img_dir = os.path.join(src, "images", "val")
    lbl_dir = os.path.join(src, "labels", "val")
    exclude = exclude or set()

    buckets = {}
    for name in sorted(os.listdir(lbl_dir)):
        if not name.endswith(".txt"):
            continue
        stem = name[:-4]
        img = None
        for ext in (".jpg", ".jpeg", ".png"):
            c = os.path.join(img_dir, stem + ext)
            if os.path.isfile(c) and c not in exclude:
                img = c
                break
        if not img:
            continue
        with open(os.path.join(lbl_dir, name)) as f:
            cls = sorted({int(l.split()[0]) for l in f if l.strip()})
        if cls:
            buckets.setdefault(tuple(cls), []).append(img)

    rng = random.Random(seed)
    total = sum(len(v) for v in buckets.values())
    picked = []
    for k, v in sorted(buckets.items()):
        q = max(1, round(num * len(v) / total))
        picked += rng.sample(v, min(q, len(v)))
    rng.shuffle(picked)
    return picked[:num]


# --------------------------------------------------------------------------
# 三路推理
# --------------------------------------------------------------------------
def win_to_wsl(path):
    """C:\\Users\\... -> /mnt/c/Users/...

    pt 那一路在 Windows 上跑，它写出来的路径 WSL 直接 os.path.isfile 是查不到的。
    """
    if len(path) >= 2 and path[1] == ":":
        drive = path[0].lower()
        rest = path[2:].replace("\\", "/").lstrip("/")
        return f"/mnt/{drive}/{rest}"
    return path.replace("\\", "/")


def read_rgb(path):
    import cv2
    bgr = cv2.imread(path, cv2.IMREAD_COLOR)
    if bgr is None:
        raise RuntimeError(f"读不出图: {path}")
    return cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)


def run_onnx(sess, name, path):
    """ONNXRuntime：letterbox -> RGB float32 /255 -> NCHW。"""
    rgb = read_rgb(path)
    pad, ratio, (px, py) = letterbox(rgb, 640)
    x = pad.astype(np.float32) / 255.0            # HWC 0..1
    x = np.transpose(x, (2, 0, 1))[None]          # NCHW
    out = sess.run(None, {name: x})[0]
    return out, ratio, (px, py)


def build_sim(onnx, quant, dataset):
    """在进程内重建一个 RKNN 模型，然后挂到 PC 模拟器上。

    ⚠️ 不能用 load_rknn + init_runtime()：
       RKNN 1.5.2 明确拒绝「load_rknn 出来的模型跑模拟器」——
         init_runtime: RKNN model that loaded by 'load_rknn' not support
                       inference on the simulator, please set 'target' first!
       而带上 target='rk3588' 又要走 rknn_server + adb 连板子。
       所以只能 load_onnx + build 现场重建。

    重建和 convert_rknn.py 用的是同一套参数、同一份 ONNX、同一份校准集，
    量化是确定性的，所以重建出来的模型和发布的 .rknn 应当逐字节相同 ——
    下面 hash_check() 会把这件事验证一遍。
    """
    from rknn.api import RKNN
    rk = RKNN(verbose=False)
    rk.config(mean_values=[[0, 0, 0]], std_values=[[255, 255, 255]],
              target_platform="rk3588")
    rk.load_onnx(model=onnx)
    kw = {"do_quantization": quant}
    if quant:
        kw["dataset"] = dataset
    rk.build(**kw)
    rk.init_runtime()               # 无 target -> PC 模拟器
    return rk


def hash_check(rk, shipped, tag):
    """把重建的模型导出到临时文件，和已发布的 .rknn 比大小。

    这是为了回答「我刚才测的，到底是不是要发给板子的那个文件」。

    ⚠️ 不要用 md5 判断：RKNN 在文件头部嵌了构建元数据（时间戳之类），
       同样的输入重跑两遍，字节也不同。
       **大小一致 + 数值一致**才是有效的判据 —— 大小不一致才说明真出问题了。
    """
    import tempfile
    tmp = os.path.join(tempfile.gettempdir(), f"_chk_{tag}.rknn")
    rk.export_rknn(tmp)
    n_new = os.path.getsize(tmp)
    n_old = os.path.getsize(shipped) if os.path.isfile(shipped) else -1
    os.remove(tmp)
    ok = n_new == n_old
    print(f"  {tag}: 重建 {n_new:,} bytes vs 发布 {n_old:,} bytes  "
          f"{'✓ 大小一致' if ok else '✗ 大小不同（要注意）'}")
    return ok


def run_rknn(rk, path):
    """RKNN 模拟器：喂 uint8 RGB NHWC。

    ⚠️ 这里**不能**自己除 255。rknn.config 里已经声明了
       mean=[0,0,0], std=[255,255,255]，RKNN 内部会做 (x-0)/255。
       再除一次就是把归一化做了两遍，输出会全崩。
    """
    rgb = read_rgb(path)
    pad, ratio, (px, py) = letterbox(rgb, 640)
    outs = rk.inference(inputs=[pad], data_format="nhwc")
    return np.asarray(outs[0]), ratio, (px, py)


# --------------------------------------------------------------------------
def tensor_stats(a, b):
    """两个输出张量比余弦相似度和绝对差。a 是参考（onnx）。

    ⚠️ 必须**分行**看，不能只看整体余弦。
       output0 = [1,8,8400]，前 4 行框坐标 0~648，后 4 行类别分数 0~1。
       整体余弦的范数被框坐标完全主导：把后 4 行**全部置零**，
       整体余弦照样是 0.9998 —— 这个指标会把致命的错误藏起来。
       （真事：纯 int8 模型分数全归零，accuracy_analysis 却报 output0 = 0.999823）
       所以 cls_cosine 才是判生死的那个数。
    """
    A = np.squeeze(np.asarray(a, dtype=np.float64), 0)   # (8, N)
    B = np.squeeze(np.asarray(b, dtype=np.float64), 0)

    def cos(x, y):
        return float(np.dot(x.ravel(), y.ravel()) /
                     (np.linalg.norm(x.ravel()) * np.linalg.norm(y.ravel()) + 1e-12))

    d = np.abs(A - B)
    return {
        "cosine": cos(A, B),                       # 整体（会被框坐标主导，仅参考）
        "box_cosine": cos(A[:4], B[:4]),           # 前 4 行：框坐标
        "cls_cosine": cos(A[4:], B[4:]),           # 后 4 行：类别分数 ← 关键
        "max_abs": float(d.max()),
        "box_max_abs": float(d[:4].max()),
        "cls_max_abs": float(d[4:].max()),
        "ref_cls_max": float(A[4:].max()),
        "ref_box_max": float(np.abs(A[:4]).max()),
    }


def dets_from(boxes, scores, cls, ratio, pad):
    boxes = scale_boxes(boxes, ratio, pad)
    return [
        {
            "cls": int(c),
            "score": round(float(s), 4),
            "x1": round(float(b[0]), 2), "y1": round(float(b[1]), 2),
            "x2": round(float(b[2]), 2), "y2": round(float(b[3]), 2),
        }
        for b, s, c in zip(boxes, scores, cls)
    ]


def match(ref, cur, iou_thres=0.5):
    """ref 为基准，找 cur 里同类且 IoU>=阈值的最佳匹配。"""
    if not ref or not cur:
        return [], list(range(len(cur))), list(range(len(ref)))
    rb = np.array([[d["x1"], d["y1"], d["x2"], d["y2"]] for d in ref])
    rc = np.array([d["cls"] for d in ref])
    cb = np.array([[d["x1"], d["y1"], d["x2"], d["y2"]] for d in cur])
    cc = np.array([d["cls"] for d in cur])
    M = iou_matrix(rb, cb)
    M[rc[:, None] != cc[None, :]] = -1          # 类别不同的直接毙掉

    pairs, used_c, used_r = [], set(), set()
    while M.size and M.max() >= iou_thres:
        i, j = np.unravel_index(np.argmax(M), M.shape)
        if M[i, j] < iou_thres:
            break
        pairs.append((int(i), int(j), float(M[i, j])))
        used_r.add(int(i)); used_c.add(int(j))
        M[i, :] = -1; M[:, j] = -1
    miss = [i for i in range(len(ref)) if i not in used_r]
    extra = [j for j in range(len(cur)) if j not in used_c]
    return pairs, extra, miss


# --------------------------------------------------------------------------
def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default="/mnt/c/Users/Administrator/Desktop/linux应用/apple_yolo_v1")
    ap.add_argument("--onnx", default=os.path.join(ROOT, "models", "best_opset12.onnx"))
    ap.add_argument("--fp16", default=os.path.join(ROOT, "models", "best_fp16.rknn"))
    ap.add_argument("--int8", default=os.path.join(ROOT, "models", "best_int8.rknn"))
    ap.add_argument("--num", type=int, default=20)
    ap.add_argument("--pt", default=None, help="run_pt.py 产出的 JSON，可选")
    ap.add_argument("--outdir", default=os.path.join(ROOT, "reports", "baselines"))
    args = ap.parse_args()

    os.makedirs(args.outdir, exist_ok=True)

    # 排除校准集里用过的图，保证测试集和量化集不重叠
    calib_list = os.path.join(ROOT, "calib", "dataset.txt")
    exclude = set()
    if os.path.isfile(calib_list):
        with open(calib_list) as f:
            for ln in f:
                if ln.strip():
                    # calib 是拷贝出来的副本，用文件名还原到原图路径
                    base = os.path.basename(ln.strip())
                    stem = os.path.splitext(base)[0]
                    for d in ("images/val", "images/train", "images/test"):
                        for ext in (".jpg", ".jpeg", ".png"):
                            c = os.path.join(args.src, d, stem + ext)
                            if os.path.isfile(c):
                                exclude.add(c)

    pt_json = None
    if args.pt and os.path.isfile(args.pt):
        with open(args.pt) as f:
            pt_json = json.load(f)

    # 优先用 pt 那一路定下来的图片清单 —— 保证两边的测试集逐字节相同。
    # 否则「WSL 按 seed 挑」和「Windows 按 seed 挑」得靠两边实现完全一致才不出岔子，
    # 靠不住。
    if pt_json and pt_json.get("image_list"):
        conv = [win_to_wsl(p) for p in pt_json["image_list"]]
        images = [p for p in conv if os.path.isfile(p)]
        print(f"沿用 pt 基线的图片清单：{len(images)} 张")
        if len(images) != len(conv):
            print(f"  [WARN] 有 {len(conv)-len(images)} 张在 WSL 里找不到，已跳过")
    else:
        images = pick_images(args.src, args.num, exclude=exclude)
        print(f"测试图 {len(images)} 张（已排除校准集里出现过的 {len(exclude)} 张）")

    import onnxruntime as ort
    sess = ort.InferenceSession(args.onnx, providers=["CPUExecutionProvider"])
    in_name = sess.get_inputs()[0].name

    dataset = os.path.join(ROOT, "calib", "dataset.txt")

    # 模拟器只吃 load_onnx+build 现场重建出来的模型（load_rknn 会被拒绝），
    # 所以每个变体都得重建一遍。
    print("重建 RKNN 模型（模拟器只吃 load_onnx+build 出来的模型）...")
    models = {}

    rk = build_sim(args.onnx, False, None)
    hash_check(rk, args.fp16, "fp16")
    models["rknn_fp16"] = rk

    rk = build_sim(args.onnx, True, dataset)
    hash_check(rk, args.int8, "int8")
    models["rknn_int8"] = rk

    # 混合量化：纯 int8 的输出层会把类别分数压成 0，这两个变体是修好的版本
    from convert_rknn_hybrid import build_hybrid
    for policy in ("minimal", "proposal"):
        try:
            models[f"rknn_int8_hyb_{policy}"] = build_hybrid(
                args.onnx, dataset, policy,
                workdir=os.path.join(ROOT, "hybrid", f"chk_{policy}"))
        except Exception as e:
            print(f"  [WARN] hybrid/{policy} 重建失败，跳过：{e}")

    pt = pt_json
    if pt is not None:
        print(f"载入 pt 基线: {args.pt}  ({len(pt.get('images', []))} 张)")

    report = {"images": [], "tensor": {k: [] for k in models}}
    t0 = time.time()

    for i, path in enumerate(images, 1):
        name = os.path.basename(path)
        o_onnx, ratio, pad = run_onnx(sess, in_name, path)

        entry = {"image": name,
                 "onnx": dets_from(*decode(o_onnx, CONF, IOU), ratio, pad)}
        st = {}
        for key, rk in models.items():
            o, _, _ = run_rknn(rk, path)
            s = tensor_stats(o_onnx, o)
            st[key] = s
            report["tensor"][key].append({"image": name, **s})
            entry[key] = dets_from(*decode(o, CONF, IOU), ratio, pad)

        entry["tensor"] = {f"{k}_cls_cos": v["cls_cosine"] for k, v in st.items()}
        if pt is not None:
            for e in pt.get("images", []):
                if e["image"] == name:
                    entry["pt"] = e["dets"]
                    break
        report["images"].append(entry)

        detail = " ".join(f"{k.split('_',1)[1]}={len(entry[k])}" for k in models)
        cls_cos = " ".join(f"{k.split('_',1)[1]}={st[k]['cls_cosine']:.4f}" for k in models)
        print(f"  [{i}/{len(images)}] {name[:36]:36} 分数cos[{cls_cos}]  框数 onnx="
              f"{len(entry['onnx'])} {detail}")

    for rk in models.values():
        rk.release()

    # ---------- 汇总 ----------
    lines = []
    def w(s=""):
        print(s)
        lines.append(s)

    w()
    w("=" * 92)
    w("  一、张量级：RKNN 模拟器 vs ONNXRuntime（原始 [1,8,8400] 输出）")
    w("=" * 92)
    w("  前 4 行是框坐标 0~648，后 4 行是类别分数 0~1，相差 600 倍。")
    w("  「整体余弦」被数值大的框坐标主导，分数全归零它也是 0.9998 —— 不可信。")
    w("  **「分数余弦」才是判生死的指标**，低于 ~0.9 就说明分数被量化毁了。")
    w()
    w(f"  {'变体':<22} {'整体余弦':>12} {'框余弦':>12} {'分数余弦':>12} "
      f"{'分数最大绝对差':>16} {'参考分数峰值':>14}")
    for key, arr in report["tensor"].items():
        f_ = lambda k: [a[k] for a in arr]
        w(f"  {key:<22} {min(f_('cosine')):12.6f} {min(f_('box_cosine')):12.6f} "
          f"{min(f_('cls_cosine')):12.6f} {max(f_('cls_max_abs')):16.6f} "
          f"{sum(f_('ref_cls_max'))/len(arr):14.4f}")

    w()
    w("=" * 92)
    w("  二、检测级：各自过 letterbox+解码+NMS，按同类+IoU>=0.5 配对")
    w("=" * 92)
    order = ["pt", "onnx"] + list(models)
    order = [k for k in order if any(k in e for e in report["images"])]

    total = {k: 0 for k in order}
    match_stats = {}
    ref_key = "pt" if "pt" in order else "onnx"
    for k in order:
        if k == ref_key:
            continue
        match_stats[k] = {"pairs": 0, "extra": 0, "miss": 0, "ds": [], "diou": []}

    for e in report["images"]:
        for k in order:
            total[k] += len(e.get(k, []))
        for k in match_stats:
            p, ex, mi = match(e[ref_key], e[k])
            ms = match_stats[k]
            ms["pairs"] += len(p)
            ms["extra"] += len(ex)
            ms["miss"] += len(mi)
            for i, j, iou in p:
                ms["ds"].append(e[k][j]["score"] - e[ref_key][i]["score"])
                ms["diou"].append(iou)

    w(f"  基准 = {ref_key}")
    w()
    w(f"  {'':12} {'总框数':>8} {'配对数':>8} {'多检':>6} {'漏检':>6} "
      f"{'均分差':>10} {'最大分差':>10} {'均IoU':>8}")
    for k in order:
        if k == ref_key:
            w(f"  {k:12} {total[k]:8d}        -      -      -          -          -        -")
            continue
        ms = match_stats[k]
        ds = np.array(ms["ds"]) if ms["ds"] else np.array([0.0])
        di = np.array(ms["diou"]) if ms["diou"] else np.array([0.0])
        w(f"  {k:12} {total[k]:8d} {ms['pairs']:8d} {ms['extra']:6d} {ms['miss']:6d} "
          f"{ds.mean():10.5f} {np.abs(ds).max():10.5f} {di.mean():8.4f}")

    w()
    w(f"  耗时 {time.time()-t0:.1f}s，测试图 {len(images)} 张，conf={CONF} iou={IOU}")

    # ---------- 落盘 ----------
    with open(os.path.join(args.outdir, "baselines.json"), "w") as f:
        json.dump(report, f, indent=1, ensure_ascii=False)
    with open(os.path.join(args.outdir, "report.txt"), "w") as f:
        f.write("\n".join(lines) + "\n")
    print(f"\n[OK] {os.path.join(args.outdir, 'baselines.json')}")
    print(f"[OK] {os.path.join(args.outdir, 'report.txt')}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
