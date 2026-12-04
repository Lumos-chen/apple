#include "apple_preprocess.h"

#include <opencv2/imgproc.hpp>

#include <algorithm>
#include <cmath>
#include <stdexcept>

namespace apple {

// 逐项对齐 ultralytics 的 data/augment.py::LetterBox 和 engine/predictor.py::preprocess。
Preprocessed preprocess(const cv::Mat& image_bgr, int input_size) {
    if (image_bgr.empty() || image_bgr.type() != CV_8UC3) {
        throw std::invalid_argument("Expected non-empty CV_8UC3 BGR image");
    }

    LetterboxMeta meta;
    meta.original_width = image_bgr.cols;
    meta.original_height = image_bgr.rows;
    meta.input_size = input_size;

    // r = min(new_h / h, new_w / w)，scaleup 不设上限（和 ultralytics 默认一致）
    meta.scale = std::min(static_cast<float>(input_size) / static_cast<float>(image_bgr.rows),
                          static_cast<float>(input_size) / static_cast<float>(image_bgr.cols));

    // round(w*r), round(h*r)
    const int width = static_cast<int>(std::lround(static_cast<double>(image_bgr.cols) * meta.scale));
    const int height = static_cast<int>(std::lround(static_cast<double>(image_bgr.rows) * meta.scale));

    // 居中padding。整数除法就是 ultralytics 的 round(dw - 0.1)：
    //   dw 偶 = 2k -> round(k - 0.1) = k，整数除法也是 k
    //   dw 奇 = 2k+1 -> round(k + 0.4) = k，整数除法(2k+1)/2 也是 k
    // 所以这里不需要写那个 -0.1 的花招，但别把 center 关了。
    meta.pad_left = (input_size - width) / 2;
    meta.pad_top = (input_size - height) / 2;
    const int pad_right = input_size - width - meta.pad_left;
    const int pad_bottom = input_size - height - meta.pad_top;

    cv::Mat resized;
    cv::resize(image_bgr, resized, cv::Size(width, height), 0.0, 0.0, cv::INTER_LINEAR);

    // 填充值 114，和 ultralytics 的 PAD_VALUE 一致。填完正好是 input_size x input_size。
    cv::Mat letterboxed;
    cv::copyMakeBorder(resized, letterboxed, meta.pad_top, pad_bottom, meta.pad_left, pad_right,
                       cv::BORDER_CONSTANT, cv::Scalar(114, 114, 114));

    // BGR -> RGB。ultralytics 在 predictor.py 里做的是 img[:, :, ::-1]，
    // 效果和 cvtColor 一样；换通道和缩放/填充可交换，放前后都行。
    cv::Mat rgb;
    cv::cvtColor(letterboxed, rgb, cv::COLOR_BGR2RGB);

    // HWC -> CHW 并归一到 [0,1]。
    // RKNN 那边是在转换时用 mean_values/std_values 做，等价于这里除以 255。
    const std::size_t plane = static_cast<std::size_t>(input_size) * static_cast<std::size_t>(input_size);
    std::vector<float> tensor(3U * plane);
    for (int y = 0; y < input_size; ++y) {
        const cv::Vec3b* row = rgb.ptr<cv::Vec3b>(y);
        for (int x = 0; x < input_size; ++x) {
            const std::size_t index = static_cast<std::size_t>(y) * static_cast<std::size_t>(input_size) +
                                      static_cast<std::size_t>(x);
            tensor[index] = static_cast<float>(row[x][0]) / 255.0F;
            tensor[plane + index] = static_cast<float>(row[x][1]) / 255.0F;
            tensor[2U * plane + index] = static_cast<float>(row[x][2]) / 255.0F;
        }
    }
    return {std::move(tensor), meta};
}

}  // namespace apple
