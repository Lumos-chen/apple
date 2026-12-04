#!/usr/bin/env python3
"""为 C++ 对拍导出原始数据。

为什么导出 .raw 而不是让 C++ 自己读 JPEG：
  1) M1 阶段不在 C++ 侧引入图像解码库，先把「前后处理 + 推理」这条链路锁死；
  2) **两级诊断**是这套导出的主要目的：
       lb/<name>.raw    已 letterbox 的 640x640x3 uint8 RGB，直接喂后端
                        -> 只比「推理 + 后处理」，把 letterbox 这个变量隔离掉
       orig/<name>.raw  原始解码后的 RGB（HxWx3），让 C++ 自己跑 letterbox
                        -> 比完整链路，用来定位 letterbox 有没有写错
     两边对不上时，先跑 lb；lb 对得上就说明问题在 letterbox，反之在后端。
  3) 板子上没有 cv2，用 .raw 喂是唯一干净的办法。

在 WSL 的 apple 环境跑（需要 cv2 / numpy）：
    python tools/dump_raw.py --num 20

产出（默认写到 apple_board/tests/data/）：
    lb/*.raw, orig/*.raw, manifest.json
"""

import argparse
import json
import os
import re
import sys

import numpy as np

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)                    # apple_board/
RKNN_CONVERT = os.path.dirname(ROOT)            # rknn_convert/ 的同级
BASELINES = os.path.join(os.path.dirname(ROOT), "rknn_convert", "reports", "baselines")

# 复用已验证的 letterbox —— 不要在这里另写一份，两份实现必然漂移。
sys.path.insert(0, os.path.join(os.path.dirname(ROOT), "rknn_convert", "scripts"))
from yolo_post import letterbox  # noqa: E402

IMG_SIZE = 640


def safe_stem(name: str) -> str:
    """把文件名弄成安全的 stem。

    空格/括号是踩过的坑：RKNN 读 dataset.txt 是按空白切分的，
    `descarga (10).jpg` 会被切成两半。这里统一换成下划线。
    """
    stem = os.path.splitext(name)[0]
    return re.sub(r"[^A-Za-z0-9_.-]", "_", stem)


def win_to_wsl(path: str) -> str:
    """C:\\Users\\... -> /mnt/c/Users/...

    pt.json 里的 image_list 是 Windows 路径（run_pt.py 在 Windows 上跑的），
    WSL 里 os.path.isfile / cv2.imread 都认不出来。run_baselines.py 有这个转换，
    漏了就会得到"20 张图一张都读不到"。逐字照搬，别自己发挥。
    """
    if len(path) >= 2 and path[1] == ":":
        drive = path[0].lower()
        rest = path[2:].replace("\\", "/").lstrip("/")
        return f"/mnt/{drive}/{rest}"
    return path.replace("\\", "/")


def read_rgb(path: str) -> np.ndarray:
    """和 run_baselines.py 的 read_rgb 完全一致：imread(BGR) -> cvtColor -> RGB。"""
    import cv2
    bgr = cv2.imread(path, cv2.IMREAD_COLOR)
    if bgr is None:
        raise RuntimeError(f"读不到图: {path}")
    return cv2.cvtColor(bgr, cv2.COLOR_BGR2RGB)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--num", type=int, default=20, help="导出多少张（从 pt.json 的清单里按序取）")
    ap.add_argument("--out", default=os.path.join(ROOT, "tests", "data"))
    ap.add_argument("--pt-json", default=os.path.join(BASELINES, "pt.json"),
                    help="提供 image_list 的 pt 基线")
    ap.add_argument("--baselines", default=os.path.join(BASELINES, "baselines.json"),
                    help="提供参考检测结果")
    ap.add_argument("--only-first", type=int, default=0,
                    help="只导出前 N 张（给板子用的小子集，省 scp 时间）")
    ap.add_argument("--pipeline-size", default="1280x720",
                    help="额外导出一份统一尺寸的 fixed/ 给流水线当合成摄像头用（0 或空 = 不导）")
    args = ap.parse_args()

    for p in (args.pt_json, args.baselines):
        if not os.path.isfile(p):
            print(f"[FAIL] 找不到 {p}", file=sys.stderr)
            return 1

    pt = json.load(open(args.pt_json, encoding="utf-8"))
    bl = json.load(open(args.baselines, encoding="utf-8"))

    image_list = [win_to_wsl(p) for p in pt["image_list"][: args.num]]
    if args.only_first:
        image_list = image_list[: args.only_first]

    # baselines.json 里按文件名索引（它只存了 basename）
    ref_by_name = {e["image"]: e for e in bl["images"]}

    # 统一尺寸的那一份，给流水线当合成摄像头用。
    # 为什么需要：val 集这 20 张的尺寸**全都不一样**（3072x3072 / 416x416 /
    # 233x216 / ...），而摄像头每一帧尺寸当然一样。流水线挑不出一个"主流尺寸"
    # 就只能用 4 张 3072x3072 的图，一帧 28 MB，测出来的全是内存带宽的账。
    # 缩到 1280x720（USB 摄像头 MJPG 的常见档位）才测得出有意义的数字。
    pipe_wh = None
    if args.pipeline_size and args.pipeline_size.lower() not in ("0", "none", ""):
        pw, ph = args.pipeline_size.lower().split("x")
        pipe_wh = (int(pw), int(ph))
    fixed_dir = os.path.join(args.out, "fixed")
    if pipe_wh:
        os.makedirs(fixed_dir, exist_ok=True)

    lb_dir = os.path.join(args.out, "lb")
    orig_dir = os.path.join(args.out, "orig")
    os.makedirs(lb_dir, exist_ok=True)
    os.makedirs(orig_dir, exist_ok=True)

    manifest = []
    fixed_manifest = []
    hit = 0
    for path in image_list:
        name = os.path.basename(path)
        stem = safe_stem(name)
        rgb = read_rgb(path)
        h, w = rgb.shape[:2]

        pad, ratio, (px, py) = letterbox(rgb, IMG_SIZE)
        if pad.shape != (IMG_SIZE, IMG_SIZE, 3):
            raise RuntimeError(f"{name}: letterbox 输出形状异常 {pad.shape}")
        if pad.dtype != np.uint8:
            raise RuntimeError(f"{name}: letterbox 输出 dtype 异常 {pad.dtype}")

        # 逐字节原样写出，不做任何转换 —— C++ 读到的必须和这里喂给 RKNN 的完全相同
        pad.tofile(os.path.join(lb_dir, stem + ".raw"))
        rgb.tofile(os.path.join(orig_dir, stem + ".raw"))

        if pipe_wh:
            import cv2
            small = cv2.resize(rgb, pipe_wh, interpolation=cv2.INTER_AREA)
            small.tofile(os.path.join(fixed_dir, stem + ".raw"))
            # fixed/ 的账要按**缩放后**的图算：流水线会把 small 当原图，
            # 自己跑一遍 letterbox，manifest 里的 w/h 必须是它的尺寸。
            _, sratio, (spx, spy) = letterbox(small, IMG_SIZE)
            fixed_manifest.append({
                "stem": stem, "orig_w": pipe_wh[0], "orig_h": pipe_wh[1],
                "ratio": float(sratio), "pad_x": int(spx), "pad_y": int(spy),
                "resized_w": int(round(pipe_wh[0] * sratio)),
                "resized_h": int(round(pipe_wh[1] * sratio)),
            })

        entry = {
            "name": name,
            "stem": stem,
            "orig_w": int(w),
            "orig_h": int(h),
            "ratio": float(ratio),
            "pad_x": int(px),
            "pad_y": int(py),
            "resized_w": int(round(w * ratio)),
            "resized_h": int(round(h * ratio)),
        }
        ref = ref_by_name.get(name)
        if ref is not None:
            hit += 1
            entry["ref"] = {k: v for k, v in ref.items() if isinstance(v, list)}
        manifest.append(entry)

    out_manifest = os.path.join(args.out, "manifest.json")
    with open(out_manifest, "w", encoding="utf-8") as f:
        json.dump({
            "img_size": IMG_SIZE,
            "conf": pt.get("conf"),
            "iou": pt.get("iou"),
            "images": manifest,
        }, f, ensure_ascii=False, indent=2)

    # 同时写一份纯文本清单。C++ 侧要拿 letterbox 的账（orig_w/h、ratio、pad），
    # 但不值得为它塞一个 JSON 解析器进去 —— 制表符分隔用 sscanf 就够了。
    txt = os.path.join(args.out, "manifest.txt")
    with open(txt, "w", encoding="utf-8") as f:
        f.write("# stem\torig_w\torig_h\tratio\tpad_x\tpad_y\tresized_w\tresized_h\n")
        for e in manifest:
            f.write("{}\t{}\t{}\t{!r}\t{}\t{}\t{}\t{}\n".format(
                e["stem"], e["orig_w"], e["orig_h"], e["ratio"],
                e["pad_x"], e["pad_y"], e["resized_w"], e["resized_h"]))

    if pipe_wh:
        fixed_txt = os.path.join(fixed_dir, "manifest.txt")
        with open(fixed_txt, "w", encoding="utf-8") as f:
            f.write("# stem\torig_w\torig_h\tratio\tpad_x\tpad_y\tresized_w\tresized_h\n")
            for e in fixed_manifest:
                f.write("{}\t{}\t{}\t{!r}\t{}\t{}\t{}\t{}\n".format(
                    e["stem"], e["orig_w"], e["orig_h"], e["ratio"],
                    e["pad_x"], e["pad_y"], e["resized_w"], e["resized_h"]))

    print(f"[OK] 导出 {len(manifest)} 张 -> {args.out}")
    print(f"     lb/     {IMG_SIZE}x{IMG_SIZE}x3 uint8 RGB（已 letterbox，对拍用）")
    print(f"     orig/   原图 HxWx3 uint8 RGB（让 C++ 自己 letterbox，对拍用）")
    if pipe_wh:
        print(f"     fixed/  统一缩到 {pipe_wh[0]}x{pipe_wh[1]}，给流水线当合成摄像头用")
    print(f"     manifest.json（含 {hit} 张的参考检测）")
    if hit < len(manifest):
        print(f"     ⚠️ 有 {len(manifest) - hit} 张在 baselines.json 里找不到参考结果，"
              f"对拍时会被跳过")
    return 0


if __name__ == "__main__":
    sys.exit(main())
