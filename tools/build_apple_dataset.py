#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
build_apple_dataset.py — 构建苹果损伤检测 YOLO 数据集（8:2）

筛选口径：保留文件名能在 Dataset_4_clases 中找到的样本（3796 张），
         剔除后补进 YOLO、无原始来源的 204 张。

关键处理：**重复组不跨集**
  Roboflow 导出时把同一张图重命名成了两个名字（`apple (111)` 与
  `apple--111-_jpg.rf.<hash>`），共 202 对。原数据集已因此产生 train/val
  泄漏（58 对跨集）。本脚本按「内容哈希 + 文件名归一化」建重复组，
  同一组只进同一个 split。

类别映射（已通过文件名交叉比对确认，一致率 82%~99%）：
  0 = healthy      <- sanas_1000
  1 = wound_bite   <- herida_y_picadura
  2 = rotten       <- podrida
  3 = burn_other   <- quemadura_y_otros
"""

import argparse
import hashlib
import random
import re
import shutil
from collections import Counter, defaultdict
from pathlib import Path

# ---------------------------------------------------------------- 配置
FOLDER2CLS = {
    "sanas_1000": 0,
    "herida_y_picadura": 1,
    "podrida": 2,
    "quemadura_y_otros": 3,
}
CLASS_NAMES = ["healthy", "wound_bite", "rotten", "burn_other"]
FOLDER_DESC = {
    0: "sanas_1000 (健康的)",
    1: "herida_y_picadura (伤口/虫咬)",
    2: "podrida (腐烂)",
    3: "quemadura_y_otros (烧伤及其他)",
}
SPLITS = ["train", "val", "test"]
IMAGE_EXTS = {".jpg", ".jpeg", ".png", ".bmp", ".webp"}

# Roboflow 重命名格式： apple (111).jpg -> apple--111-_jpg.rf.<md5>
RF_PAT = re.compile(r"^(.*)--(\d+)-_jpg\.rf\.[0-9a-f]+$")

TRAIN_RATIO = 0.8
SEED = 42


class DSU:
    """并查集，用于把重复图归组"""

    def __init__(self):
        self.p = {}

    def find(self, x):
        self.p.setdefault(x, x)
        while self.p[x] != x:
            self.p[x] = self.p[self.p[x]]
            x = self.p[x]
        return x

    def union(self, a, b):
        ra, rb = self.find(a), self.find(b)
        if ra != rb:
            self.p[rb] = ra


def read_label(path):
    ids = []
    for line in path.read_text(encoding="utf-8", errors="replace").splitlines():
        p = line.split()
        if p:
            try:
                ids.append(int(float(p[0])))
            except ValueError:
                pass
    return ids


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--dataset", required=True)
    ap.add_argument("--sources", required=True, help="Dataset_4_clases 目录")
    ap.add_argument("--out", required=True)
    ap.add_argument("--train-ratio", type=float, default=TRAIN_RATIO)
    ap.add_argument("--seed", type=int, default=SEED)
    args = ap.parse_args()

    ds = Path(args.dataset)
    src_root = Path(args.sources)
    out = Path(args.out)

    # ---- 1. 收集源目录 -> 类别 ----
    stem2folders = defaultdict(set)
    for d in sorted(src_root.iterdir()):
        if d.is_dir() and d.name in FOLDER2CLS:
            for f in d.iterdir():
                if f.is_file() and f.suffix.lower() in IMAGE_EXTS:
                    stem2folders[f.stem].add(FOLDER2CLS[d.name])

    # ---- 2. 收集 YOLO 数据 ----
    recs = {}          # stem -> dict(img, label, ids)
    for split in SPLITS:
        idir, ldir = ds / "images" / split, ds / "labels" / split
        if not idir.is_dir():
            continue
        for img in idir.iterdir():
            if img.suffix.lower() not in IMAGE_EXTS:
                continue
            lbl = ldir / (img.stem + ".txt")
            if not lbl.exists():
                continue
            recs[img.stem] = {
                "img": img, "label": lbl,
                "ids": read_label(lbl), "orig_split": split,
            }

    matched = {s: r for s, r in recs.items() if s in stem2folders}
    dropped = len(recs) - len(matched)

    # ---- 3. 建重复组（并查集）----
    dsu = DSU()
    for s in matched:
        dsu.find(s)

    # (a) 内容完全相同
    h2stem = defaultdict(list)
    for s, r in matched.items():
        h = hashlib.md5(r["img"].read_bytes()).hexdigest()
        h2stem[h].append(s)
    for v in h2stem.values():
        for x in v[1:]:
            dsu.union(v[0], x)

    # (b) rf 重命名对： apple--111-_jpg.rf.<hash> <-> apple (111)
    by_base = defaultdict(list)
    for s in matched:
        m = RF_PAT.match(s)
        by_base[m.group(1) + " (" + m.group(2) + ")" if m else s].append(s)
    for v in by_base.values():
        for x in v[1:]:
            dsu.union(v[0], x)

    groups = defaultdict(list)
    for s in matched:
        groups[dsu.find(s)].append(s)

    # ---- 3b. 剔除标签冲突的重复组 ----
    # 同一张照片的两个裁切版本标注不一致时，无法判断哪个对，整组丢弃。
    def _ids(stem):
        return tuple(sorted(set(matched[stem]["ids"])))

    dup_groups = {g: m for g, m in groups.items() if len(m) > 1}
    conflict = []          # [(members, {label_sets})]
    for g, m in dup_groups.items():
        sets = {_ids(x) for x in m}
        if len(sets) > 1:
            conflict.append((m, sets))

    dropped_conflict = 0
    for m, _sets in conflict:
        for s in m:
            del matched[s]
        del groups[dsu.find(m[0])]
        dropped_conflict += len(m)

    # 重新统计剔除冲突后剩下的重复组（上面的 dup_groups 含被删的那些）
    dup_groups = {g: m for g, m in groups.items() if len(m) > 1}
    print(f"[before split] dropped {len(conflict)} conflicting groups, "
          f"{dropped_conflict} images; {len(dup_groups)} dup groups remain")

    # ---- 4. 定主类别（用于分层）----
    def primary(s):
        ids = matched[s]["ids"]
        if len(set(ids)) == 1:
            return ids[0]
        fs = stem2folders[s]
        for c in fs:
            if c in ids:
                return c
        return min(ids) if ids else -1

    grp_cls = {g: primary(sorted(members)[0]) for g, members in groups.items()}

    # ---- 5. 分层 + 组不跨集 划分 ----
    rng = random.Random(args.seed)
    assign = {}          # group -> split
    for cid in sorted(set(grp_cls.values())):
        gs = [g for g, c in grp_cls.items() if c == cid]
        rng.shuffle(gs)
        total = sum(len(groups[g]) for g in gs)
        want_val = total - int(round(total * args.train_ratio))
        got = 0
        for g in gs:
            if got < want_val:
                assign[g] = "val"
                got += len(groups[g])
            else:
                assign[g] = "train"
        # 修正：若 val 明显超出，把多出来的组挪回 train
        for g in reversed(gs):
            if got - len(groups[g]) >= want_val and assign[g] == "val":
                assign[g] = "train"
                got -= len(groups[g])

    # ---- 6. 落盘 ----
    for split in ["train", "val"]:
        (out / "images" / split).mkdir(parents=True, exist_ok=True)
        (out / "labels" / split).mkdir(parents=True, exist_ok=True)

    stats = {"train": Counter(), "val": Counter()}
    n_img = Counter()
    dup_moved = 0

    for g, members in groups.items():
        sp = assign[g]
        for s in members:
            r = matched[s]
            shutil.copy2(r["img"], out / "images" / sp / r["img"].name)
            shutil.copy2(r["label"], out / "labels" / sp / (r["img"].stem + ".txt"))
            for i in set(r["ids"]):
                stats[sp][i] += 1
            n_img[sp] += 1
            if r["orig_split"] != sp:
                dup_moved += 1

    # ---- 7. data.yaml / labels.txt ----
    (out / "data.yaml").write_text(
        "path: .\n"
        "train: images/train\n"
        "val: images/val\n"
        "nc: 4\n"
        "names:\n"
        + "".join(f"  {i}: {n}\n" for i, n in enumerate(CLASS_NAMES)),
        encoding="utf-8",
    )
    (out / "apple_labels.txt").write_text(
        "".join(f"{i} {n}\n" for i, n in enumerate(CLASS_NAMES)), encoding="utf-8"
    )

    # ---- 8. 报告 ----
    # dup_groups / conflict 在上面的 3b 步骤已经算好（冲突组已从 groups 中移除）
    lines = [
        "# 苹果损伤检测数据集 v1（8:2）",
        "",
        f"- 数据源: `{ds}`",
        f"- 来源目录: `{src_root}`",
        f"- 随机种子: {args.seed}",
        "",
        "## 筛选口径",
        "",
        f"保留文件名能在 `Dataset_4_clases` 中找到的样本，剔除后补的 **{dropped}** 张。",
        "",
        "## 类别映射（已确认）",
        "",
        "| ID | 名称 | 原始目录 | 交叉比对一致率 |",
        "| --- | --- | --- | --- |",
        "| 0 | healthy | sanas_1000 | 91.3% |",
        "| 1 | wound_bite | herida_y_picadura | 82.5% |",
        "| 2 | rotten | podrida | 98.8% |",
        "| 3 | burn_other | quemadura_y_otros | 95.9% |",
        "",
        "## 划分结果",
        "",
        "| split | 图像数 | 占比 |",
        "| --- | ---: | ---: |",
        f"| train | {n_img['train']} | {n_img['train']/sum(n_img.values())*100:.1f}% |",
        f"| val | {n_img['val']} | {n_img['val']/sum(n_img.values())*100:.1f}% |",
        f"| 合计 | {sum(n_img.values())} | 100% |",
        "",
        "## 各类实例数",
        "",
        "| ID | 名称 | train | val | 合计 |",
        "| --- | --- | ---: | ---: | ---: |",
    ]
    for i, n in enumerate(CLASS_NAMES):
        lines.append(f"| {i} | {n} | {stats['train'][i]} | {stats['val'][i]} | {stats['train'][i]+stats['val'][i]} |")

    lines += [
        "",
        "## 重复组处理",
        "",
        "Roboflow 导出时把同一张原始照片存成了两个名字"
        "（`apple (111)` 与 `apple--111-_jpg.rf.<hash>`），两者取景/裁切不同，"
        "但拍的是同一张照片。共检出重复组 "
        f"**{len(dup_groups) + len(conflict)}** 个。",
        "",
        f"- **剔除标签冲突组 {len(conflict)} 个（{dropped_conflict} 张）**："
        "同一张照片的两个版本标注不一致，无法判断孰对，整组丢弃。",
        f"- 其余 **{len(dup_groups)}** 组：强制整组进同一个 split，避免 train/val 泄漏。",
        "",
        f"原数据集中有 **{dup_moved}** 张图的归属被本脚本调整过。",
    ]
    if conflict:
        lines += ["", "### 标签冲突明细（前 25 组）", ""]
        for m, sets in conflict[:25]:
            lines.append(f"- `{m[0]}` -> {sorted(sets)}")

    (out / "DATASET_REPORT.md").write_text("\n".join(lines) + "\n", encoding="utf-8")

    # ---- 控制台输出 ----
    print("=" * 58)
    print(f"总图像 {sum(n_img.values())}  (原 {len(recs)}, 剔除 {dropped})")
    print(f"train {n_img['train']}   val {n_img['val']}   "
          f"比例 {n_img['train']/sum(n_img.values())*100:.1f}:{n_img['val']/sum(n_img.values())*100:.1f}")
    print("-" * 58)
    print(f"{'ID':<5}{'name':<14}{'train':>8}{'val':>8}{'total':>8}")
    for i, n in enumerate(CLASS_NAMES):
        print(f"{i:<5}{n:<14}{stats['train'][i]:>8}{stats['val'][i]:>8}{stats['train'][i]+stats['val'][i]:>8}")
    print("=" * 58)
    print(f"重复组 {len(dup_groups)} 个 / {sum(len(m) for m in dup_groups.values())} 张, 标签冲突 {len(conflict)} 组")
    print(f"输出: {out}")


if __name__ == "__main__":
    main()
