#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
dataset_profile.py — 数据集画像：分辨率分布 / 来源分布 / 框大小分布

用于回答两个问题：
  1. 有多少图是网页小图（会被 YOLO 上采样，等于噪声）
  2. 类别是否与「图像来源 / 拍摄批次」强相关（捷径学习风险）
"""

import re
import sys
from collections import Counter, defaultdict
from pathlib import Path

from PIL import Image

DS = Path(sys.argv[1] if len(sys.argv) > 1 else "/mnt/d/apple_yolo_v1")
CLASS_NAMES = ["healthy", "wound_bite", "rotten", "burn_other"]
IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}

PHONE = re.compile(r"^IMG_\d{8}_\d{6}$")
IMAGENET = re.compile(r"^n\d{8}_\d+$")
RF = re.compile(r".*--\d+-_jpg\.rf\.[0-9a-f]+$")
# macOS 截图 / 网页另存： "Screen Shot 2018-06-08 at 2.42.3", "images (16)", "descarga (2)"
SCREENSHOT = re.compile(r"^Screen Shot .*")
INDEXED = re.compile(r"^(images|descarga|damaged_apple|apple)\s*\(\d+\)$")


def origin(stem):
    if PHONE.match(stem):
        return "phone"
    if IMAGENET.match(stem):
        return "imagenet"
    if RF.match(stem):
        return "roboflow_rf"
    if SCREENSHOT.match(stem):
        return "screenshot"
    if INDEXED.match(stem):
        return "web_indexed"
    return "other"


def main():
    counts = Counter()                      # (split, cls) -> images
    res_cls = defaultdict(Counter)          # cls -> res bucket
    org_cls = defaultdict(Counter)          # cls -> origin
    area_cls = defaultdict(list)            # cls -> box area ratio
    tiny_boxes = Counter()
    huge_boxes = Counter()
    res_all = Counter()
    org_all = Counter()
    box_px_cls = defaultdict(list)

    for split in ["train", "val"]:
        idir, ldir = DS / "images" / split, DS / "labels" / split
        if not idir.is_dir():
            continue
        for img in sorted(idir.iterdir()):
            if img.suffix.lower() not in IMAGE_EXTS:
                continue
            lbl = ldir / (img.stem + ".txt")
            if not lbl.exists():
                continue
            try:
                W, H = Image.open(img).size
            except Exception:
                continue
            o = origin(img.stem)
            org_all[o] += 1
            if max(W, H) < 640:
                res_all["<640"] += 1
            elif max(W, H) < 1280:
                res_all["640-1279"] += 1
            elif max(W, H) < 2048:
                res_all["1280-2047"] += 1
            else:
                res_all[">=2048"] += 1

            for line in lbl.read_text(encoding="utf-8", errors="replace").splitlines():
                p = line.split()
                if len(p) != 5:
                    continue
                try:
                    cid = int(float(p[0]))
                    bw, bh = float(p[3]), float(p[4])
                except ValueError:
                    continue
                counts[(split, cid)] += 1
                org_cls[cid][o] += 1
                if max(W, H) < 640:
                    res_cls[cid]["<640"] += 1
                elif max(W, H) < 1280:
                    res_cls[cid]["640-1279"] += 1
                elif max(W, H) < 2048:
                    res_cls[cid]["1280-2047"] += 1
                else:
                    res_cls[cid][">=2048"] += 1

                area = bw * bh
                area_cls[cid].append(area)
                box_px_cls[cid].append((round(bw * W), round(bh * H)))
                if bw * W < 32 or bh * H < 32:
                    tiny_boxes[cid] += 1
                if area > 0.75:
                    huge_boxes[cid] += 1

    print("=" * 74)
    print("IMAGE RESOLUTION (all images)")
    print("=" * 74)
    tot = sum(res_all.values())
    for k in ["<640", "640-1279", "1280-2047", ">=2048"]:
        print(f"  {k:<12}{res_all[k]:>6}  {res_all[k]/tot*100:>5.1f}%")
    print(f"  {'TOTAL':<12}{tot:>6}")

    print()
    print("=" * 74)
    print("ORIGIN OF IMAGE (per class, %)")
    print("=" * 74)
    origins = ["phone", "imagenet", "screenshot", "web_indexed", "roboflow_rf", "other"]
    print(f"  {'class':<14}" + "".join(f"{o:>14}" for o in origins))
    for cid in range(4):
        t = sum(org_cls[cid].values()) or 1
        print(f"  {cid} {CLASS_NAMES[cid]:<10}" + "".join(
            f"{org_cls[cid][o]/t*100:>13.1f}%" for o in origins))

    print()
    print("=" * 74)
    print("BOX SIZE (native pixels) & AREA RATIO")
    print("=" * 74)
    print(f"  {'class':<14}{'median WxH':>16}{'median area':>14}{'<32px':>9}{'area>75%':>10}")
    for cid in range(4):
        px = sorted(box_px_cls[cid])
        ar = sorted(area_cls[cid])
        med = px[len(px) // 2] if px else (0, 0)
        meda = ar[len(ar) // 2] if ar else 0
        print(f"  {cid} {CLASS_NAMES[cid]:<10}{f'{med[0]}x{med[1]}':>16}"
              f"{meda*100:>13.1f}%{tiny_boxes[cid]:>9}{huge_boxes[cid]:>10}")

    print()
    print("=" * 74)
    print("IMAGES PER CLASS (split)")
    print("=" * 74)
    print(f"  {'class':<14}{'train':>9}{'val':>9}{'total':>9}")
    for cid in range(4):
        tr, va = counts[("train", cid)], counts[("val", cid)]
        print(f"  {cid} {CLASS_NAMES[cid]:<10}{tr:>9}{va:>9}{tr+va:>9}")


if __name__ == "__main__":
    main()
