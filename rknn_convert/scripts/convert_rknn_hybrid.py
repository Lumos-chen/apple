#!/usr/bin/env python3
"""ONNX -> RKNN INT8「混合量化」，解决 YOLOv8 输出层把类别分数压成 0 的问题。

════════════════════════════════════════════════════════════════════════
问题
════════════════════════════════════════════════════════════════════════
YOLOv8 的 output0 是 [1, 8, 8400]，前 4 行是框坐标（0~648），
后 4 行是类别分数（0~1）—— **量级差了 600 倍**，却在同一个张量里。

RKNN 在 build(do_quantization=True) 时会把 output0 也量化成 int8
（日志里那句 "The default output dtype of 'output0' is changed from
'float32' to 'int8' in rknn model for performance!"）。

整张量共用一个 scale：648/255 ≈ 2.54。于是分数 0.97 -> 0.38 个量化级，
四舍五入 -> **0**。类别分数全归零，模型彻底报废。

诡异之处：accuracy_analysis 会报 output0 的 entire=0.999823，
看起来完美。因为**余弦相似度被数值大的框坐标主导**，
分数行全变成 0 也拉不动整体余弦。这个指标在这里不可信。

════════════════════════════════════════════════════════════════════════
解法
════════════════════════════════════════════════════════════════════════
hybrid_quantization：把合并之后的尾部几层钉成 float16（NPU 原生支持 fp16，
仍然跑在 NPU 上，只是不走 int8 快路径）。

关键是**合并点之后**必须全浮点。上游不用动：
    Sigmoid 输出   range [0, 0.986]  scale 0.00387  —— 分辨率完全够
    output0_shape4 range [0, 648.46] —— 框和分数在这里汇合，就是它被毁的

两条路线：
    --policy proposal  用 RKNN 自动建议的 65 层 + 尾部（保险，模型大一点）
    --policy minimal   只用尾部几层（小、快，推荐先试）

用法：
    python convert_rknn_hybrid.py --policy minimal
    python convert_rknn_hybrid.py --policy proposal
"""

import argparse
import os
import sys
import time

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)

# 合并点之后的尾部。这几层必须浮点，否则分数归零。
TAIL_LAYERS = [
    "/model.22/Mul_2_output_0_before",           # 框分支 * stride
    "/model.22/Concat_3_swap_concat_reshape_i1_out",  # 分数分支的 reshape
    "output0_shape4",                            # 框/分数汇合后的 reshape —— 关键
    "output0",                                   # 最终输出
]

WORK = os.path.join(ROOT, "hybrid")


def parse_cfg_sections(text):
    """把 cfg 切成 {段名: (起始行, 结束行)}，段之间用「未缩进的行」分隔。"""
    lines = text.split("\n")
    heads = [i for i, l in enumerate(lines) if l and not l[0].isspace() and l.rstrip().endswith(":")]
    secs = {}
    for k, i in enumerate(heads):
        j = heads[k + 1] if k + 1 < len(heads) else len(lines)
        secs[lines[i].rstrip()[:-1]] = (i, j)
    return lines, secs


def set_float_layers(cfg_text, layers):
    """把指定层写进 custom_quantize_layers 段（覆盖式）。"""
    lines, secs = parse_cfg_sections(cfg_text)
    if "custom_quantize_layers" not in secs:
        raise RuntimeError("cfg 里没有 custom_quantize_layers 段")
    i, j = secs["custom_quantize_layers"]

    have = {}
    for l in lines[i + 1:j]:
        if ":" in l and l.strip():
            name, val = l.strip().split(":", 1)
            have[name] = val.strip()

    for n in layers:
        have[n] = "float16"

    body = [f"    {n}: {v}" for n, v in have.items()]
    return "\n".join(lines[:i + 1] + body + lines[j:]), have


def build_hybrid(onnx, dataset, policy, platform="rk3588", workdir=None, say=print):
    """跑完 step1 -> 改 cfg -> step2，返回**已挂到 PC 模拟器上**的 RKNN 对象。

    抽成函数是为了让 run_baselines.py 也能用 —— 模拟器不接受 load_rknn，
    想测已发布的 .rknn 文件只能这样现场重建。
    """
    from rknn.api import RKNN

    workdir = os.path.abspath(workdir or os.path.join(WORK, policy))
    os.makedirs(workdir, exist_ok=True)

    onnx_abs = os.path.abspath(onnx)
    dataset_abs = os.path.abspath(dataset)
    stem = os.path.splitext(os.path.basename(onnx_abs))[0]
    base = os.path.join(workdir, stem)

    # ---- step1：产生 .model / .data / .quantization.cfg ----
    # ⚠️ step1 把这三个文件写在**当前工作目录**（不是 onnx 旁边，也不认参数），
    #    所以必须先 chdir 进去，否则文件散落在调用者的 cwd 里，
    #    紧接着的 open(...quantization.cfg) 就会 FileNotFoundError。
    t0 = time.time()
    old = os.getcwd()
    os.chdir(workdir)
    try:
        rk = RKNN(verbose=False)
        rk.config(mean_values=[[0, 0, 0]], std_values=[[255, 255, 255]],
                  target_platform=platform)
        rk.load_onnx(model=onnx_abs)
        ret = rk.hybrid_quantization_step1(dataset=dataset_abs)
        rk.release()
        if ret != 0:
            raise RuntimeError(f"hybrid_quantization_step1 = {ret}")
        cfg_text = open(base + ".quantization.cfg").read()
    finally:
        os.chdir(old)
    say(f"[OK] step1 ({time.time()-t0:.0f}s)")

    if policy == "minimal":
        # 清空 RKNN 的自动提案，只留尾部 —— 那些建议过于保守
        lines, secs = parse_cfg_sections(cfg_text)
        i, j = secs["custom_quantize_layers"]
        cfg_text = "\n".join(lines[:i + 1] + lines[j:])
        say("  policy=minimal：清空 RKNN 的自动提案")

    cfg_text, have = set_float_layers(cfg_text, TAIL_LAYERS)
    edited = os.path.join(workdir, f"cfg_{policy}.cfg")
    with open(edited, "w") as fh:
        fh.write(cfg_text)

    fl = [k for k, v in have.items() if v == "float16"]
    say(f"  钉为 float16 的层：{len(fl)} 层")
    for n in fl:
        say(f"    {n}")

    # ---- step2 ----
    rk = RKNN(verbose=False)
    rk.config(mean_values=[[0, 0, 0]], std_values=[[255, 255, 255]],
              target_platform=platform)
    ret = rk.hybrid_quantization_step2(
        model_input=base + ".model",
        data_input=base + ".data",
        model_quantization_cfg=edited,
    )
    if ret != 0:
        rk.release()
        raise RuntimeError(f"hybrid_quantization_step2 = {ret}")

    rk.init_runtime()          # 无 target -> PC 模拟器
    say(f"  hybrid 重建完成（{time.time()-t0:.0f}s）")
    return rk


def main() -> int:
    ap = argparse.ArgumentParser()
    ap.add_argument("--onnx", default=os.path.join(ROOT, "models", "best_opset12.onnx"))
    ap.add_argument("--dataset", default=os.path.join(ROOT, "calib", "dataset.txt"))
    ap.add_argument("--policy", choices=["proposal", "minimal"], default="minimal")
    ap.add_argument("--out", default=None)
    ap.add_argument("--platform", default="rk3588")
    args = ap.parse_args()

    out = args.out or os.path.join(ROOT, "models", f"best_int8_hybrid_{args.policy}.rknn")

    rk = build_hybrid(args.onnx, args.dataset, args.policy, args.platform)
    ret = rk.export_rknn(out)
    rk.release()
    if ret != 0:
        print(f"[FAIL] export_rknn = {ret}", file=sys.stderr)
        return ret

    n = os.path.getsize(out)
    print(f"\n[OK] {out}")
    print(f"     {n:,} bytes = {n/1048576:.2f} MB")
    return 0


if __name__ == "__main__":
    sys.exit(main())
