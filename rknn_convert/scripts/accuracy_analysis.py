#!/usr/bin/env python3
"""逐层精度分析：ONNX（golden）vs RKNN 模拟器，看每一层输出差多少。

原理：RKNN-Toolkit2 把 ONNX 用 onnxruntime 跑一遍当作「金标准」，
再用自己的模拟器跑一遍 RKNN 模型，然后**逐层比对两者的输出张量**，
算出每层的余弦相似度（cosine similarity）和欧氏距离。

    cosine ≈ 1.0   这一层基本无损
    cosine < 0.99  这一层开始失真，值得盯
    cosine < 0.95  危险，通常是量化的锅，或者前面某层误差被放大了

输出：reports/accuracy_<dtype>/error_analysis.txt

说明：这是**纯 PC 模拟**，不碰板子。target=None 表示只跑模拟器，
      所有计算都在 x86 上完成，所以能拿到逐层中间结果。

用法：
    python accuracy_analysis.py --dtype fp16
    python accuracy_analysis.py --dtype int8
"""

import argparse
import os
import sys

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", default=os.path.join(ROOT, "models", "best_opset12.onnx"))
    ap.add_argument("--dtype", choices=["fp16", "int8"], default="fp16")
    ap.add_argument("--dataset", default=os.path.join(ROOT, "calib", "dataset.txt"))
    ap.add_argument("--num", type=int, default=5, help="参与分析的图片张数")
    ap.add_argument("--outdir", default=None)
    args = ap.parse_args()

    outdir = args.outdir or os.path.join(ROOT, "reports", f"accuracy_{args.dtype}")
    os.makedirs(outdir, exist_ok=True)

    # 取前 N 张校准图作为分析输入
    with open(args.dataset) as f:
        images = [ln.strip() for ln in f if ln.strip()]
    if not images:
        print(f"[FAIL] 校准清单是空的: {args.dataset}", file=sys.stderr)
        return 1
    images = images[: args.num]
    for p in images:
        if not os.path.isfile(p):
            print(f"[FAIL] 图片不存在: {p}", file=sys.stderr)
            return 1

    log_path = os.path.join(ROOT, "logs", f"accuracy_{args.dtype}.log")
    os.makedirs(os.path.dirname(log_path), exist_ok=True)

    # fd 级重定向（RKNN 的日志是 C++ 层写的，sys.stdout 替身抓不到）
    saved = (os.dup(1), os.dup(2))
    log_fd = os.open(log_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    os.dup2(log_fd, 1)
    os.dup2(log_fd, 2)

    def finish(code):
        sys.stdout.flush()
        sys.stderr.flush()
        os.dup2(saved[0], 1)
        os.dup2(saved[1], 2)
        os.close(log_fd)
        print(f"[{'OK' if code == 0 else 'FAIL'}] 日志: {log_path}")
        return code

    from rknn.api import RKNN

    quant = args.dtype == "int8"
    print(f"# dtype={args.dtype}  images={len(images)}  outdir={outdir}")

    rknn = RKNN(verbose=False)
    rknn.config(mean_values=[[0, 0, 0]], std_values=[[255, 255, 255]],
                target_platform="rk3588")

    ret = rknn.load_onnx(model=args.onnx)
    if ret != 0:
        print(f"[FAIL] load_onnx = {ret}")
        return finish(ret)

    kw = {"do_quantization": quant}
    if quant:
        kw["dataset"] = args.dataset
    ret = rknn.build(**kw)
    if ret != 0:
        print(f"[FAIL] build = {ret}")
        return finish(ret)

    # target=None -> 只在 PC 模拟器上跑，拿得到逐层中间张量
    ret = rknn.accuracy_analysis(inputs=images, output_dir=outdir, target=None)
    print(f"\n>>> accuracy_analysis 返回: {ret}  (0 = 成功)")

    rknn.release()
    return finish(0 if ret == 0 else ret)


if __name__ == "__main__":
    sys.exit(main())
