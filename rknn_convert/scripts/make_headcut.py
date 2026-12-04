"""把 DFL 尾巴切出 ONNX，并**数值验证切点正确**。

原理与切点依据见 ../dfl-tail-cut.md。这一步不改权重、不重训练。

做三件事：
  1. 在 `/model.22/Concat_output_0`(1x64x8400) 和 `/model.22/Concat_1_output_0`(1x4x8400)
     后面加一个 Concat(axis=1)，拼成 `headcut_output` (1x68x8400)；
  2. 用 onnx.utils.extract_model 切出只到这里的子图 -> best_headcut.onnx；
  3. **拿同一份输入跑两张图**，在 numpy 里自己做 DFL + dist2bbox，
     看能不能逐位还原原图的 output0。对不上就说明切点错了，别往下走。

顺带把图里已经折成常量的 anchors / stride 打出来 —— 它们是 make_anchors 的结果，
被导出器烘死了，C++ 侧可以直接抄这些数，不用重新实现 make_anchors。

用法:
    python scripts/make_headcut.py
"""

import os
import sys

import numpy as np
import onnx
from onnx import TensorProto, helper, numpy_helper

HERE = os.path.dirname(os.path.abspath(__file__))
ROOT = os.path.dirname(HERE)
SRC = os.path.join(ROOT, "models", "best_opset12.onnx")
DST = os.path.join(ROOT, "models", "best_headcut.onnx")
TMP = os.path.join(ROOT, "scratch", "_headcut_with_concat.onnx")

BOXES = "/model.22/Concat_output_0"       # 1x64x8400  DFL logits
SCORES = "/model.22/Concat_1_output_0"    # 1x4x8400   类别 logits
NEW_OUT = "headcut_output"                # 期望 1x68x8400

REG_MAX = 16
NC = 4


def build_with_concat():
    """在原图末尾加一个 Concat，把框和分数拼成一个张量。"""
    model = onnx.load(SRC)
    opset = [o.version for o in model.opset_import if o.domain in ("", "ai.onnx")][0]
    print(f"源 opset: {opset}")

    names = {o for n in model.graph.node for o in n.output}
    for need in (BOXES, SCORES):
        if need not in names:
            print(f"[FAIL] 图里找不到 {need}", file=sys.stderr)
            return None
    if NEW_OUT in names:
        print(f"[FAIL] {NEW_OUT} 已存在，图已经被切过了？", file=sys.stderr)
        return None

    # opset >= 13 时 Concat 的 axis 是**输入**，更早是**属性**。两种都写上不会冲突。
    inputs = [BOXES, SCORES]
    kwargs = {}
    if opset >= 13:
        axis_init = f"{NEW_OUT}_axis"
        model.graph.initializer.append(
            numpy_helper.from_array(np.array([1], dtype=np.int64), axis_init)
        )
        inputs.append(axis_init)
    else:
        kwargs["axis"] = 1

    node = helper.make_node("Concat", inputs, [NEW_OUT], name="HeadCutConcat", **kwargs)

    # 插到 Sigmoid 之前无所谓位置，extract_model 只看拓扑
    model.graph.node.append(node)

    # 给新输出补类型信息，否则 extract 后没有 shape
    model.graph.value_info.append(
        helper.make_tensor_value_info(NEW_OUT, TensorProto.FLOAT, [1, 4 * REG_MAX + NC, 8400])
    )

    os.makedirs(os.path.dirname(TMP), exist_ok=True)
    onnx.save(model, TMP)
    print(f"加了 Concat -> {TMP}")
    return model


def extract(model_with_concat):
    """切出只到 headcut_output 的子图。"""
    inp = [i.name for i in model_with_concat.graph.input]
    onnx.utils.extract_model(TMP, DST, inp, [NEW_OUT])
    sub = onnx.load(DST)
    print(f"切出 -> {DST}")
    print("  输入:", [(i.name, [d.dim_value for d in i.type.tensor_type.shape.dim]) for i in sub.graph.input])
    print("  输出:", [(o.name, [d.dim_value for d in o.type.tensor_type.shape.dim]) for o in sub.graph.output])
    return sub


def read_decode_constants(model):
    """把图里烘死的 anchors / stride 常量读出来。

    dist2bbox 在图上长这样（见 dump_head_cut.py 的尾部）：
        Sub   = Constant_12 - Slice        # anchors - lt  = x1y1
        Add_1 = Constant_13 + Slice_1      # anchors + rb  = x2y2
        Div_1 = (Sub + Add_1) / Constant_14   # /2 -> c_xy
        Mul_2 = cat(c_xy, wh) * Constant_15   # * stride
    """
    inits = {i.name: numpy_helper.to_array(i) for i in model.graph.initializer}
    out = {}
    for key in ("Constant_12", "Constant_13", "Constant_14", "Constant_15"):
        full = f"/model.22/{key}_output_0"
        if full in inits:
            a = inits[full]
            out[key] = a
            print(f"  {key}: shape={a.shape} dtype={a.dtype} 前几个值={np.ravel(a)[:6]}")
    return out


def numpy_postprocess(headcut_out, anchors, stride):
    """numpy 复现 DFL + dist2bbox + sigmoid，用来验证切点。"""
    boxes = headcut_out[0, : 4 * REG_MAX, :]          # 64 x 8400
    scores = headcut_out[0, 4 * REG_MAX :, :]         # 4 x 8400

    # --- DFL ---
    b = boxes.reshape(4, REG_MAX, 8400)
    b = b - b.max(axis=1, keepdims=True)              # 减 max，防溢出
    e = np.exp(b)
    p = e / e.sum(axis=1, keepdims=True)
    dist = (p * np.arange(REG_MAX, dtype=np.float32).reshape(1, REG_MAX, 1)).sum(axis=1)  # 4x8400

    # --- dist2bbox (xywh) ---
    a = anchors.reshape(2, 8400)   # (1,2,8400) 或 (2,8400) 都归一到 2x8400
    lt, rb = dist[0:2], dist[2:4]
    x1y1 = a - lt
    x2y2 = a + rb
    c_xy = (x1y1 + x2y2) / 2.0
    wh = x2y2 - x1y1
    dbox = np.concatenate([c_xy, wh], axis=0) * stride.reshape(1, 8400)

    return np.concatenate([dbox, 1.0 / (1.0 + np.exp(-scores))], axis=0)[None]


def verify(consts):
    import onnxruntime as ort

    inp = onnx.load(SRC).graph.input[0]
    ishape = tuple(d.dim_value for d in inp.type.tensor_type.shape.dim)
    rng = np.random.default_rng(0)
    x = rng.standard_normal(ishape).astype(np.float32) * 2.0

    o_full = ort.InferenceSession(SRC, providers=["CPUExecutionProvider"]).run(None, {inp.name: x})[0]
    o_cut = ort.InferenceSession(DST, providers=["CPUExecutionProvider"]).run(None, {inp.name: x})[0]
    print(f"\n原图 output0      : {o_full.shape}")
    print(f"切图 headcut_out  : {o_cut.shape}")

    if "Constant_12" not in consts or "Constant_15" not in consts:
        print("[warn] 没读到 anchors/stride 常量，跳过数值验证")
        return False

    mine = numpy_postprocess(o_cut, consts["Constant_12"], consts["Constant_15"])
    print(f"numpy 复现        : {mine.shape}")

    # 判据必须是**混合**的：纯绝对误差对 0~640 的框不合理，
    # 纯相对误差对接近 0 的分数会爆炸（分母趋零）。标准做法是
    #     |diff| <= atol + rtol * |ref|
    # 两边各自落在自己的量级上判定。
    ATOL, RTOL = 1e-6, 1e-5
    diff = np.abs(mine - o_full)
    tol = ATOL + RTOL * np.abs(o_full)
    ratio = diff / tol

    print(f"\n判据: |diff| <= {ATOL:.0e} + {RTOL:.0e}*|ref|")
    print(f"  框  (前 4 行, 0~640 px): 绝对 max={diff[:, :4, :].max():.3e} px"
          f"   占容差 {ratio[:, :4, :].max():.3f}")
    print(f"  分  (后 4 行, 0~1)     : 绝对 max={diff[:, 4:, :].max():.3e}"
          f"       占容差 {ratio[:, 4:, :].max():.3f}")

    ok = bool(ratio.max() < 1.0)
    print(f"\n最大占容差        : {ratio.max():.3f}  (<1 即通过)")
    print(f"框误差折算        : {diff[:, :4, :].max():.6f} px  —— 对 IoU 的影响 < 1e-5")
    return ok


def main():
    model = build_with_concat()
    if model is None:
        return 1

    print("\n===== 图里烘死的解码常量 =====")
    consts = read_decode_constants(model)

    sub = extract(model)
    if sub is None:
        return 1

    ok = verify(consts)

    print("\n" + "=" * 56)
    if ok:
        print("[OK] 切点正确 —— numpy 复现能还原 output0")
        print(f"     产物: {DST}")
    else:
        print("[FAIL] 对不上，切点有问题，别往下转 RKNN")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
