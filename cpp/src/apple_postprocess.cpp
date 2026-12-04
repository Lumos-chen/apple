#include "apple_postprocess.h"

#include <algorithm>
#include <cmath>
#include <cstddef>
#include <stdexcept>
#include <vector>

namespace apple {
namespace {

float clamp_float(float value, float low, float high) {
    return std::max(low, std::min(value, high));
}

struct Candidate {
    int class_id;
    float confidence;
    std::array<float, 4> box;
};

float iou(const Candidate& left, const Candidate& right) {
    const float x1 = std::max(left.box[0], right.box[0]);
    const float y1 = std::max(left.box[1], right.box[1]);
    const float x2 = std::min(left.box[2], right.box[2]);
    const float y2 = std::min(left.box[3], right.box[3]);
    const float intersection = std::max(0.0F, x2 - x1) * std::max(0.0F, y2 - y1);
    const float area_left = std::max(0.0F, left.box[2] - left.box[0]) *
                            std::max(0.0F, left.box[3] - left.box[1]);
    const float area_right = std::max(0.0F, right.box[2] - right.box[0]) *
                             std::max(0.0F, right.box[3] - right.box[1]);
    return intersection / std::max(1e-6F, area_left + area_right - intersection);
}

}  // namespace

std::vector<Detection> postprocess(const float* output, std::size_t channels,
                                   std::size_t candidates, const LetterboxMeta& meta,
                                   const DetectorConfig& config) {
    const std::size_t class_count = kClassNames.size();
    if (output == nullptr || candidates == 0U) {
        throw std::runtime_error("Empty YOLO output");
    }
    if (channels != 4U + class_count) {
        throw std::runtime_error("Expected YOLO output [1,4+nc,N] with 4+nc=" +
                                 std::to_string(4U + class_count) + ", got channels=" +
                                 std::to_string(channels) +
                                 " (旧版 ultralytics 导出的是 xyxy 且 nc 不同，确认一下模型)");
    }

    // 输出是按通道优先排的：先 4 个框参数，再 class_count 个类别分数，每个都是 candidates 长。
    const float* cx_row = output;
    const float* cy_row = output + candidates;
    const float* w_row = output + 2U * candidates;
    const float* h_row = output + 3U * candidates;

    std::vector<Candidate> pending;
    pending.reserve(256);
    for (std::size_t index = 0; index < candidates; ++index) {
        // 取分数最高的那一类。用 > 而不是 >=，并列时保留编号小的那个，
        // 和 numpy 的 argmax 行为一致。
        const float* scores = output + 4U * candidates + index;
        int class_id = 0;
        float confidence = scores[0];
        for (std::size_t cls = 1; cls < class_count; ++cls) {
            const float score = scores[cls * candidates];
            if (score > confidence) {
                confidence = score;
                class_id = static_cast<int>(cls);
            }
        }
        if (confidence <= config.confidence_threshold) continue;

        // ⚠️ 这里输出的是 **cx, cy, w, h**（中心点 + 宽高），不是 xyxy！
        //
        // 这个版本的 ultralytics 把 Detect.xyxy 默认设成了 False
        // （nn/modules/head.py:88，decode_bboxes(..., xywh=True)），
        // 所以导出的 ONNX 出来就是 cxcywh。utils/nms.py:91 会在做 NMS 之前
        // 自己先 xywh2xyxy 一次，我们这里等价地补上。
        //
        // 千万别跳过这一步：不转换的话 w/h 会当成右下角坐标用，
        // 算出来的框宽高是负的，IoU 恒等于 0，NMS 一个框都抑制不掉。
        // 表现是「框全部错位」+「框数比正常多好几倍」。
        const float cx = cx_row[index];
        const float cy = cy_row[index];
        const float half_w = w_row[index] / 2.0F;
        const float half_h = h_row[index] / 2.0F;
        pending.push_back({class_id, confidence,
                           {cx - half_w, cy - half_h, cx + half_w, cy + half_h}});
    }

    // 置信度从高到低。stable_sort 保证并列时保持原顺序。
    std::stable_sort(pending.begin(), pending.end(),
                     [](const Candidate& a, const Candidate& b) { return a.confidence > b.confidence; });
    if (pending.size() > static_cast<std::size_t>(config.max_nms_candidates)) {
        pending.resize(static_cast<std::size_t>(config.max_nms_candidates));
    }

    // 逐个和已保留的框比，重叠超阈值就丢。
    // 只和同类的框比 —— 等价于 ultralytics 给每个框加上 cls * max_wh 再统一 NMS 的那个技巧，
    // 效果都是「按类别分别做 NMS」，不同类的框不会互相压制。
    std::vector<Candidate> kept;
    kept.reserve(pending.size());
    for (const Candidate& candidate : pending) {
        bool suppressed = false;
        for (const Candidate& selected : kept) {
            if (candidate.class_id == selected.class_id &&
                iou(candidate, selected) > config.nms_iou_threshold) {
                suppressed = true;
                break;
            }
        }
        if (!suppressed) kept.push_back(candidate);
        if (kept.size() >= static_cast<std::size_t>(config.max_detections)) break;
    }

    // 640 空间 -> 原图。letterbox 的逆运算：先减 padding，再除以缩放比，最后裁到图内。
    //
    // 上界裁到 original_width / original_height，不是 -1：
    // utils/ops.py::clip_boxes 用的就是 clamp_(0, w) / clamp_(0, h)，
    // 右下角是开区间。写成 w-1 的话贴边的框会短 1 像素。
    std::vector<Detection> detections;
    detections.reserve(kept.size());
    for (const Candidate& candidate : kept) {
        auto box = candidate.box;
        box[0] = clamp_float((box[0] - static_cast<float>(meta.pad_left)) / meta.scale,
                             0.0F, static_cast<float>(meta.original_width));
        box[2] = clamp_float((box[2] - static_cast<float>(meta.pad_left)) / meta.scale,
                             0.0F, static_cast<float>(meta.original_width));
        box[1] = clamp_float((box[1] - static_cast<float>(meta.pad_top)) / meta.scale,
                             0.0F, static_cast<float>(meta.original_height));
        box[3] = clamp_float((box[3] - static_cast<float>(meta.pad_top)) / meta.scale,
                             0.0F, static_cast<float>(meta.original_height));
        detections.push_back({candidate.class_id,
                              kClassNames[static_cast<std::size_t>(candidate.class_id)],
                              candidate.confidence, box});
    }
    return detections;
}

}  // namespace apple
