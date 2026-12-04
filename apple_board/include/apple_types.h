#pragma once

#include <array>
#include <string>
#include <vector>

namespace apple {

// 顺序必须和 apple.yaml 里的 names 一致，训练时就是这么编的号。
inline constexpr std::array<const char*, 4> kClassNames{"healthy", "wound_bite", "rotten", "burn_other"};

// letterbox 的账，用来把 640 空间的框还原回原图。
//
// ⚠️ 与 cpp/include/apple_types.h 的差异（本文件夹是有意的新版本）：
//    scale 从 float 改成 **double**。基准 yolo_post.py 用的是 Python float（float64），
//    用 float32 存会在 lround/nearbyint 的临界点上差出 1 个像素，
//    而那会直接移动框坐标 —— 对拍时就成了排除不掉的噪声。
struct LetterboxMeta {
    int original_width = 0;
    int original_height = 0;
    int input_size = 640;
    double scale = 1.0;
    int pad_left = 0;
    int pad_top = 0;
    // 缩放后的尺寸（贴在 640 画布中间那一块）。是几何的一部分，存下来免得各处重算。
    int resized_width = 0;
    int resized_height = 0;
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

}  // namespace apple
