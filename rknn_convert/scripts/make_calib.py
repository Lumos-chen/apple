#!/usr/bin/env python3
"""为 INT8 量化挑校准图片，生成 dataset.txt。

RKNN 的 INT8 量化是「用一批真实图片跑一遍，统计每层激活值的分布，再定 scale」。
所以校准集必须**贴近部署时真实看到的分布**。

做法：按「图片里出现了哪几类」分层抽样，保证 4 个类都被覆盖到，
而不是随便抽 100 张（那样可能 90% 都是 healthy，wound_bite 的激活范围就采不准）。

用法：
    python make_calib.py --num 100
"""

import argparse
import os
import random
import re
import shutil

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

CLASSES = ["healthy", "wound_bite", "rotten", "burn_other"]


def safe_name(name: str, used: set) -> str:
    """把文件名里 RKNN 不接受的字符换掉，并保证不重名。

    ⚠️ RKNN 读 dataset.txt 时是**按空白切分**每一行的，
       所以 `descarga (10).jpg` 会被切成 `descarga` + `(10).jpg`，
       前半截没有扩展名 -> ValueError: Not support file_ext = in file '.../descarga'。
       括号、空格、中文都得换掉。
    """
    stem, ext = os.path.splitext(name)
    stem = re.sub(r"[^A-Za-z0-9._-]+", "_", stem).strip("_") or "img"
    cand = stem + ext.lower()
    n = 1
    while cand in used:
        n += 1
        cand = f"{stem}_{n}{ext.lower()}"
    used.add(cand)
    return cand


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--src", default="/mnt/c/Users/Administrator/Desktop/linux应用/apple_yolo_v1")
    ap.add_argument("--out", default=os.path.join(ROOT, "calib"))
    ap.add_argument("--num", type=int, default=100, help="校准图片张数")
    ap.add_argument("--seed", type=int, default=0)
    args = ap.parse_args()

    img_dir = os.path.join(args.src, "images", "train")
    lbl_dir = os.path.join(args.src, "labels", "train")
    if not os.path.isdir(img_dir):
        print(f"[FAIL] 找不到 {img_dir}")
        return 1

    # 每张图 -> 它包含的类别集合
    buckets = {}
    for name in sorted(os.listdir(lbl_dir)):
        if not name.endswith(".txt"):
            continue
        stem = name[:-4]
        img = None
        for ext in (".jpg", ".jpeg", ".png"):
            cand = os.path.join(img_dir, stem + ext)
            if os.path.isfile(cand):
                img = cand
                break
        if not img:
            continue
        with open(os.path.join(lbl_dir, name)) as f:
            cls = sorted({int(line.split()[0]) for line in f if line.strip()})
        if not cls:
            continue
        buckets.setdefault(tuple(cls), []).append(img)

    print(f"找到 {sum(len(v) for v in buckets.values())} 张有标注的图，"
          f"分 {len(buckets)} 种类别组合：")
    for k, v in sorted(buckets.items(), key=lambda x: -len(x[1])):
        print(f"  类别 {k} -> {len(v)} 张")

    # 按比例分配名额，每个组合至少 1 张
    rng = random.Random(args.seed)
    total = sum(len(v) for v in buckets.values())
    picked = []
    for k, v in sorted(buckets.items()):
        quota = max(1, round(args.num * len(v) / total))
        quota = min(quota, len(v))
        picked += rng.sample(v, quota)
    rng.shuffle(picked)
    picked = picked[: args.num]

    # 落盘
    out_img = os.path.join(args.out, "images")
    if os.path.isdir(out_img):
        shutil.rmtree(out_img)
    os.makedirs(out_img, exist_ok=True)

    list_path = os.path.join(args.out, "dataset.txt")
    used = set()
    with open(list_path, "w") as f:
        for src in picked:
            dst = os.path.join(out_img, safe_name(os.path.basename(src), used))
            shutil.copy2(src, dst)
            f.write(dst + "\n")

    # 统计抽中的类别覆盖
    cover = {c: 0 for c in range(len(CLASSES))}
    for p in picked:
        stem = os.path.splitext(os.path.basename(p))[0]
        lp = os.path.join(lbl_dir, stem + ".txt")
        with open(lp) as f:
            for line in f:
                if line.strip():
                    cover[int(line.split()[0])] += 1

    print(f"\n[OK] 抽出 {len(picked)} 张 -> {out_img}")
    print(f"[OK] 清单 -> {list_path}")
    print("\n类别覆盖（出现次数）：")
    for i, c in enumerate(CLASSES):
        print(f"  {i} {c:12} {cover[i]}")
    return 0


if __name__ == "__main__":
    raise SystemExit(main())
