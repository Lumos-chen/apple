#pragma once

#include "apple_types.h"

#include <opencv2/core.hpp>

#include <vector>

namespace apple {

struct Preprocessed {
    std::vector<float> tensor;  // NCHW, RGB, 已 /255
    LetterboxMeta meta;
};

// 读图 -> 网络输入张量。
//
// 这个文件故意不包含任何 ONNX Runtime 头文件：换到板端 RKNN 时，
// 前处理是完全一样的（RKNN 也是 640x640 输入、mean 0 / std 255），
// 直接把这里链过去就行，不用改一行。
Preprocessed preprocess(const cv::Mat& image_bgr, int input_size);

}  // namespace apple
