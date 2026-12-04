#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
train.py —— 苹果损伤检测 YOLOv8n：训练 / 验证 / 导出 ONNX

对应设计文档 rk-fruit-quality-project-design.md 第 9.1 节。

用法（在 yoloapple 环境里跑）：
    python train.py                 # 完整流程：训练 -> 验证 -> 导出 ONNX
    python train.py --no-export     # 只训练 + 验证
    python train.py --val-only      # 只验证（用已经训练好的权重，不重新训练）
    python train.py --export-only   # 只导出 ONNX

改路径和超参只需要动下面的「配置区」，代码部分不用碰。
"""

import argparse
import shutil
import sys
from pathlib import Path

# ============================================================================
#  配置区 —— 所有路径和参数都在这里改
# ============================================================================

# ---------------------------------------------------------------- 输入
# 数据集描述文件。里面写着图片在哪个目录、有几个类别、类别叫什么。
# 注意：这个 yaml 里的 path 字段必须是绝对路径（ultralytics 会把相对路径
#      解析到 DATASETS_DIR 而不是 yaml 所在目录，写 `.` 会直接找不到数据）。
DATASET_YAML = r"C:\Users\Administrator\Desktop\linux应用\apple_yolo_v1\apple.yaml"

# 预训练权重。用 COCO 上训好的 yolov8n 做迁移学习，比从零训练收敛快得多。
# 本机 GitHub 连不上，无法自动下载，所以用本地这个文件。
PRETRAINED = r"C:\Users\Administrator\Desktop\linux应用\yolov8n.pt"

# ---------------------------------------------------------------- 输出
# 所有训练产物都放这里。放 D 盘是因为 C 盘只剩 19GB。
OUTPUT_DIR = r"D:\apple_runs"

# 本次实验的名字，决定产物落在 OUTPUT_DIR\RUN_NAME\ 下。
# 换个名字就是一次新实验，不会覆盖旧的。
RUN_NAME = "apple_yolov8n"

# ---------------------------------------------------------------- 训练超参
EPOCHS = 100        # 训练轮数
IMGSZ = 640         # 输入尺寸，和设计文档、板端 RKNN 输入保持一致
BATCH = 16          # 批大小。RTX 2070 8GB 上 16 很宽松，可试 32
DEVICE = 0          # 0 = 第一块 GPU；填 'cpu' 则用 CPU（极慢）
WORKERS = 4         # 数据加载进程数。Windows 上别开太大
SEED = 0            # 随机种子，保证可复现
PATIENCE = 30       # 连续 30 轮没提升就早停

# ---------------------------------------------------------------- 导出
EXPORT_ONNX = True  # 训练完是否顺便导出 ONNX（量化要用，见「模型训练及量化.md」）
OPSET = 12          # ONNX 算子集版本。RKNN-Toolkit2 对 12 支持最稳

# ============================================================================
#  以下不用改
# ============================================================================

CLASS_NAMES = ["healthy", "wound_bite", "rotten", "burn_other"]


def hr(ch="=", n=74):
    print(ch * n)


def banner():
    """把所有输入/输出路径打印出来，跑之前一眼就能确认对不对。"""
    run_dir = Path(OUTPUT_DIR) / RUN_NAME
    hr()
    print("  苹果损伤检测 YOLOv8n —— 训练流程")
    hr()
    print("【输入】")
    print(f"  数据集 yaml    {DATASET_YAML}")
    print(f"  预训练权重     {PRETRAINED}")
    print()
    print("【输出】")
    print(f"  产物根目录     {run_dir}")
    print(f"    ├─ weights/best.pt      验证指标最好的权重 ← 后续量化用这个")
    print(f"    ├─ weights/last.pt      最后一轮的权重（续训用）")
    print(f"    ├─ results.csv          每轮的各项指标")
    print(f"    ├─ confusion_matrix.png 混淆矩阵（看四类互相混淆的情况）")
    print(f"    └─ PR_curve.png 等      各类曲线")
    print()
    print("【超参】")
    print(f"  epochs={EPOCHS}  imgsz={IMGSZ}  batch={BATCH}  device={DEVICE}"
          f"  workers={WORKERS}  seed={SEED}  patience={PATIENCE}")
    print()
    hr()
    return run_dir


def preflight():
    """训练前的检查。任何一条不过就直接退出，别等跑一半才发现。"""
    print("【检查】")

    ok = True

    if not Path(DATASET_YAML).is_file():
        print(f"  [FAIL] 数据集 yaml 不存在：{DATASET_YAML}")
        ok = False
    if not Path(PRETRAINED).is_file():
        print(f"  [FAIL] 预训练权重不存在：{PRETRAINED}")
        ok = False
    if not ok:
        sys.exit(1)
    print(f"  [OK] 数据集 yaml 和预训练权重都在")

    # 显存 / GPU
    import torch
    if str(DEVICE) != "cpu":
        if torch.cuda.is_available():
            print(f"  [OK] GPU: {torch.cuda.get_device_name(0)}  "
                  f"({torch.cuda.get_device_properties(0).total_memory / 1024**3:.1f} GB)")
        else:
            print("  [FAIL] 指定了 device=0 但 CUDA 不可用，改成 'cpu' 或者修好驱动")
            sys.exit(1)
    else:
        print("  [WARN] device='cpu'，会用 CPU 训练，非常慢")

    # 数据集能不能被 ultralytics 正确解析（这一步能提前发现 yaml 路径写错）
    from ultralytics.data.utils import check_det_dataset
    d = check_det_dataset(DATASET_YAML)
    print(f"  [OK] 数据集解析成功：nc={d['nc']}  names={d['names']}")
    print(f"      train 目录   {d['train']}")
    print(f"      val   目录   {d['val']}")

    # 图/标签配对
    for split in ("train", "val"):
        root = Path(d[split])
        ldir = root.parent.parent / "labels" / root.name
        imgs = [p for p in root.rglob("*") if p.suffix.lower() in {".jpg", ".jpeg", ".png"}]
        missing = [p for p in imgs if not (ldir / (p.stem + ".txt")).exists()]
        if missing:
            print(f"  [FAIL] {split} 里有 {len(missing)} 张图没有对应标签，例如 {missing[0].name}")
            ok = False
        else:
            print(f"  [OK] {split}: {len(imgs)} 张图，标签齐全")

    if not ok:
        sys.exit(1)
    print()


def train(run_dir):
    from ultralytics import YOLO

    print("【训练】")
    model = YOLO(PRETRAINED)
    model.train(
        data=DATASET_YAML,
        epochs=EPOCHS,
        imgsz=IMGSZ,
        batch=BATCH,
        device=DEVICE,
        workers=WORKERS,
        seed=SEED,
        patience=PATIENCE,
        project=OUTPUT_DIR,
        name=RUN_NAME,
        exist_ok=True,   # 允许同名实验，直接覆盖，不会生成 apple_yolov8n2 这种目录
        plots=True,      # 生成混淆矩阵、PR 曲线等图
        val=True,        # 每轮跑验证
        cache=False,     # 千万别开！这数据集解码后 39.4GB，会撑爆硬盘/内存
    )
    print()
    return run_dir / "weights" / "best.pt"


def validate(weights, run_dir=None):
    from ultralytics import YOLO

    # 验证结果也写回本次实验目录，别让它落到默认的 runs/detect/val 去
    weights = Path(weights)
    if run_dir is None:
        run_dir = weights.parent.parent        # <RUN_NAME>/weights/best.pt -> <RUN_NAME>

    print("【验证】")
    model = YOLO(weights)
    metrics = model.val(
        data=DATASET_YAML,
        imgsz=IMGSZ,
        batch=BATCH,
        device=DEVICE,
        workers=WORKERS,
        project=str(run_dir.parent),
        name=run_dir.name,
        exist_ok=True,
    )

    print()
    print("  各类指标：")
    print(f"    {'类别':<14}{'P':>9}{'R':>9}{'mAP50':>9}{'mAP50-95':>11}")
    names = metrics.names
    for i, c in enumerate(metrics.box.ap_class_index):
        p, r, ap50, ap = metrics.box.class_result(i)
        print(f"    {names[c]:<14}{p:>9.3f}{r:>9.3f}{ap50:>9.3f}{ap:>11.3f}")
    print(f"    {'全部':<14}{metrics.box.mp:>9.3f}{metrics.box.mr:>9.3f}"
          f"{metrics.box.map50:>9.3f}{metrics.box.map:>11.3f}")
    print()
    return metrics


def export_onnx(weights):
    from ultralytics import YOLO

    print("【导出 ONNX】")
    print("  （第一次导出会自动 pip 装 onnx / onnxsim，需要联网）")
    model = YOLO(weights)
    path = model.export(
        format="onnx",
        imgsz=IMGSZ,
        opset=OPSET,
        simplify=True,
        dynamic=False,   # RKNN 用固定 shape
    )
    print(f"  [OK] {path}")
    print()
    return Path(path)


def summary(run_dir, weights, onnx_path=None):
    hr()
    print("  完成。产物清单：")
    hr()
    for p in sorted(run_dir.rglob("*")):
        if p.is_file():
            rel = p.relative_to(run_dir)
            size = p.stat().st_size / 1024
            unit = "KB"
            if size > 1024:
                size, unit = size / 1024, "MB"
            print(f"    {str(rel):<34}{size:>8.1f} {unit}")
    if onnx_path and Path(onnx_path).exists():
        print(f"    [ONNX] {onnx_path}  "
              f"{Path(onnx_path).stat().st_size/1024**2:.1f} MB")
    print()
    hr()
    print("  下一步（量化成 RK3588 用的 RKNN）：见 模型训练及量化.md")
    print(f"  要量化的权重就是：{weights}")
    hr()


def main():
    ap = argparse.ArgumentParser(description="苹果损伤检测 YOLOv8n 训练流程")
    ap.add_argument("--no-export", action="store_true", help="不导出 ONNX")
    ap.add_argument("--val-only", action="store_true", help="只验证，用已有权重")
    ap.add_argument("--export-only", action="store_true", help="只导出 ONNX")
    ap.add_argument("--weights", help="搭配 --val-only/--export-only 指定权重路径")
    args = ap.parse_args()

    run_dir = banner()
    preflight()

    weights = Path(OUTPUT_DIR) / RUN_NAME / "weights" / "best.pt"

    if args.val_only:
        if args.weights:
            weights = Path(args.weights)
        if not weights.exists():
            sys.exit(f"找不到权重 {weights}，先训练一次")
        validate(weights)
        return

    if args.export_only:
        if args.weights:
            weights = Path(args.weights)
        if not weights.exists():
            sys.exit(f"找不到权重 {weights}，先训练一次")
        export_onnx(weights)
        return

    weights = train(run_dir)
    validate(weights, run_dir)

    onnx_path = None
    if EXPORT_ONNX and not args.no_export:
        onnx_path = export_onnx(weights)

    summary(run_dir, weights, onnx_path)


if __name__ == "__main__":
    main()
