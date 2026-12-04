#!/usr/bin/env python3
"""best.onnx -> RKNN，目标平台 RK3588。

用法：
    python convert_rknn.py --dtype fp16                       # ✅ 推荐
    python convert_rknn.py --dtype int8 --dataset ../calib/dataset.txt

输出：
    ../models/best_fp16.rknn  或  ../models/best_int8.rknn
    ../logs/convert_<dtype>.log   （完整的 verbose 日志，op 映射信息在这里）

环境：conda env `apple`（RKNN-Toolkit2 1.5.2）

⚠️⚠️ 别用 --dtype int8 —— 它产出的模型是坏的 ⚠️⚠️
    output0 是 [1,8,8400]：前 4 行框坐标 0~648，后 4 行类别分数 0~1，
    量级差 600 倍却在同一个张量里。RKNN 会把 output0 整体量化成 int8，
    共用一个 scale（648/255≈2.54），于是分数 0.97 -> 0.38 个量化级 -> **0**。
    类别分数全部归零，一张图都检不出来。

    更坑的是 accuracy_analysis 会报 output0 = 0.999823，看起来完美 ——
    因为余弦相似度的范数被数值大的框坐标主导，分数行全置零也拉不动它。

    INT8 要用 convert_rknn_hybrid.py（把合并点之后的尾部钉成 float16）。
    详见 ../README.md 第 6 节。

关于 mean/std —— 这个配错是精度全崩的头号原因：
    mean=[[0,0,0]], std=[[255,255,255]] 是给 **uint8 输入** 用的。
    RKNN 会在推理时替你做 (x - 0) / 255，所以下游喂图时必须直接喂
    uint8 的 RGB，绝对不能再除一次 255。
    归一化只能做一次。
"""

import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)


def main() -> int:
    ap = argparse.ArgumentParser(description="ONNX -> RKNN for RK3588")
    ap.add_argument("--onnx", default=os.path.join(ROOT, "models", "best_opset12.onnx"))
    ap.add_argument("--dtype", choices=["fp16", "int8"], default="fp16")
    ap.add_argument("--out", default=None, help="默认 ../models/best_<dtype>.rknn")
    ap.add_argument("--dataset", default=None, help="INT8 量化用的校准图片清单（每行一个路径）")
    ap.add_argument("--platform", default="rk3588")
    ap.add_argument("--log", default=None, help="默认 ../logs/convert_<dtype>.log")
    args = ap.parse_args()

    out = args.out or os.path.join(ROOT, "models", f"best_{args.dtype}.rknn")
    log_path = args.log or os.path.join(ROOT, "logs", f"convert_{args.dtype}.log")
    os.makedirs(os.path.dirname(out), exist_ok=True)
    os.makedirs(os.path.dirname(log_path), exist_ok=True)

    if not os.path.isfile(args.onnx):
        print(f"[FAIL] ONNX 不存在: {args.onnx}", file=sys.stderr)
        return 1

    quant = args.dtype == "int8"
    if quant and (not args.dataset or not os.path.isfile(args.dataset)):
        print(f"[FAIL] INT8 需要 --dataset 指向校准清单，当前: {args.dataset}", file=sys.stderr)
        return 1

    # 把日志落到文件。
    # ⚠️ 必须用 **fd 级** 重定向（os.dup2），不能用 sys.stdout 替身：
    #    RKNN 的 verbose 日志是 C++ 层直接 write(1) 出去的，
    #    绕过 Python 的 sys.stdout 对象，用替身抓会得到空文件。
    saved_fd = (os.dup(1), os.dup(2))
    log_fd = os.open(log_path, os.O_WRONLY | os.O_CREAT | os.O_TRUNC, 0o644)
    os.dup2(log_fd, 1)
    os.dup2(log_fd, 2)

    def finish(code: int) -> int:
        """恢复原始 stdout/stderr，并把摘要打到终端。"""
        sys.stdout.flush()
        sys.stderr.flush()
        os.dup2(saved_fd[0], 1)
        os.dup2(saved_fd[1], 2)
        os.close(log_fd)
        print(f"[{'OK' if code == 0 else 'FAIL'}] 日志: {log_path}")
        return code

    from rknn.api import RKNN

    print(f"# ONNX      : {args.onnx}")
    print(f"# 输出      : {out}")
    print(f"# dtype     : {args.dtype}  (do_quantization={quant})")
    print(f"# 平台      : {args.platform}")
    if quant:
        print(f"# 校准清单  : {args.dataset}")
    print(f"# 时间      : {time.strftime('%Y-%m-%d %H:%M:%S')}")
    print()

    rknn = RKNN(verbose=True)

    # target_platform 必须和板子一致，否则生成的模型加载不了。
    rknn.config(
        mean_values=[[0, 0, 0]],
        std_values=[[255, 255, 255]],
        target_platform=args.platform,
    )

    print("\n===== load_onnx =====")
    ret = rknn.load_onnx(model=args.onnx)
    if ret != 0:
        print(f"[FAIL] load_onnx 返回 {ret}")
        return finish(ret)

    print("\n===== build =====")
    build_kwargs = {"do_quantization": quant}
    if quant:
        build_kwargs["dataset"] = args.dataset
    ret = rknn.build(**build_kwargs)
    if ret != 0:
        print(f"[FAIL] build 返回 {ret}")
        return finish(ret)

    print("\n===== export_rknn =====")
    ret = rknn.export_rknn(out)
    if ret != 0:
        print(f"[FAIL] export_rknn 返回 {ret}")
        return finish(ret)

    rknn.release()

    size = os.path.getsize(out)
    print(f"\n[OK] 生成 {out}")
    print(f"     {size:,} bytes = {size/1024/1024:.2f} MB")
    return finish(0)


if __name__ == "__main__":
    sys.exit(main())
