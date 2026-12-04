#include "apple_detector.h"

#include "apple_postprocess.h"
#include "apple_preprocess.h"

#include <stdexcept>
#include <string>
#include <vector>

namespace apple {
namespace {

std::string input_name(Ort::Session& session, Ort::AllocatorWithDefaultOptions& allocator) {
#if ORT_API_VERSION >= 13
    auto value = session.GetInputNameAllocated(0, allocator);
    return value.get();
#else
    char* value = session.GetInputName(0, allocator);
    std::string result(value);
    allocator.Free(value);
    return result;
#endif
}

std::string output_name(Ort::Session& session, Ort::AllocatorWithDefaultOptions& allocator) {
#if ORT_API_VERSION >= 13
    auto value = session.GetOutputNameAllocated(0, allocator);
    return value.get();
#else
    char* value = session.GetOutputName(0, allocator);
    std::string result(value);
    allocator.Free(value);
    return result;
#endif
}

std::string shape_to_string(const std::vector<int64_t>& shape) {
    std::string text = "[";
    for (std::size_t i = 0; i < shape.size(); ++i) {
        if (i != 0U) text += ",";
        text += std::to_string(shape[i]);
    }
    return text + "]";
}

}  // namespace

AppleDetector::AppleDetector(const std::string& model_path, DetectorConfig config)
    : config_(config), input_shape_{1, 3, config.input_size, config.input_size},
      environment_(ORT_LOGGING_LEVEL_WARNING, "apple_damage_cpp"), session_options_(), session_(nullptr),
      model_path_(model_path) {
    if (model_path_.empty()) {
        throw std::invalid_argument("Model path must not be empty");
    }
    session_options_.SetIntraOpNumThreads(config_.threads);
    session_options_.SetInterOpNumThreads(1);
    session_options_.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
    session_options_.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

    session_ = Ort::Session(environment_, model_path_.c_str(), session_options_);
    input_name_ = input_name(session_, allocator_);
    output_name_ = output_name(session_, allocator_);
    validate_model_contract();
}

void AppleDetector::validate_model_contract() {
    if (session_.GetInputCount() != 1U || session_.GetOutputCount() != 1U) {
        throw std::runtime_error("Expected one input and one output");
    }
    // ⚠️ TypeInfo 必须先存进具名局部变量，不能写成
    //     session_.GetInputTypeInfo(0).GetTensorTypeAndShapeInfo()
    //   GetInputTypeInfo 返回的 TypeInfo 是临时对象，而 GetTensorTypeAndShapeInfo
    //   返回的对象内部持有指向它的指针；整条表达式结束时临时对象析构，
    //   里面的 OrtTypeInfo 被释放，后面读 GetElementType()/GetShape() 就是野指针。
    const Ort::TypeInfo input_type = session_.GetInputTypeInfo(0);
    const Ort::TypeInfo output_type = session_.GetOutputTypeInfo(0);
    const auto input_info = input_type.GetTensorTypeAndShapeInfo();
    const auto output_info = output_type.GetTensorTypeAndShapeInfo();

    if (input_info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT ||
        output_info.GetElementType() != ONNX_TENSOR_ELEMENT_DATA_TYPE_FLOAT) {
        throw std::runtime_error("This detector expects float32 input/output");
    }

    const std::vector<int64_t> expected_input{1, 3, config_.input_size, config_.input_size};
    if (input_info.GetShape() != expected_input) {
        throw std::runtime_error("Expected input " + shape_to_string(expected_input) + ", got " +
                                 shape_to_string(input_info.GetShape()));
    }

    // 输出必须是 (1, 4+类别数, 8400)。
    // channels 对不上通常意味着：模型是旧版 ultralytics 导的（那会儿是 xyxy、且 DFL 没解码），
    // 或者类别数和 kClassNames 不一致。这两种都会让后处理读错内存，所以这里直接拦掉。
    const std::vector<int64_t> output_shape = output_info.GetShape();
    const int64_t expected_channels = 4 + static_cast<int64_t>(kClassNames.size());
    if (output_shape.size() != 3U || output_shape[0] != 1 || output_shape[1] != expected_channels) {
        throw std::runtime_error("Expected output [1," + std::to_string(expected_channels) +
                                 ",8400], got " + shape_to_string(output_shape));
    }
    if (output_shape[2] != 8400) {
        throw std::runtime_error("Expected 8400 candidates, got " + std::to_string(output_shape[2]) +
                                 " (确认导出时 imgsz=640 且没开动态 shape)");
    }
}

InferenceResult AppleDetector::infer(const cv::Mat& image_bgr) {
    Preprocessed preprocessed = preprocess(image_bgr, config_.input_size);

    Ort::MemoryInfo memory = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
    Ort::Value input_tensor = Ort::Value::CreateTensor<float>(memory, preprocessed.tensor.data(),
                                                              preprocessed.tensor.size(), input_shape_.data(), 4);
    const char* inputs[]{input_name_.c_str()};
    const char* outputs[]{output_name_.c_str()};
    std::vector<Ort::Value> result = session_.Run(Ort::RunOptions{nullptr}, inputs, &input_tensor, 1, outputs, 1);

    const auto shape = result.front().GetTensorTypeAndShapeInfo().GetShape();
    InferenceResult inference;
    inference.image_width = image_bgr.cols;
    inference.image_height = image_bgr.rows;
    inference.letterbox = preprocessed.meta;
    inference.detections = postprocess(result.front().GetTensorData<float>(),
                                       static_cast<std::size_t>(shape[1]),
                                       static_cast<std::size_t>(shape[2]),
                                       preprocessed.meta, config_);
    return inference;
}

}  // namespace apple
