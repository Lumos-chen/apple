# -*- coding: utf-8 -*-
"""训练前自检：确认环境、权重、数据集三样都就绪。"""

import sys
from collections import Counter
from pathlib import Path

ok = True


def line(t=""):
    print(t)


# ---- 1. 环境 ----
line("=" * 66)
line("1. ENV")
line("=" * 66)
import torch  # noqa: E402
import ultralytics  # noqa: E402
import numpy as np  # noqa: E402
import PIL  # noqa: E402
import cv2  # noqa: E402

line(f"  python      : {sys.version.split()[0]}")
line(f"  ultralytics : {ultralytics.__version__}  ({Path(ultralytics.__file__).parent})")
line(f"  torch       : {torch.__version__}")
line(f"  numpy/PIL/cv2: {np.__version__} / {PIL.__version__} / {cv2.__version__}")
line(f"  cuda avail  : {torch.cuda.is_available()}")
if torch.cuda.is_available():
    line(f"  device      : {torch.cuda.get_device_name(0)}  sm_{''.join(map(str, torch.cuda.get_device_capability(0)))}")
    line(f"  vram        : {torch.cuda.get_device_properties(0).total_memory / 1024**3:.1f} GB")
    cap = torch.cuda.get_device_capability(0)
    sm = f"sm_{cap[0]}{cap[1]}"
    if sm not in torch.cuda.get_arch_list():
        line(f"  [FAIL] {sm} 不在 torch 编译架构里: {torch.cuda.get_arch_list()}")
        ok = False
else:
    line("  [WARN] CUDA 不可用，会退回 CPU 训练（极慢）")

# ---- 2. 权重 ----
line()
line("=" * 66)
line("2. WEIGHTS")
line("=" * 66)
w = Path(r"C:\Users\Administrator\Desktop\linux应用\yolov8n.pt")
if not w.exists():
    line(f"  [FAIL] 找不到 {w}")
    ok = False
else:
    ck = torch.load(w, map_location="cpu", weights_only=False)
    m = ck["model"]
    line(f"  {w.name}  {w.stat().st_size/1024**2:.1f} MB")
    line(f"  nc={m.nc}  params={sum(x.numel() for x in m.parameters()):,}")
    line(f"  names[:3]   : {list(m.names.values())[:3]}")

# ---- 3. 数据集 ----
line()
line("=" * 66)
line("3. DATASET")
line("=" * 66)
from ultralytics.data.utils import check_det_dataset  # noqa: E402

y = Path(r"C:\Users\Administrator\Desktop\linux应用\apple_yolo_v1\apple.yaml")
d = check_det_dataset(str(y))
line(f"  yaml        : {y}")
line(f"  root        : {d['path']}")
line(f"  nc          : {d['nc']}   names={d['names']}")
line(f"  train       : {d['train']}")
line(f"  val         : {d['val']}")

for split in ("train", "val"):
    root = Path(d[split])
    imgs = [p for p in root.rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png"}]
    lbls = list((root.parent.parent / "labels" / root.name).glob("*.txt"))
    missing = [p for p in imgs if not (root.parent.parent / "labels" / root.name / (p.stem + ".txt")).exists()]
    line(f"  {split:<6} images={len(imgs):<6} labels={len(lbls):<6} missing_label={len(missing)}")
    if len(imgs) != len(lbls) or missing:
        line(f"    [FAIL] 图/标签不配对，前 3 个: {[m.name for m in missing[:3]]}")
        ok = False

# ---- 4. 类别分布 ----
line()
line("=" * 66)
line("4. CLASS DISTRIBUTION (instances)")
line("=" * 66)
names = d["names"]
for split in ("train", "val"):
    cnt = Counter()
    ldir = Path(d[split]).parent.parent / "labels" / Path(d[split]).name
    for lbl in ldir.glob("*.txt"):
        for ln in lbl.read_text(encoding="utf-8", errors="replace").splitlines():
            p = ln.split()
            if p:
                try:
                    cnt[int(float(p[0]))] += 1
                except ValueError:
                    pass
    tot = sum(cnt.values())
    line(f"  {split}: total={tot}")
    for i in range(d["nc"]):
        line(f"      {i} {names[i]:<12}{cnt[i]:>6}  {cnt[i]/tot*100:>5.1f}%")

line()
line("=" * 66)
line("RESULT: " + ("ALL CHECKS PASSED" if ok else "SOME CHECKS FAILED"))
line("=" * 66)
sys.exit(0 if ok else 1)
