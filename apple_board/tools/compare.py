#!/usr/bin/env python3
"""对拍：把 C++ 的检测结果和参考结果比。

**只用标准库** —— 板子上有 python3 但没有 numpy/cv2，对拍脚本必须能在板子上跑，
否则"板端也过了对拍"这句话就无从谈起。所以 IoU 和配对逻辑在这里重写了一遍，
语义逐条对齐 rknn_convert/scripts/run_baselines.py 的 match()：
  1) 同类才允许配对（类别不同 IoU 直接置 -1）
  2) 贪心：每次取当前最大 IoU，要求 >= iou_thres
  3) 配上的行和列都删掉
  4) 剩下的分别是 miss（基准里有、当前没有）和 extra（当前多出来的）
不是匈牙利算法 —— 和基准脚本一致比"更优"重要。

用法：
    # 和 baselines.json 里的某一路比
    python3 compare.py --manifest tests/data/manifest.json --cpp out_onnx.tsv --key onnx

    # 两路 C++ 互相比（PC ONNX vs 板端 RKNN）
    python3 compare.py --cpp out_pc.tsv --vs out_board.tsv

退出码：0 = 过了；1 = 有 extra/miss 或分数漂移超标。
"""

import argparse
import json
import os
import sys

# run_baselines.py 用的配对阈值，别改，不然两边数字没有可比性
MATCH_IOU = 0.5


def iou_matrix(a, b):
    """a: [(x1,y1,x2,y2)], b: 同 -> [[iou]]。和 yolo_post.iou_matrix 同式，
    连分母里的 1e-9 都照抄（退化框靠它避免除零）。"""
    M = []
    for ax1, ay1, ax2, ay2 in a:
        aa = (ax2 - ax1) * (ay2 - ay1)
        row = []
        for bx1, by1, bx2, by2 in b:
            ix1 = max(ax1, bx1)
            iy1 = max(ay1, by1)
            ix2 = min(ax2, bx2)
            iy2 = min(ay2, by2)
            iw = ix2 - ix1
            ih = iy2 - iy1
            if iw < 0:
                iw = 0.0
            if ih < 0:
                ih = 0.0
            inter = iw * ih
            bb = (bx2 - bx1) * (by2 - by1)
            row.append(inter / (aa + bb - inter + 1e-9))
        M.append(row)
    return M


def match(ref, cur, iou_thres=MATCH_IOU):
    """ref 为基准，返回 (pairs, extra, miss)。pairs 里是 (i, j, iou)。"""
    if not ref or not cur:
        return [], list(range(len(cur))), list(range(len(ref)))

    M = iou_matrix([d["box"] for d in ref], [d["box"] for d in cur])
    for i, r in enumerate(ref):
        for j, c in enumerate(cur):
            if r["cls"] != c["cls"]:
                M[i][j] = -1.0

    pairs, used_c, used_r = [], set(), set()
    while True:
        best = -1.0
        bi = bj = -1
        for i in range(len(ref)):
            row = M[i]
            for j in range(len(cur)):
                if row[j] > best:
                    best = row[j]
                    bi, bj = i, j
        if best < iou_thres:
            break
        pairs.append((bi, bj, best))
        used_r.add(bi)
        used_c.add(bj)
        for j in range(len(cur)):
            M[bi][j] = -1.0
        for i in range(len(ref)):
            M[i][bj] = -1.0

    miss = [i for i in range(len(ref)) if i not in used_r]
    extra = [j for j in range(len(cur)) if j not in used_c]
    return pairs, extra, miss


def load_tsv(path):
    """读 C++ 的输出。一张图没有框就不占行，所以 stems 要从别处补。"""
    out = {}
    with open(path, encoding="utf-8") as f:
        for line in f:
            line = line.rstrip("\n").rstrip("\r")
            if not line or line.startswith("#"):
                continue
            p = line.split("\t")
            if len(p) < 7:
                print(f"[WARN] {path} 有格式不对的行: {line!r}", file=sys.stderr)
                continue
            stem = p[0]
            out.setdefault(stem, []).append({
                "cls": int(p[1]),
                "score": float(p[2]),
                "box": (float(p[3]), float(p[4]), float(p[5]), float(p[6])),
            })
    return out


def load_ref_from_manifest(path, key):
    """从 dump_raw.py 的 manifest.json 里取参考检测，按 stem 索引。"""
    with open(path, encoding="utf-8") as f:
        man = json.load(f)
    out, missing = {}, []
    for e in man["images"]:
        ref = (e.get("ref") or {}).get(key)
        if ref is None:
            missing.append(e["stem"])
            continue
        # baselines.json 里的字段是 x1/y1/x2/y2（由 dets_from 写的）
        out[e["stem"]] = [{
            "cls": int(d["cls"]),
            "score": float(d["score"]),
            "box": (float(d["x1"]), float(d["y1"]), float(d["x2"]), float(d["y2"])),
        } for d in ref]
    return out, missing, man


def fmt_det(d):
    return f"cls={d['cls']} score={d['score']:.4f} box=({d['box'][0]:.1f},{d['box'][1]:.1f},{d['box'][2]:.1f},{d['box'][3]:.1f})"


def main():
    ap = argparse.ArgumentParser(description="C++ 检测结果对拍（只用标准库）")
    ap.add_argument("--cpp", required=True, help="当前结果 TSV")
    ap.add_argument("--vs", default="ref",
                    help="和谁比：ref（manifest 里的参考）或另一个 TSV 路径")
    ap.add_argument("--manifest", default="", help="--vs ref 时必填")
    ap.add_argument("--key", default="onnx",
                    help="--vs ref 时用哪一路参考：onnx / rknn_fp16 / rknn_int8 / ...")
    ap.add_argument("--iou", type=float, default=MATCH_IOU, help="配对 IoU 阈值")
    ap.add_argument("--score-tol", type=float, default=0.05,
                    help="允许的平均分数漂移；超过就报 FAIL（0 = 不检查）")
    ap.add_argument("--max-show", type=int, default=5, help="最多打印几张有问题的图")
    args = ap.parse_args()

    if not os.path.isfile(args.cpp):
        print(f"[FAIL] 找不到 {args.cpp}", file=sys.stderr)
        return 1

    cur = load_tsv(args.cpp)
    stems_man = None
    if args.vs == "ref":
        if not args.manifest or not os.path.isfile(args.manifest):
            print("[FAIL] --vs ref 需要 --manifest 指向 manifest.json", file=sys.stderr)
            return 1
        ref, skipped, man = load_ref_from_manifest(args.manifest, args.key)
        stems_man = [e["stem"] for e in man["images"]]
        ref_desc = f"manifest[{args.key}]"
        if skipped:
            print(f"[WARN] {len(skipped)} 张在 manifest 里没有 {args.key} 参考，已跳过: "
                  f"{', '.join(skipped[:5])}{' ...' if len(skipped) > 5 else ''}",
                  file=sys.stderr)
    else:
        if not os.path.isfile(args.vs):
            print(f"[FAIL] 找不到 {args.vs}", file=sys.stderr)
            return 1
        ref = load_tsv(args.vs)
        ref_desc = os.path.basename(args.vs)

    # 两张都可能有"零检测所以不占行"的图，取并集才不会漏掉它们
    stems = sorted(set(ref) | set(cur))
    if stems_man:
        extra_stems = set(cur) - set(stems_man)
        if extra_stems:
            print(f"[WARN] {len(extra_stems)} 张图不在 manifest 里，仍参与对比: "
                  f"{', '.join(sorted(extra_stems)[:5])}", file=sys.stderr)
    if not stems:
        print("[FAIL] 两边都是空的，没得比", file=sys.stderr)
        return 1

    print(f"当前      : {os.path.basename(args.cpp)}")
    print(f"基准      : {ref_desc}")
    print(f"配对 IoU  : {args.iou}")
    print(f"图片数    : {len(stems)}")
    print("")

    n_pairs = n_extra = n_miss = 0
    ds_all, iou_all = [], []
    bad = []

    for stem in stems:
        r = ref.get(stem, [])
        c = cur.get(stem, [])
        pairs, extra, miss = match(r, c, args.iou)
        n_pairs += len(pairs)
        n_extra += len(extra)
        n_miss += len(miss)
        for i, j, iou in pairs:
            ds_all.append(abs(r[i]["score"] - c[j]["score"]))
            iou_all.append(iou)
        if extra or miss:
            bad.append((stem, r, c, pairs, extra, miss))

    def mean(xs):
        return sum(xs) / len(xs) if xs else 0.0

    print(f"配上的框  : {n_pairs}")
    print(f"多出来的  : {n_extra}   (extra，当前有基准没有)")
    print(f"漏掉的    : {n_miss}   (miss，基准有当前没有)")
    if ds_all:
        print(f"配对的框  : 平均 IoU {mean(iou_all):.4f}，最小 {min(iou_all):.4f}")
        print(f"           平均 |Δscore| {mean(ds_all):.4f}，最大 {max(ds_all):.4f}")
    print("")

    if bad:
        print(f"有问题的图（{len(bad)} 张）：")
        for stem, r, c, pairs, extra, miss in bad[:args.max_show]:
            print(f"  {stem}: 配对 {len(pairs)}，多 {len(extra)}，漏 {len(miss)}")
            for j in extra[:3]:
                print(f"      多: {fmt_det(c[j])}")
            for i in miss[:3]:
                print(f"      漏: {fmt_det(r[i])}")
        if len(bad) > args.max_show:
            print(f"  ... 还有 {len(bad) - args.max_show} 张")

    ok = True
    if n_extra or n_miss:
        ok = False
        print("\n[FAIL] 有 extra/miss —— 这两个数必须都是 0")
    drift = mean(ds_all)
    if args.score_tol > 0 and drift > args.score_tol:
        ok = False
        print(f"\n[FAIL] 平均分数漂移 {drift:.4f} 超过 --score-tol {args.score_tol}")
    if not ds_all and (n_extra or n_miss):
        print("[HINT] 一个框都没配上。先确认两边的 conf/iou 阈值和 --pre 模式一致；"
              "如果是用 --pre lb 跑的，检查模型喂进去的是 uint8 而不是已除过 255 的 float。")

    print("\n[PASS] 对拍通过" if ok else "\n[FAIL] 对拍没过")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
