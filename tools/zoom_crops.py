#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
zoom_crops.py — 把标注框内的区域按原始分辨率裁出来放大拼接

用途：总览图里每格只有 380px，看不出损伤细节。本脚本直接把框裁出来
按 1:1 拼图，用来判断「标注是否真的标在损伤部位上」。

用法：
    python3 tools/zoom_crops.py --dataset /mnt/d/apple_yolo_v1 \
        --out /mnt/d/apple_yolo_v1_preview/zoom_cls3.png \
        --split train --glob 'IMG_2024*' --per-class 3 --class-id 3
"""

import argparse
import random
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

FONT_CANDIDATES = [
    "/mnt/c/Windows/Fonts/arial.ttf",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans.ttf",
]


def load_font(size):
    for p in FONT_CANDIDATES:
        if Path(p).exists():
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                continue
    return ImageFont.load_default()


def read_boxes(path):
    out = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        p = line.split()
        if len(p) == 5:
            try:
                out.append((int(float(p[0])), *[float(x) for x in p[1:]]))
            except ValueError:
                pass
    return out


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dataset", required=True)
    ap.add_argument("--out", required=True)
    ap.add_argument("--class-id", type=int, required=True)
    ap.add_argument("--per-class", type=int, default=6)
    ap.add_argument("--split", default="train")
    ap.add_argument("--glob", default="*")
    ap.add_argument("--seed", type=int, default=0)
    ap.add_argument("--cols", type=int, default=3)
    ap.add_argument("--cell", type=int, default=620, help="每格方形边长")
    args = ap.parse_args()

    ds = Path(args.dataset)
    idir = ds / "images" / args.split
    ldir = ds / "labels" / args.split

    cands = []
    for img in sorted(idir.glob(args.glob)):
        lbl = ldir / (img.stem + ".txt")
        if not lbl.exists():
            continue
        for cid, cx, cy, bw, bh in read_boxes(lbl):
            if cid == args.class_id:
                cands.append((img, (cx, cy, bw, bh)))
    if not cands:
        raise SystemExit("no candidates")

    rng = random.Random(args.seed)
    picked = rng.sample(cands, min(args.per_class, len(cands)))

    cell = args.cell
    pad = 8
    cols = args.cols
    rows = (len(picked) + cols - 1) // cols
    lh = 26
    sheet = Image.new("RGB", (cols * (cell + pad) + pad,
                              rows * (cell + pad + lh) + pad), (24, 24, 24))
    draw = ImageDraw.Draw(sheet)
    font = load_font(17)

    for i, (img_path, (cx, cy, bw, bh)) in enumerate(picked):
        im = Image.open(img_path).convert("RGB")
        W, H = im.size
        x1, y1 = int((cx - bw / 2) * W), int((cy - bh / 2) * H)
        x2, y2 = int((cx + bw / 2) * W), int((cy + bh / 2) * H)
        m = int(max(x2 - x1, y2 - y1) * 0.08)          # 留一点边，看得到周围
        x1, y1 = max(0, x1 - m), max(0, y1 - m)
        x2, y2 = min(W, x2 + m), min(H, y2 + m)
        crop = im.crop((x1, y1, x2, y2))

        # 等比缩放到 cell，短边填满
        s = cell / max(crop.width, crop.height)
        crop = crop.resize((max(1, round(crop.width * s)),
                            max(1, round(crop.height * s))), Image.LANCZOS)
        tile = Image.new("RGB", (cell, cell), (24, 24, 24))
        tile.paste(crop, ((cell - crop.width) // 2, (cell - crop.height) // 2))

        r, c = divmod(i, cols)
        px = pad + c * (cell + pad)
        py = pad + r * (cell + pad + lh)
        sheet.paste(tile, (px, py))
        native = f"{img_path.name}  box={x2-x1}x{y2-y1}px  orig={W}x{H}"
        draw.text((px + 2, py + cell + 4), native, fill=(200, 200, 200), font=font)

    sheet.save(args.out, quality=92)
    print(f"{args.out}  {sheet.width}x{sheet.height}  {len(picked)} crops")


if __name__ == "__main__":
    main()
