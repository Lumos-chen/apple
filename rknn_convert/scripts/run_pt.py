#!/usr/bin/env python3
"""pt 基线：用 ultralytics 直接跑 best.pt，作为其他三路的参照。

**在 Windows 的 `yoloapple` 环境里跑**，不是 WSL —— 因为 ultralytics/torch
装在那边：

    D:\\softwarepackage\\Anaconda3\\envs\\yoloapple\\python.exe run_pt.py --num 20

它还把测试图片清单写进 JSON 的 image_list 字段，
run_baselines.py 会沿用它，这样四路跑的**逐字节是同一批图**。
"""

import argparse
import json
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
sys.path.insert(0, HERE)

from yolo_post import CLASSES  # noqa: E402


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--weights",
                    default=r"D:\apple_runs\apple_yolov8n\weights\best.pt")
    ap.add_argument("--src",
                    default=r"C:\Users\Administrator\Desktop\linux应用\apple_yolo_v1")
    ap.add_argument("--num", type=int, default=20)
    ap.add_argument("--seed", type=int, default=1,
                    help="必须和 run_baselines.pick_images 的默认 seed 一致")
    ap.add_argument("--conf", type=float, default=0.25)
    ap.add_argument("--iou", type=float, default=0.45)
    ap.add_argument("--out", default=os.path.join(ROOT, "reports", "baselines", "pt.json"))
    args = ap.parse_args()

    os.makedirs(os.path.dirname(args.out), exist_ok=True)

    # 复用同一套抽样逻辑，保证和其余三路是同一批图
    from run_baselines import pick_images
    images = pick_images(args.src, args.num, seed=args.seed)
    print(f"pt 基线：{len(images)} 张图")
    print(f"权重：{args.weights}")

    from ultralytics import YOLO
    model = YOLO(args.weights)

    out = {"weights": args.weights, "conf": args.conf, "iou": args.iou,
           "image_list": images, "images": []}

    for i, path in enumerate(images, 1):
        r = model.predict(path, imgsz=640, conf=args.conf, iou=args.iou,
                          verbose=False)[0]
        dets = []
        b = r.boxes
        if b is not None and len(b):
            xyxy = b.xyxy.cpu().numpy()
            conf = b.conf.cpu().numpy()
            cls = b.cls.cpu().numpy().astype(int)
            for box, s, c in zip(xyxy, conf, cls):
                dets.append({
                    "cls": int(c),
                    "score": round(float(s), 4),
                    "x1": round(float(box[0]), 2), "y1": round(float(box[1]), 2),
                    "x2": round(float(box[2]), 2), "y2": round(float(box[3]), 2),
                })
        name = os.path.basename(path)
        out["images"].append({"image": name, "dets": dets})
        desc = ", ".join(f"{CLASSES[d['cls']]}:{d['score']:.2f}" for d in dets) or "-"
        print(f"  [{i}/{len(images)}] {name[:40]:40} {len(dets)} 个框  {desc[:60]}")

    with open(args.out, "w", encoding="utf-8") as f:
        json.dump(out, f, indent=1, ensure_ascii=False)
    print(f"\n[OK] {args.out}")
    return 0


if __name__ == "__main__":
    sys.exit(main())
