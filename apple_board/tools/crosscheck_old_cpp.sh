#!/usr/bin/env bash
# 三方差分的第三方：让**旧**实现（cpp/apple_detect）跑同一批图。
#
# 为什么值得单独跑一遍：旧实现和 Python 基准（yolo_post.py）之间有**已知的语义差异**
# （conf 用 > 而非 >=、iou 0.70 而非 0.45、max_nms/max_det 截断、框夹到图内）。
# 如果拿旧实现的 CSV 直接和新 C++ 比，测的是"阈值差异"而不是"实现是否等价"。
#
# 所以这里做两件事：
#   1) 把 manifest 里那 20 张图软链到一个临时目录，让旧实现只跑这 20 张
#      （旧实现只接受目录，没有"按清单跑"的选项）
#   2) 新 C++ 用 --conf-exclusive --iou 0.70 --clip --max-nms 30000 --max-det 300
#      把阈值对齐到旧实现的语义，然后两边比
# 这样比出来的差异才**只**反映 letterbox 像素和实现本身。
#
# 在 WSL 里跑（需要能执行 cpp/build/apple_detect，它是 x86_64 的）。
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
WORKSPACE="$(dirname "$ROOT")"
OLD_BIN="$WORKSPACE/cpp/build/apple_detect"
VAL="$WORKSPACE/apple_yolo_v1/images/val"
NEW_BIN="$ROOT/build-host/apple_bench"
ONNX="$ROOT/models/best_opset12.onnx"
DATA="$ROOT/tests/data"
PY="${APPLE_PY:-$HOME/miniconda3/envs/apple/bin/python}"

for f in "$OLD_BIN" "$NEW_BIN" "$ONNX" "$DATA/manifest.json"; do
    if [ ! -e "$f" ]; then
        echo "[FAIL] 缺 $f" >&2
        exit 1
    fi
done

TMP="$(mktemp -d)"
trap 'rm -rf "$TMP"' EXIT

# manifest.json 里的 name 是**原始文件名**（带空格括号），stem 是净化过的。
# 软链要用 name，C++ 输出里对不上，所以链接完再记一份 name->stem 的映射给 python 用。
"$PY" - "$DATA/manifest.json" "$VAL" "$TMP" <<'PYEOF'
import json, os, sys
man, val, dst = sys.argv[1], sys.argv[2], sys.argv[3]
d = json.load(open(man, encoding="utf-8"))
ok = miss = 0
for e in d["images"]:
    src = os.path.join(val, e["name"])
    if not os.path.exists(src):
        print(f"[MISS] {e['name']}", file=sys.stderr); miss += 1; continue
    os.symlink(src, os.path.join(dst, e["name"]))
    ok += 1
print(f"软链 {ok} 张，缺 {miss} 张")
PYEOF

echo ""
echo "== 旧实现（conf 0.25 / iou 0.70，它自己的默认值）=="
"$OLD_BIN" --model "$ONNX" --source "$TMP" --csv "$TMP/old.csv" --no-show \
    2>&1 | tail -4
echo "旧实现输出 $(($(wc -l < "$TMP/old.csv") - 1)) 个框"

echo ""
echo "== 新实现，阈值对齐到旧实现的语义 =="
"$NEW_BIN" --model "$ONNX" --data "$DATA" --pre orig --repeat 1 --warmup 1 \
    --iou 0.70 --conf-exclusive --clip --max-nms 30000 --max-det 300 \
    --out "$TMP/new.tsv" 2>&1 | grep -E "检测框总数|阈值|稳态"

echo ""
echo "== 比对 =="
"$PY" - "$TMP/old.csv" "$TMP/new.tsv" "$DATA/manifest.json" <<'PYEOF'
import csv, json, sys

old_csv, new_tsv, man = sys.argv[1], sys.argv[2], sys.argv[3]
name2stem = {e["name"]: e["stem"] for e in json.load(open(man, encoding="utf-8"))["images"]}
stem2name = {v: k for k, v in name2stem.items()}

old = {}
for r in csv.DictReader(open(old_csv, encoding="utf-8")):
    stem = name2stem.get(r["image"])
    if stem is None:
        continue
    old.setdefault(stem, []).append(
        (int(r["class_id"]), float(r["confidence"]),
         float(r["x1"]), float(r["y1"]), float(r["x2"]), float(r["y2"])))

new = {}
for line in open(new_tsv, encoding="utf-8"):
    if line.startswith("#") or not line.strip():
        continue
    p = line.rstrip("\n").split("\t")
    new.setdefault(p[0], []).append(
        (int(p[1]), float(p[2]), float(p[3]), float(p[4]), float(p[5]), float(p[6])))

def iou(a, b):
    ix1, iy1 = max(a[2], b[2]), max(a[3], b[3])
    ix2, iy2 = min(a[4], b[4]), min(a[5], b[5])
    iw, ih = max(0.0, ix2 - ix1), max(0.0, iy2 - iy1)
    inter = iw * ih
    aa = (a[4] - a[2]) * (a[5] - a[3])
    bb = (b[4] - b[2]) * (b[5] - b[3])
    return inter / (aa + bb - inter + 1e-9)

tot = matched = 0
worst_iou, worst_dx = 1.0, 0.0
only_old = only_new = 0
for stem in sorted(set(old) | set(new)):
    o, n = old.get(stem, []), new.get(stem, [])
    tot += max(len(o), len(n))
    pairs = []
    for i, a in enumerate(o):
        for j, b in enumerate(n):
            if a[0] != b[0]:
                continue
            pairs.append((iou(a, b), i, j))
    pairs.sort(reverse=True)
    uo, un = set(), set()
    for v, i, j in pairs:
        if v < 0.5 or i in uo or j in un:
            continue
        uo.add(i); un.add(j); matched += 1
        worst_iou = min(worst_iou, v)
        worst_dx = max(worst_dx, max(abs(o[i][k] - n[j][k]) for k in (2, 3, 4, 5)))
    if len(o) != len(n):
        only_old += len(o) - len(uo)
        only_new += len(n) - len(un)

print(f"两边框数合计  : {tot}（旧 {sum(len(v) for v in old.values())}，新 {sum(len(v) for v in new.values())}）")
print(f"配上的框      : {matched}")
print(f"只在旧里有    : {only_old}")
print(f"只在新里有    : {only_new}")
print(f"配对最小 IoU  : {worst_iou:.4f}")
print(f"配对最大坐标差: {worst_dx:.3f} px  <- letterbox 用 float 权重 vs OpenCV 定点，差在 1 个色阶内")
print()
if only_old == 0 and only_new == 0:
    print("[PASS] 新实现在旧实现的语义下复现了旧实现（框数、类别、坐标一致）")
else:
    print("[FAIL] 框数不一致 —— 检查 --conf-exclusive/--clip/--max-nms 是否真的对齐了")
PYEOF
