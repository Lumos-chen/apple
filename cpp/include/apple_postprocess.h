#pragma once

#include "apple_types.h"

#include <cstddef>
#include <vector>

namespace apple {

// 模型原始输出 -> 原图坐标的检测框。
//
// output 指向 (1, channels, candidates) 的连续 float 缓冲，channels 由模型决定：
//   channels = 4 + 类别数 = 4 + 4 = 8
// candidates = 8400 = 80*80 + 40*40 + 20*20（三个 stride 8/16/32 的特征图）
//
// 和 apple_preprocess.h 一样，这里不依赖 ONNX Runtime，
// 板端换成 RKNN 的 output buffer 之后这个函数原样能用。
std::vector<Detection> postprocess(const float* output, std::size_t channels,
                                   std::size_t candidates, const LetterboxMeta& meta,
                                   const DetectorConfig& config);

}  // namespace apple
