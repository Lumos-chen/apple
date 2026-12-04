#pragma once

#include "apple_types.h"

#include <onnxruntime_cxx_api.h>
#include <opencv2/core.hpp>

#include <array>
#include <string>

namespace apple {

// ONNX Runtime 的会话封装。前处理和后处理都在别的文件里，这里只管跑图。
//
// 移植到 RK3588 时这一层换成 rknn_init/rknn_run/rknn_outputs_get 就行，
// preprocess() / postprocess() 可以原样复用。
class AppleDetector {
public:
    explicit AppleDetector(const std::string& model_path, DetectorConfig config = {});

    InferenceResult infer(const cv::Mat& image_bgr);
    const std::string& model_path() const noexcept { return model_path_; }

private:
    void validate_model_contract();

    DetectorConfig config_;
    std::array<int64_t, 4> input_shape_{};
    Ort::Env environment_;
    Ort::SessionOptions session_options_;
    Ort::Session session_;
    Ort::AllocatorWithDefaultOptions allocator_;
    std::string input_name_;
    std::string output_name_;
    std::string model_path_;
};

}  // namespace apple
