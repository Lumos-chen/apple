"""把 YOLOv8 ONNX 的**尾部结构**打印出来，用来找 DFL 切点。

为什么需要它：板端 NPU 有个 Transpose 限制（输入元素乘积 <= 8192），
YOLOv8 的 DFL 尾巴上有个 `16 x 8400 = 134400` 的 Transpose 超限，
导致 10 个节点回落到 CPU。把这截尾巴切出模型、放到 C++ 里做，是唯一的解法。

切点必须**从图里读出来**，不能靠"我记得 ultralytics 是这么导的"。
这个脚本不改任何东西，只读图、打印结构。

用法:
    python scripts/dump_head_cut.py models/best_opset12.onnx
"""

import sys

import onnx
from onnx import shape_inference


def shape_of(vi):
    """把 ValueInfoProto 的 shape 变成可读字符串。"""
    t = vi.type.tensor_type
    dims = []
    for d in t.shape.dim:
        if d.HasField("dim_value"):
            dims.append(str(d.dim_value))
        elif d.HasField("dim_param"):
            dims.append(d.dim_param)
        else:
            dims.append("?")
    return "x".join(dims) if dims else "scalar"


def main():
    path = sys.argv[1] if len(sys.argv) > 1 else "models/best_opset12.onnx"
    model = onnx.load(path)
    print(f"文件      : {path}")
    print(f"opset     : {[(o.domain or 'ai.onnx', o.version) for o in model.opset_import]}")
    print(f"ir_version: {model.ir_version}")

    # 形状推断可能在个别算子上升级失败，失败了也继续 —— 尾巴那截的形状照样能拿到
    try:
        model = shape_inference.infer_shapes(model)
    except Exception as e:  # noqa: BLE001
        print(f"[warn] infer_shapes 失败，改用图里已存的形状: {e}")

    g = model.graph
    shapes = {vi.name: shape_of(vi) for vi in list(g.value_info) + list(g.input) + list(g.output)}

    print("\n===== 图输入 =====")
    for vi in g.input:
        print(f"  {vi.name:40s} {shapes.get(vi.name, '?')}")

    print("\n===== 图输出 =====")
    for vi in g.output:
        print(f"  {vi.name:40s} {shapes.get(vi.name, '?')}")

    # ---- 尾部节点：从输出往回看，谁喂给谁 ----
    print("\n===== 拓扑尾部（最后 30 个节点）=====")
    print("算子           输出名                                                        形状")
    for node in list(g.node)[-30:]:
        for o in node.output:
            s = shapes.get(o, "?")
            print(f"  {node.op_type:12s} {o:60s} {s}")

    # ---- 所有 8400 维度的张量：DFL / decode 都在这一族上 ----
    print("\n===== 含 8400 维度的张量（按图顺序）=====")
    prod = {}
    for node in g.node:
        for o in node.output:
            if "8400" in shapes.get(o, ""):
                prod.setdefault(o, node.op_type)

    seen = set()
    for node in g.node:
        for o in node.output:
            if o in prod and o not in seen:
                seen.add(o)
                ins = ", ".join(f"{i}({shapes.get(i, '?')})" for i in node.input)
                print(f"  [{node.op_type}] {o}")
                print(f"      <- {ins}")

    # ---- DFL 嫌疑：reg_max=16 的那个 Transpose ----
    print("\n===== 可疑的 Transpose（transpose 后维度含 16）=====")
    hits = 0
    for node in g.node:
        if node.op_type not in ("Transpose", "Softmax", "Reshape", "Split", "Concat"):
            continue
        for o in node.output:
            s = shapes.get(o, "")
            if "8400" in s and ("16" in s.split("x")):
                ins = ", ".join(f"{i}({shapes.get(i, '?')})" for i in node.input)
                print(f"  [{node.op_type}] {o}  {s}")
                print(f"      <- {ins}")
                hits += 1
    if hits == 0:
        print("  （没有匹配。把上面的完整尾部贴出来人工判断）")


if __name__ == "__main__":
    main()
