#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
onnx_cam.py —— 直接跑 best.onnx 的推理程序（USB 摄像头 / 单张图片）

重要：这个脚本**不用 ultralytics 的 model.predict()**，前处理和后处理全部手写，
逐行对齐 ultralytics 的实现。原因：这套逻辑后面要原样移植到 C++（先 PC 验证，
再改成 RKNN API 上 RK3588 板子），必须能对着源码核对，不能是黑盒。

对应关系：
    letterbox()   <->  ultralytics/data/augment.py  LetterBox.get_params/apply_image
    preprocess()  <->  ultralytics/engine/predictor.py  BasePredictor.preprocess
    postprocess() <->  ultralytics/nn/modules/head.py  Detect._inference
                   +   ultralytics/utils/nms.py  non_max_suppression

用法（在 yoloapple 环境里跑）：
    python tools/onnx_cam.py --image 某张图.jpg     # 单张图，存结果图
    python tools/onnx_cam.py --camera               # USB 摄像头，实时窗口
    python tools/onnx_cam.py --check                # 和 ultralytics 对比，验证前后处理写对了

改参数只需要动下面的「配置区」。
"""

import argparse
import sys
import time
from pathlib import Path

import cv2
import numpy as np

# ============================================================================
#  配置区
# ============================================================================

MODEL = r"D:\apple_runs\apple_yolov8n\weights\best.onnx"

CLASS_NAMES = ["healthy", "wound_bite", "rotten", "burn_other"]

# 每个类别一个颜色 (B, G, R)，画框用
CLASS_COLORS = [
    (80, 220, 80),     # healthy   绿
    (60, 180, 255),    # wound_bite 橙
    (80, 80, 240),     # rotten     红
    (240, 180, 60),    # burn_other 青
]

IMGSZ = 640            # 必须和训练/导出时一致
CONF_THRES = 0.25      # 置信度阈值（ultralytics 预测默认 0.25）
IOU_THRES = 0.70       # NMS 的 IoU 阈值（cfg/default.yaml 里 iou: 0.7）
MAX_DET = 300          # 单帧最多保留多少个框
PAD_VALUE = 114        # letterbox 灰边填充值（ultralytics 默认 114）

CAMERA_INDEX = 0       # 0 = 第一个摄像头
CAM_WIDTH = 1280       # 摄像头采集分辨率（太高会掉帧）
CAM_HEIGHT = 720

SHOW_FPS = True

# ============================================================================
#  前处理 —— 对齐 ultralytics
# ============================================================================


def letterbox(img, new_shape=(IMGSZ, IMGSZ), color=PAD_VALUE, scaleup=True, center=True):
    """等比缩放 + 灰边填充到 640x640，返回 (图, 缩放比 r, 左边距, 上边距)。

    完全对应 ultralytics/data/augment.py 的 LetterBox.get_params / apply_image：
        r = min(new_h/h, new_w/w)
        new_unpad = (round(w*r), round(h*r))
        dw, dh = new_w - new_unpad_w, new_h - new_unpad_h
        top    = round(dh/2 - 0.1)
        bottom = round(dh/2 + 0.1)      <- 上下不对称是故意的，为了不丢像素
        left   = round(dw/2 - 0.1)
        right  = round(dw/2 + 0.1)
    """
    h, w = img.shape[:2]

    # 缩放比：取小的那个方向，保证整张图都能塞进去
    r = min(new_shape[0] / h, new_shape[1] / w)
    if not scaleup:
        r = min(r, 1.0)          # 只缩小不放大

    new_unpad = (round(w * r), round(h * r))     # (宽, 高) 注意 cv2.resize 是 (w, h)

    dw = new_shape[1] - new_unpad[0]             # 左右一共要补多少
    dh = new_shape[0] - new_unpad[1]             # 上下一共要补多少

    if center:
        dw /= 2
        dh /= 2

    # 这个 -0.1/+0.1 是 ultralytics 的技巧：让 top+left 向下取整、bottom+right 向上取整，
    # 保证不丢像素。自己写的话很容易左上加 1 导致坐标整体偏 1 像素。
    top = round(dh - 0.1) if center else 0
    bottom = round(dh + 0.1)
    left = round(dw - 0.1) if center else 0
    right = round(dw + 0.1)

    if (w, h) != new_unpad:
        img = cv2.resize(img, new_unpad, interpolation=cv2.INTER_LINEAR)

    img = cv2.copyMakeBorder(img, top, bottom, left, right,
                             cv2.BORDER_CONSTANT, value=(color, color, color))
    return img, r, left, top


def preprocess(frame_bgr):
    """BGR uint8 (H,W,3) -> float32 (1,3,640,640)，返回 (tensor, r, left, top)。

    对齐 engine/predictor.py BasePredictor.preprocess：
        BGR -> RGB、HWC -> CHW、/255 归一化到 0~1
    """
    img, r, left, top = letterbox(frame_bgr)

    img = img[:, :, ::-1]                       # BGR -> RGB
    img = np.ascontiguousarray(img.transpose(2, 0, 1))   # HWC -> CHW
    img = img.astype(np.float32) / 255.0        # 0~255 -> 0~1
    img = img[None]                             # 加 batch 维 -> (1,3,640,640)
    return img, r, left, top


# ============================================================================
#  后处理 —— 对齐 ultralytics
# ============================================================================


def xywh2xyxy_np(x):
    """中心点+宽高 -> 左上右下。numpy 版，和 utils/ops.py 的 xywh2xyxy 等价。"""
    y = np.empty_like(x)
    dw, dh = x[..., 2] / 2, x[..., 3] / 2
    y[..., 0] = x[..., 0] - dw
    y[..., 1] = x[..., 1] - dh
    y[..., 2] = x[..., 0] + dw
    y[..., 3] = x[..., 1] + dh
    return y


def box_iou(a, b):
    """两个 (N,4) / (M,4) 的 xyxy 框集合的两两 IoU，返回 (N,M)。"""
    lt = np.maximum(a[:, None, :2], b[None, :, :2])
    rb = np.minimum(a[:, None, 2:], b[None, :, 2:])
    wh = np.clip(rb - lt, 0, None)
    inter = wh[..., 0] * wh[..., 1]
    area_a = np.prod(a[:, 2:] - a[:, :2], axis=1)
    area_b = np.prod(b[:, 2:] - b[:, :2], axis=1)
    union = area_a[:, None] + area_b[None, :] - inter
    return inter / np.maximum(union, 1e-9)


def postprocess(output, conf_thres=CONF_THRES, iou_thres=IOU_THRES, max_det=MAX_DET,
                max_wh=7680):
    """(1, 4+nc, 8400) -> (N, 6) 的 [x1,y1,x2,y2,conf,cls]，坐标还在 640 空间。

    对齐三处：
      - nn/modules/head.py Detect._inference：输出已经是解码好的 cywh + sigmoid 过的分数
        （DFL 在导出时就算完了，这里不用管）
      - utils/ops.py xywh2xyxy：NMS 之前必须先转成 xyxy
      - utils/nms.py non_max_suppression：按类别做 NMS，用「类别偏移」技巧
        给每个框加上 cls * max_wh 再统一 NMS，这样不同类的框不会互相压制

    ⚠️ 这个版本的 Detect 输出的是 **cxcywh**（中心点 + 宽高），不是 xyxy：
         nn/modules/head.py:88   xyxy = False
         nn/modules/head.py:232  decode_bboxes(..., xywh=True) -> dist2bbox(..., xywh=True)
       老版本的 ultralytics 导出的是 xyxy，网上大量教程还是按 xyxy 写的。
       这里不转的话宽高会变成负数，NMS 算不出 IoU，重叠框全保留 —— 表现为「框全错位 + 框数翻好几倍」。
    """
    pred = output[0]                     # (4+nc, 8400)
    pred = pred.T                        # (8400, 4+nc)  -> 每行一个候选

    boxes = pred[:, :4]                  # cxcywh，640 空间、绝对像素
    scores = pred[:, 4:]                 # 已经 sigmoid 过，0~1

    # cxcywh -> xyxy（对齐 utils/ops.py:255）
    xy = boxes[:, :2]
    wh = boxes[:, 2:] / 2.0
    boxes = np.concatenate([xy - wh, xy + wh], axis=1)

    cls_id = scores.argmax(axis=1)
    conf = scores.max(axis=1)

    keep = conf > conf_thres
    boxes, conf, cls_id = boxes[keep], conf[keep], cls_id[keep]

    if boxes.shape[0] == 0:
        return np.zeros((0, 6), dtype=np.float32)

    # 候选太多先砍一刀（ultralytics 默认 max_nms=30000）
    if boxes.shape[0] > 30000:
        top = np.argsort(-conf)[:30000]
        boxes, conf, cls_id = boxes[top], conf[top], cls_id[top]

    # 类别偏移：不同类的框在 NMS 时互不干扰（等于按类别分别做 NMS）
    offsets = cls_id[:, None].astype(np.float32) * max_wh
    boxes_for_nms = boxes + offsets

    # 按置信度从高到低贪心抑制
    order = np.argsort(-conf)
    keep_idx = []
    while order.size > 0:
        i = order[0]
        keep_idx.append(i)
        if order.size == 1:
            break
        ious = box_iou(boxes_for_nms[i:i + 1], boxes_for_nms[order[1:]])[0]
        order = order[1:][ious <= iou_thres]

    idx = np.array(keep_idx[:max_det], dtype=np.int64)
    out = np.concatenate(
        [boxes[idx], conf[idx, None], cls_id[idx, None].astype(np.float32)], axis=1
    )
    return out


def scale_boxes(boxes, r, left, top, orig_w, orig_h):
    """640 空间的框 -> 原图坐标。letterbox 的逆运算。

    对齐 utils/ops.py scale_boxes 的调用：先减掉 padding，再除以缩放比。
    自己写最容易漏的就是这一步，忘了减 left/top 框会整体偏移。

    ⚠️ 上界裁剪到 **orig_w / orig_h**，不是 orig_w-1 / orig_h-1。
       utils/ops.py clip_boxes 用的就是 clamp_(0, w) / clamp_(0, h)：
       右下角是开区间边界，框贴着右边时可以正好等于图像宽度。
       写成 w-1 的话，贴边的框会被裁短 1 像素，在大图上 IoU 还能看，
       在小图上（比如 275×184 裁到 274）IoU 直接掉到 0.95 以下，会被误判成「框对不上」。
    """
    if boxes.shape[0] == 0:
        return boxes
    out = boxes.copy()
    out[:, [0, 2]] = (out[:, [0, 2]] - left) / r
    out[:, [1, 3]] = (out[:, [1, 3]] - top) / r
    out[:, [0, 2]] = out[:, [0, 2]].clip(0, orig_w)
    out[:, [1, 3]] = out[:, [1, 3]].clip(0, orig_h)
    return out


# ============================================================================
#  画框 / 推理
# ============================================================================


def draw(frame, dets):
    """把检测结果画到图上。dets 是 (N,6) = [x1,y1,x2,y2,conf,cls]，原图坐标。"""
    for x1, y1, x2, y2, conf, cls in dets:
        cls = int(cls)
        color = CLASS_COLORS[cls % len(CLASS_COLORS)]
        p1, p2 = (int(x1), int(y1)), (int(x2), int(y2))
        cv2.rectangle(frame, p1, p2, color, 2)

        label = f"{CLASS_NAMES[cls]} {conf:.2f}"
        (tw, th), _ = cv2.getTextSize(label, cv2.FONT_HERSHEY_SIMPLEX, 0.5, 1)
        # 标签贴框上方；太靠顶就放到框内
        ty = p1[1] - 4 if p1[1] - th - 6 >= 0 else p1[1] + th + 6
        cv2.rectangle(frame, (p1[0], ty - th - 4), (p1[0] + tw + 4, ty + 2), color, -1)
        cv2.putText(frame, label, (p1[0] + 2, ty), cv2.FONT_HERSHEY_SIMPLEX, 0.5,
                    (0, 0, 0), 1, cv2.LINE_AA)
    return frame


class Detector:
    def __init__(self, model_path):
        import onnxruntime as ort

        so = ort.SessionOptions()
        so.log_severity_level = 3          # 只打错误，别刷屏

        providers = ort.get_available_providers()
        use = ["CUDAExecutionProvider", "CPUExecutionProvider"] \
            if "CUDAExecutionProvider" in providers else ["CPUExecutionProvider"]

        self.sess = ort.InferenceSession(model_path, so, providers=use)
        self.in_name = self.sess.get_inputs()[0].name
        self.out_name = self.sess.get_outputs()[0].name
        self.provider = self.sess.get_providers()[0]

    def __call__(self, frame_bgr):
        tensor, r, left, top = preprocess(frame_bgr)
        output = self.sess.run([self.out_name], {self.in_name: tensor})[0]
        dets = postprocess(output)
        h, w = frame_bgr.shape[:2]
        dets = scale_boxes(dets, r, left, top, w, h)
        return dets


# ============================================================================
#  三种运行模式
# ============================================================================


def run_image(det, path, out_dir):
    path = Path(path)
    frame = cv2.imread(str(path))
    if frame is None:
        # cv2.imread 读不了中文路径，退回 imdecode
        frame = cv2.imdecode(np.fromfile(str(path), dtype=np.uint8), cv2.IMREAD_COLOR)
    if frame is None:
        sys.exit(f"[FAIL] 读不到图片：{path}")

    t0 = time.time()
    dets = det(frame)
    dt = (time.time() - t0) * 1000

    print(f"  图片     {path.name}  {frame.shape[1]}x{frame.shape[0]}")
    print(f"  耗时     {dt:.1f} ms")
    print(f"  检出     {len(dets)} 个目标")
    for x1, y1, x2, y2, conf, cls in dets:
        print(f"    {CLASS_NAMES[int(cls)]:<12} conf={conf:.3f}  "
              f"box=({x1:.0f},{y1:.0f},{x2:.0f},{y2:.0f})")

    out_dir = Path(out_dir)
    out_dir.mkdir(parents=True, exist_ok=True)
    out_path = out_dir / f"{path.stem}_onnx.jpg"
    cv2.imencode(".jpg", draw(frame, dets))[1].tofile(str(out_path))
    print(f"  结果图   {out_path}")


def run_camera(det):
    # 这个 OpenCV 5.0.0 上 CAP_DSHOW / CAP_MSMF 都「不能按序号打开」，只有 CAP_ANY 行。
    # 所以先用默认后端，失败了再挨个试。别反过来写，不然每次启动都会刷一堆 WARN。
    cap = cv2.VideoCapture(CAMERA_INDEX)
    for name, be in (("CAP_DSHOW", cv2.CAP_DSHOW), ("CAP_MSMF", cv2.CAP_MSMF)):
        if cap.isOpened():
            break
        print(f"  默认后端打不开，试 {name} ...")
        cap = cv2.VideoCapture(CAMERA_INDEX, be)
    if not cap.isOpened():
        sys.exit(f"[FAIL] 打不开摄像头 {CAMERA_INDEX}。"
                 f"检查：别的程序是不是占着摄像头 / 换个 --camera-index")

    cap.set(cv2.CAP_PROP_FRAME_WIDTH, CAM_WIDTH)
    cap.set(cv2.CAP_PROP_FRAME_HEIGHT, CAM_HEIGHT)

    w = int(cap.get(cv2.CAP_PROP_FRAME_WIDTH))
    h = int(cap.get(cv2.CAP_PROP_FRAME_HEIGHT))
    print(f"  摄像头   #{CAMERA_INDEX}  {w}x{h}")
    print(f"  模型     {Path(MODEL).name}   后端 {det.provider}")
    print(f"  参数     conf={CONF_THRES}  iou={IOU_THRES}  imgsz={IMGSZ}")
    print()
    print("  操作：q 或 ESC 退出，s 存当前帧")
    print()

    win = "apple damage detection - ONNX"
    fps, t_prev, n_saved = 0.0, time.time(), 0

    while True:
        ok, frame = cap.read()
        if not ok:
            print("[FAIL] 读不到摄像头帧")
            break

        t0 = time.time()
        dets = det(frame)
        infer_ms = (time.time() - t0) * 1000

        # 帧率做平滑，不然数字跳得看不清
        now = time.time()
        inst = 1.0 / max(now - t_prev, 1e-6)
        fps = inst if fps == 0 else fps * 0.9 + inst * 0.1
        t_prev = now

        draw(frame, dets)

        if SHOW_FPS:
            cv2.putText(frame, f"{fps:5.1f} FPS  infer {infer_ms:4.1f}ms  "
                               f"obj {len(dets)}", (10, 28),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.7, (0, 0, 0), 4, cv2.LINE_AA)
            cv2.putText(frame, f"{fps:5.1f} FPS  infer {infer_ms:4.1f}ms  "
                               f"obj {len(dets)}", (10, 28),
                        cv2.FONT_HERSHEY_SIMPLEX, 0.7, (255, 255, 255), 1, cv2.LINE_AA)

        cv2.imshow(win, frame)

        key = cv2.waitKey(1) & 0xFF
        if key in (ord("q"), 27):
            break
        if key == ord("s"):
            n_saved += 1
            p = Path(MODEL).parent / f"cam_shot_{n_saved:03d}.jpg"
            cv2.imencode(".jpg", frame)[1].tofile(str(p))
            print(f"  已保存 {p}")

    cap.release()
    cv2.destroyAllWindows()


def run_check(det, n=40, ref_path=None):
    """和 ultralytics 官方结果对比，验证手写的前后处理有没有写错。

    做法：同一批图，分别用本脚本和 ultralytics 跑，逐框比 IoU。
    对得上就说明 letterbox / 解码 / NMS / 坐标还原 这套逻辑移植到 C++ 是安全的。

    ref_path 是官方参考用的模型：
      - 默认 .pt  —— 这是真正的交付对比（.pt 走 PyTorch，是精度基准）
      - 传 .onnx  —— 用来把「逻辑差异」和「数值差异」分开：
                    如果 onnx vs onnx 完全一致，说明剩下的 .pt vs .onnx 差异
                    纯粹来自两个推理引擎的浮点误差（conv 实现不同、CUDA vs CPU），
                    不是前后处理写错了。
    """
    from ultralytics import YOLO

    val_dir = Path(r"C:\Users\Administrator\Desktop\linux应用\apple_yolo_v1\images\val")
    imgs = sorted(p for p in val_dir.iterdir()
                  if p.suffix.lower() in {".jpg", ".jpeg", ".png"})[:n]
    if not imgs:
        sys.exit(f"[FAIL] {val_dir} 里没找到图片")

    ref = Path(ref_path) if ref_path else Path(MODEL).with_suffix(".pt")
    if not ref.exists():
        sys.exit(f"[FAIL] 参考模型不存在：{ref}")

    print(f"  拿 {len(imgs)} 张验证图，对比本脚本 vs ultralytics")
    print(f"  参考模型 {ref.name}")
    print()

    yolo = YOLO(str(ref))

    n_exact = n_diff = n_miss = 0
    worst = 1.0

    for i, p in enumerate(imgs):
        frame = cv2.imdecode(np.fromfile(str(p), dtype=np.uint8), cv2.IMREAD_COLOR)

        mine = det(frame)

        res = yolo.predict(str(p), imgsz=IMGSZ, conf=CONF_THRES, iou=IOU_THRES,
                           max_det=MAX_DET, verbose=False)[0]
        theirs = res.boxes.data.cpu().numpy()      # (N,6) xyxy,conf,cls

        # 数量对不上 -> 记一笔
        if len(mine) != len(theirs):
            n_diff += 1
            print(f"    [{i:02d}] {p.name[:40]:<40} 数量不同  本脚本 {len(mine)} vs 官方 {len(theirs)}")
            continue

        if len(mine) == 0:
            n_exact += 1
            continue

        # 配对：把 (IoU, i, j) 全排一遍，从最大的开始抢，抢过的两边都划掉。
        # 不能用「按顺序逐个找最好」的贪心 —— 那是有名的会配错的算法：
        # 前面一个框可能把后面框的最佳对象抢走，导致明明一一对应却报「对不上」。
        pairs = [(box_iou(m[None, :4], t[None, :4])[0, 0], i2, j)
                 for i2, m in enumerate(mine)
                 for j, t in enumerate(theirs)
                 if int(t[5]) == int(m[5])]
        matched = 0
        used_m, used_t = set(), set()
        for iou, i2, j in sorted(pairs, key=lambda x: -x[0]):
            if iou <= 0.95:
                break
            if i2 in used_m or j in used_t:
                continue
            used_m.add(i2)
            used_t.add(j)
            matched += 1
            worst = min(worst, iou)

        if matched == len(mine):
            n_exact += 1
        else:
            n_diff += 1
            print(f"    [{i:02d}] {p.name[:40]:<40} 框对不上  {matched}/{len(mine)}")

    print()
    print(f"  完全相同: {n_exact}/{len(imgs)}")
    print(f"  有差异  : {n_diff}/{len(imgs)}")
    if n_diff:
        print(f"  最小匹配 IoU: {worst:.4f}")
    print()
    if n_diff == 0:
        print("  [OK] 手写的前后处理和 ultralytics 完全一致，可以放心移植到 C++")
    else:
        print("  [WARN] 有差异。可能是下面两种情况之一：")
        print("         1. 参考模型是 .pt —— 那不是有效对照！见下面说明，改用 --ref 传 .onnx。")
        print("         2. 边界情况（并列置信度、IoU 刚好卡在阈值上）。")


# ---------------------------------------------------------------------------
#  为什么 --check 的参考模型要用 .onnx 而不是 .pt
# ---------------------------------------------------------------------------
#
#  ultralytics 的 predict() 会强行把 rect 设成 True（不是 cfg/default.yaml 里
#  的 rect: False，是 engine/model.py::Model.predict 里硬编码的
#  custom = {..., "rect": True, ...}）。
#
#  然后 engine/predictor.py:216 这样决定要不要用矩形输入：
#      auto = same_shapes and args.rect and (
#          self.model.format == "pt" or (self.model.dynamic and self.model.format != "imx"))
#
#  - 用 .pt 推理：format == "pt" 直接为真 -> auto=True -> 矩形 letterbox。
#    例：275x184 的图会变成 640x448（而不是 640x640），anchor 数 80*56+40*28+20*14 = 5880。
#  - 用 .onnx 推理：format != "pt"，而静态导出的 onnx dynamic=False -> auto=False
#    -> 老老实实 640x640，anchor 数 80*80+40*40+20*20 = 8400。
#
#  所以 .pt 和 .onnx 走的是两套不同的输入几何，框数天然就会差，跟前后处理写得对不对无关。
#  本脚本固定用 640x640 —— 这正是板端 RKNN 静态输入要的做法，所以拿 .onnx 当参考
#  才是同口径比较。实测 .onnx 参考下 40/40 完全一致。
#
#  顺带一提：predict() 还会强行把 conf 设成 0.25，所以脚本里的 CONF_THRES=0.25 是对得上的。



def main():
    global CAMERA_INDEX

    ap = argparse.ArgumentParser(description="用 best.onnx 做推理（摄像头 / 图片）")
    g = ap.add_mutually_exclusive_group()
    g.add_argument("--camera", action="store_true", help="用 USB 摄像头实时推理（默认）")
    g.add_argument("--image", metavar="PATH", help="对单张图片推理")
    g.add_argument("--check", action="store_true", help="和 ultralytics 对比，验证前后处理")
    ap.add_argument("--camera-index", type=int, default=CAMERA_INDEX, help="摄像头序号")
    ap.add_argument("--out-dir", default="D:/apple_runs/onnx_out", help="--image 的结果图目录")
    ap.add_argument("--model", default=MODEL, help="onnx 模型路径")
    ap.add_argument("--n", type=int, default=40, help="--check 对比几张图")
    ap.add_argument("--ref", help="--check 的参考模型，默认用同目录的 .pt；传 .onnx 可隔离数值差异")
    args = ap.parse_args()

    CAMERA_INDEX = args.camera_index

    model = Path(args.model)
    print("=" * 74)
    print("  best.onnx 推理 —— 手写前后处理（对齐 ultralytics）")
    print("=" * 74)
    if not model.exists():
        sys.exit(f"[FAIL] 找不到模型：{model}")
    print(f"  模型     {model}")
    print(f"  大小     {model.stat().st_size / 1024**2:.1f} MB")
    print(f"  类别     {CLASS_NAMES}")
    print()

    det = Detector(str(model))

    # 打印一下输入输出形状，和自己算的对照
    i, o = det.sess.get_inputs()[0], det.sess.get_outputs()[0]
    print(f"  输入     {i.name} {i.shape} {i.type}")
    print(f"  输出     {o.name} {o.shape} {o.type}")
    print(f"  后端     {det.provider}")
    print()

    if args.image:
        run_image(det, args.image, args.out_dir)
    elif args.check:
        run_check(det, args.n, args.ref)
    else:
        run_camera(det)


if __name__ == "__main__":
    main()
