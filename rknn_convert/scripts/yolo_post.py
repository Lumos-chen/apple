#!/usr/bin/env python3
"""YOLOv8 4 类的 letterbox + 解码 + NMS。

输出张量形状 [1, 8, 8400]：
    前 4 行  = cx, cy, w, h   —— **已经是解码后的框**（ultralytics 导出时
                                 DFL 和 dist2bbox 都已经在 ONNX 图里做完了），
                                 单位是 640x640 输入空间的像素
    后 4 行  = 4 个类的分数     —— 没有单独的 objectness，
                                 ultralytics 导出时已经乘进去了

8400 = 80*80 + 40*40 + 20*20，三个尺度的anchor点。

所以后处理只剩：转 xyxy -> 按 conf 过滤 -> NMS。没有 DFL 要展开。
"""

import numpy as np

CLASSES = ("healthy", "wound_bite", "rotten", "burn_other")
NUM_CLASSES = len(CLASSES)


def letterbox(img: np.ndarray, new: int = 640, color: int = 114):
    """等比缩放 + 灰边填充到 new x new。

    返回 (padded_img, ratio, (pad_x, pad_y))，ratio 用来把框坐标映射回原图。
    """
    h, w = img.shape[:2]
    ratio = min(new / h, new / w)
    nh, nw = int(round(h * ratio)), int(round(w * ratio))
    resized = cv2_resize(img, nw, nh)
    canvas = np.full((new, new, 3), color, dtype=np.uint8)
    pad_y, pad_x = (new - nh) // 2, (new - nw) // 2
    canvas[pad_y:pad_y + nh, pad_x:pad_x + nw] = resized
    return canvas, ratio, (pad_x, pad_y)


def cv2_resize(img, w, h):
    """单独抽出来是为了不加 cv2 依赖也能跑（rl 里用 ctypes 之类时省事）。"""
    import cv2
    return cv2.resize(img, (w, h), interpolation=cv2.INTER_LINEAR)


def decode(output: np.ndarray, conf_thres: float = 0.25, iou_thres: float = 0.45):
    """[1,8,8400] -> (boxes_xyxy_in_640, scores, class_ids)，已经做过 NMS。"""
    # [1, 8, 8400] -> [8400, 8]
    p = np.squeeze(output, axis=0)
    if p.shape[0] == 4 + NUM_CLASSES:
        p = p.T
    assert p.shape[1] == 4 + NUM_CLASSES, f"输出形状不对: {p.shape}"

    boxes_cxcywh = p[:, :4]
    scores_all = p[:, 4:]

    cls_ids = np.argmax(scores_all, axis=1)
    scores = scores_all[np.arange(len(cls_ids)), cls_ids]

    keep = scores >= conf_thres
    if not np.any(keep):
        return np.zeros((0, 4)), np.zeros(0), np.zeros(0, dtype=int)

    boxes = boxes_cxcywh[keep]
    scores = scores[keep]
    cls_ids = cls_ids[keep]

    # cxcywh -> xyxy
    xyxy = np.empty_like(boxes)
    xyxy[:, 0] = boxes[:, 0] - boxes[:, 2] / 2
    xyxy[:, 1] = boxes[:, 1] - boxes[:, 3] / 2
    xyxy[:, 2] = boxes[:, 0] + boxes[:, 2] / 2
    xyxy[:, 3] = boxes[:, 1] + boxes[:, 3] / 2

    idx = nms(xyxy, scores, cls_ids, iou_thres)
    return xyxy[idx], scores[idx], cls_ids[idx]


def pair_iou(b, bs):
    """一个框 b(4,) 对一批框 bs(N,4) 的 IoU -> (N,)"""
    lt = np.maximum(b[:2], bs[:, :2])
    rb = np.minimum(b[2:], bs[:, 2:])
    wh = np.clip(rb - lt, 0, None)
    inter = wh[:, 0] * wh[:, 1]
    a = (b[2] - b[0]) * (b[3] - b[1])
    aa = (bs[:, 2] - bs[:, 0]) * (bs[:, 3] - bs[:, 1])
    return inter / (a + aa - inter + 1e-9)


def nms(boxes, scores, cls_ids, iou_thres):
    """按类别分组的 NMS（agnostic=False）。返回保留的下标。

    全程用**位置下标** order 索引 boxes/scores，
    不要再引入第二套原始下标 —— 两套索引混用必然错位（之前就是这么越界的）。
    """
    keep = []
    allpos = np.arange(len(boxes))
    for c in np.unique(cls_ids):
        pos = allpos[cls_ids == c]
        order = pos[np.argsort(-scores[pos])]
        while order.size > 0:
            i = int(order[0])
            keep.append(i)
            if order.size == 1:
                break
            rest = order[1:]
            iou = pair_iou(boxes[i], boxes[rest])
            order = rest[iou <= iou_thres]
    return np.array(sorted(keep), dtype=int)


def scale_boxes(boxes, ratio, pad):
    """把 640 空间的框映射回原图坐标。"""
    if len(boxes) == 0:
        return boxes
    out = boxes.copy().astype(float)
    out[:, [0, 2]] = (out[:, [0, 2]] - pad[0]) / ratio
    out[:, [1, 3]] = (out[:, [1, 3]] - pad[1]) / ratio
    return out


def iou_matrix(a, b):
    """a: (N,4) xyxy, b: (M,4) xyxy -> (N,M)"""
    if len(a) == 0 or len(b) == 0:
        return np.zeros((len(a), len(b)))
    lt = np.maximum(a[:, None, :2], b[None, :, :2])
    rb = np.minimum(a[:, None, 2:], b[None, :, 2:])
    wh = np.clip(rb - lt, 0, None)
    inter = wh[:, :, 0] * wh[:, :, 1]
    aa = (a[:, 2] - a[:, 0]) * (a[:, 3] - a[:, 1])
    bb = (b[:, 2] - b[:, 0]) * (b[:, 3] - b[:, 1])
    return inter / (aa[:, None] + bb[None, :] - inter + 1e-9)
