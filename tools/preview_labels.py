#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
preview_labels.py — 把 YOLO 标注框绘制到图像上，用于人工复核类别语义

对应 rk-fruit-quality-project-design.md 第 288 行的规划：
    tools/preview_labels.py   # 绘制四类框，人工确认类别语义

背景：原始数据包没有 data.yaml / classes.txt，4 个类别 ID 的语义未冻结。
本脚本按类别抽样出图，让人眼确认「ID -> 语义」的映射是否正确。

用法：
    python3 tools/preview_labels.py \
        --dataset "/path/to/YOLO/YOLO" \
        --out     "/path/to/YOLO_ceshi" \
        --per-class 20 \
        --seed 42
"""

import argparse
import random
import sys
from collections import Counter, defaultdict
from pathlib import Path

from PIL import Image, ImageDraw, ImageFont

# ---------------------------------------------------------------- 类别配置
# 已通过文件名交叉比对确认（一致率 82%~99%），与 build_apple_dataset.py 一致。
PROVISIONAL_NAMES = {
    0: "healthy",
    1: "wound_bite",
    2: "rotten",
    3: "burn_other",
}

# 每个类别一个高对比色（RGB），在红/绿/黄苹果上都能看清
CLASS_COLORS = {
    0: (0, 255, 255),    # 青
    1: (255, 0, 255),    # 品红
    2: (0, 255, 0),      # 亮绿
    3: (0, 0, 255),      # 蓝
}

# 框线宽和字号按图像尺寸自适应：原图有 3072x3072 的，固定像素值在小图上太粗、
# 在大图上又会小到看不见。比例系数按最长边计算。
BOX_WIDTH_RATIO = 0.0045   # 3072px 图 -> 线宽约 14px
FONT_SIZE_RATIO = 0.032    # 3072px 图 -> 字号约 98px
MIN_BOX_WIDTH = 2
MIN_FONT_SIZE = 16
FONT_CANDIDATES = [
    "/mnt/c/Windows/Fonts/arialbd.ttf",
    "/mnt/c/Windows/Fonts/arial.ttf",
    "/mnt/c/Windows/Fonts/msyh.ttc",
    "/usr/share/fonts/truetype/dejavu/DejaVuSans-Bold.ttf",
]

SPLITS = ["train", "val", "test"]
IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}


def load_font(size):
    for p in FONT_CANDIDATES:
        if Path(p).exists():
            try:
                return ImageFont.truetype(p, size)
            except Exception:
                continue
    return ImageFont.load_default()


def read_label(path):
    """读 YOLO 标签，返回 [(cls, cx, cy, w, h), ...]；解析失败的行会被跳过并记录。"""
    boxes, bad = [], []
    try:
        text = path.read_text(encoding="utf-8", errors="replace")
    except Exception as e:
        return boxes, [f"读取失败: {e}"]

    for lineno, line in enumerate(text.splitlines(), 1):
        line = line.strip()
        if not line:
            continue
        parts = line.split()
        if len(parts) != 5:
            bad.append(f"第{lineno}行字段数={len(parts)} (应为5)")
            continue
        try:
            vals = [float(x) for x in parts]
        except ValueError:
            bad.append(f"第{lineno}行含非数字")
            continue
        cid = int(vals[0])
        if cid != vals[0]:
            bad.append(f"第{lineno}行类别ID非整数: {vals[0]}")
            continue
        boxes.append((cid, *vals[1:]))
    return boxes, bad


def draw_boxes(img, boxes, target_cls):
    """在图上画所有框；目标类别的框加粗突出显示。线宽/字号随图像尺寸自适应。"""
    W, H = img.size
    draw = ImageDraw.Draw(img)

    # 按最长边算自适应尺寸，保证大图小图标签都看得清
    base = max(W, H)
    box_width = max(MIN_BOX_WIDTH, round(base * BOX_WIDTH_RATIO))
    font = load_font(max(MIN_FONT_SIZE, round(base * FONT_SIZE_RATIO)))

    for cid, cx, cy, bw, bh in boxes:
        color = CLASS_COLORS.get(cid, (255, 255, 255))

        # YOLO 归一化中心点 -> 像素左上/右下
        x1 = (cx - bw / 2) * W
        y1 = (cy - bh / 2) * H
        x2 = (cx + bw / 2) * W
        y2 = (cy + bh / 2) * H

        # 裁到图像边界内，避免画出画布外
        x1, x2 = max(0, min(x1, W - 1)), max(0, min(x2, W - 1))
        y1, y2 = max(0, min(y1, H - 1)), max(0, min(y2, H - 1))

        width = box_width + max(2, box_width // 2) if cid == target_cls else box_width
        draw.rectangle([x1, y1, x2, y2], outline=color, width=width)

        # 标签文字：类别 ID + 名称，便于一眼看出标的是什么
        text = f"{cid} {PROVISIONAL_NAMES.get(cid, '')}".strip()
        tb = draw.textbbox((0, 0), text, font=font)
        tw, th = tb[2] - tb[0], tb[3] - tb[1]
        pad = max(4, box_width)
        ly = y1 - th - 2 * pad
        if ly < 0:                      # 顶部放不下就画进框内
            ly = y1 + 2
        draw.rectangle([x1, ly, x1 + tw + 2 * pad, ly + th + 2 * pad], fill=color)
        draw.text((x1 + pad, ly + pad - tb[1]), text, fill=(0, 0, 0), font=font)

    return img


def main():
    ap = argparse.ArgumentParser(description="绘制 YOLO 标注框用于人工复核")
    ap.add_argument("--dataset", required=True, help="YOLO 数据集根目录（含 images/ 和 labels/）")
    ap.add_argument("--out", required=True, help="输出目录")
    ap.add_argument("--per-class", type=int, default=20, help="每类抽多少张（默认 20）")
    ap.add_argument("--seed", type=int, default=42, help="随机种子，保证可复现")
    args = ap.parse_args()

    ds = Path(args.dataset)
    out = Path(args.out)
    if not (ds / "images").is_dir():
        sys.exit(f"[错误] 找不到 {ds/'images'}")

    # ---- 1. 扫描全部标签，建立 类别 -> [(split, 图像路径, 标签路径)] 索引 ----
    by_class = defaultdict(list)
    inst_count = Counter()
    issues = []
    pairs = 0

    for split in SPLITS:
        img_dir = ds / "images" / split
        lbl_dir = ds / "labels" / split
        if not img_dir.is_dir():
            continue

        for img_path in sorted(img_dir.iterdir()):
            if img_path.suffix.lower() not in IMAGE_EXTS:
                continue
            lbl_path = lbl_dir / (img_path.stem + ".txt")
            if not lbl_path.exists():
                issues.append(f"[缺标签] {split}/{img_path.name}")
                continue

            boxes, bad = read_label(lbl_path)
            for b in bad:
                issues.append(f"[标签异常] {split}/{lbl_path.name}: {b}")

            present = set()
            for cid, cx, cy, bw, bh in boxes:
                inst_count[cid] += 1
                present.add(cid)
                # 坐标越界检查
                if not (0 <= cx <= 1 and 0 <= cy <= 1) or bw <= 0 or bh <= 0:
                    issues.append(f"[框越界] {split}/{lbl_path.name}: cls={cid} {cx:.3f},{cy:.3f},{bw:.3f},{bh:.3f}")
                if cid < 0 or cid > 3:
                    issues.append(f"[类别越界] {split}/{lbl_path.name}: cls={cid}")
            if not boxes:
                issues.append(f"[空标签] {split}/{lbl_path.name}")
            for cid in present:
                by_class[cid].append((split, img_path, lbl_path))
            pairs += 1

    # ---- 2. 报告数据集统计 ----
    print("=" * 62)
    print(f"数据集: {ds}")
    print(f"图像/标签配对: {pairs} 组")
    print(f"覆盖类别: {sorted(by_class)}")
    print("-" * 62)
    print(f"{'类别ID':<10}{'实例数':<10}{'含该类图像数':<14}{'暂定名称(未确认)'}")
    for cid in sorted(by_class):
        print(f"{cid:<10}{inst_count[cid]:<10}{len(by_class[cid]):<14}{PROVISIONAL_NAMES.get(cid, '')}")
    print("=" * 62)

    # ---- 3. 每类随机抽样并绘制 ----
    rng = random.Random(args.seed)
    out.mkdir(parents=True, exist_ok=True)
    total_written = 0

    for cid in sorted(by_class):
        pool = by_class[cid]
        n = min(args.per_class, len(pool))
        picked = rng.sample(pool, n) if n < len(pool) else list(pool)

        cls_dir = out / f"cls{cid}"
        cls_dir.mkdir(parents=True, exist_ok=True)

        for split, img_path, lbl_path in picked:
            try:
                img = Image.open(img_path).convert("RGB")
            except Exception as e:
                print(f"  [跳过] 打不开 {img_path.name}: {e}")
                continue

            boxes, _ = read_label(lbl_path)
            draw_boxes(img, boxes, target_cls=cid)

            dst = cls_dir / f"{split}_{img_path.name}"
            img.save(dst, quality=88)
            total_written += 1

        print(f"cls{cid} ({PROVISIONAL_NAMES.get(cid,''):<16}) 抽样 {n} 张 -> {cls_dir}")

    # ---- 4. 写图例说明 ----
    readme = out / "_README.txt"
    lines = [
        "本目录由 tools/preview_labels.py 生成，用于人工复核 YOLO 标注的类别语义。",
        f"数据集: {ds}",
        f"抽样: 每类 {args.per_class} 张, 随机种子 {args.seed}",
        "",
        "框颜色 -> 类别ID:",
    ]
    for cid in sorted(by_class):
        r, g, b = CLASS_COLORS.get(cid, (255, 255, 255))
        lines.append(f"  ID {cid}  RGB({r},{g},{b})  {PROVISIONAL_NAMES.get(cid,'')}")
    lines += [
        "",
        "类别名称已通过文件名交叉比对确认（与 Dataset_4_clases 一致率 82%~99%）。",
        "目标类别的框线更粗; 图中同时画出了所有类别的框, 便于发现漏标/错标。",
        "",
        f"共输出 {total_written} 张图。",
    ]
    readme.write_text("\n".join(lines), encoding="utf-8")

    # ---- 5. 质量问题汇总 ----
    print("-" * 62)
    if issues:
        print(f"发现 {len(issues)} 个数据质量问题，前 20 条：")
        for s in issues[:20]:
            print("  " + s)
        (out / "_issues.txt").write_text("\n".join(issues), encoding="utf-8")
        print(f"  ... 完整列表见 {out/'_issues.txt'}")
    else:
        print("未发现标签格式/坐标问题 ✓")

    print("-" * 62)
    print(f"完成：共输出 {total_written} 张图到 {out}")


if __name__ == "__main__":
    main()
