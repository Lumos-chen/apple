#pragma once

#include <array>
#include <string>
#include <vector>

namespace apple {

// 顺序必须和 apple.yaml 里的 names 一致，训练时就是这么编的号。
inline constexpr std::array<const char*, 4> kClassNames{"healthy", "wound_bite", "rotten", "burn_other"};

// letterbox 的账，用来把 640 空间的框还原回原图。
struct LetterboxMeta {
    int original_width = 0;
    int original_height = 0;
    int input_size = 640;
    float scale = 1.0F;
    int pad_left = 0;
    int pad_top = 0;
};

struct Detection {
    int class_id = -1;
    std::string class_name;
    float confidence = 0.0F;
    std::array<float, 4> box_xyxy{};
};

struct InferenceResult {
    int image_width = 0;
    int image_height = 0;
    LetterboxMeta letterbox;
    std::vector<Detection> detections;
};

struct DetectorConfig {
    int input_size = 640;
    int threads = 8;
    // 下面三个的取值理由见 模型训练及量化.md：
    //   conf 0.25 是 ultralytics predict 的默认值
    //   iou  0.70 是 ultralytics cfg/default.yaml 里的 iou
    //   max_nms_candidates / max_detections 是 utils/nms.py 的 max_nms / max_det
    float confidence_threshold = 0.25F;
    float nms_iou_threshold = 0.70F;
    int max_nms_candidates = 30000;
    int max_detections = 300;
};

}  // namespace apple
