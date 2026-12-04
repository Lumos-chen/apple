// PC 端 ONNX Runtime 后端。只在 APPLE_BACKEND=onnx 时编译。
//
// 它和 RKNN 后端最要紧的差别在归一化：
//   ONNX 模型是「裸」的 —— 导出时没有 mean/std，所以这里必须自己
//       HWC uint8 -> NCHW float32 并 /255   （由 to_nchw_float 负责）
//   RKNN 模型把 mean=0/std=255 写进了 config，喂 uint8 让 RKNN 自己除。
// 两边**各做一次**才对等。这个不对称是设计使然，不是谁写漏了。

#include <memory>
#include <stdexcept>
#include <string>
#include <vector>

#include "backend.h"
#include "onnxruntime_cxx_api.h"

namespace apple {
namespace {

class OnnxBackend final : public IBackend {
public:
    OnnxBackend(const std::string& model_path, int threads)
        : env_(ORT_LOGGING_LEVEL_WARNING, "apple_board") {
        opts_.SetIntraOpNumThreads(threads);
        opts_.SetInterOpNumThreads(1);
        opts_.SetExecutionMode(ExecutionMode::ORT_SEQUENTIAL);
        opts_.SetGraphOptimizationLevel(GraphOptimizationLevel::ORT_ENABLE_ALL);

        session_ = std::make_unique<Ort::Session>(env_, model_path.c_str(), opts_);

        Ort::AllocatorWithDefaultOptions allocator;
        if (session_->GetInputCount() != 1 || session_->GetOutputCount() != 1) {
            throw std::runtime_error("期望 1 输入 1 输出，实际 " +
                                     std::to_string(session_->GetInputCount()) + "/" +
                                     std::to_string(session_->GetOutputCount()));
        }

        // ORT 1.12 的 ORT_API_VERSION 是 12，Get*NameAllocated 要 13 才有。
        // apple_detector.cpp 里也是这么绕的，保持一致。
#if ORT_API_VERSION >= 13
        {
            auto n = session_->GetInputNameAllocated(0, allocator);
            input_name_ = n.get();
        }
        {
            auto n = session_->GetOutputNameAllocated(0, allocator);
            output_name_ = n.get();
        }
#else
        {
            char* n = session_->GetInputName(0, allocator);
            input_name_ = n;
            allocator.Free(n);
        }
        {
            char* n = session_->GetOutputName(0, allocator);
            output_name_ = n;
            allocator.Free(n);
        }
#endif

        // 输入契约：[1,3,640,640] float32
        Ort::TypeInfo in_info = session_->GetInputTypeInfo(0);
        auto in_shape = in_info.GetTensorTypeAndShapeInfo().GetShape();
        if (in_shape.size() != 4 || in_shape[0] != 1 || in_shape[1] != 3 ||
            in_shape[2] != 640 || in_shape[3] != 640) {
            throw std::runtime_error("ONNX 输入不是 [1,3,640,640]");
        }
        input_shape_ = {1, 3, 640, 640};

        // 输出契约：[1,8,8400]
        Ort::TypeInfo out_info = session_->GetOutputTypeInfo(0);
        auto out_shape = out_info.GetTensorTypeAndShapeInfo().GetShape();
        if (out_shape.size() != 3 || out_shape[0] != 1) {
            throw std::runtime_error("ONNX 输出不是 3 维 [1,C,N]");
        }
        channels_ = static_cast<std::size_t>(out_shape[1]);
        candidates_ = static_cast<std::size_t>(out_shape[2]);
        // 8 = 带 DFL 尾巴的整模型，68 = 切掉尾巴的 headcut（见 postprocess.h）。
        // 两种都收，怎么解码由 postprocess_auto() 按通道数决定。
        if (candidates_ != 8400 || !(channels_ == 8 || channels_ == 68)) {
            throw std::runtime_error("ONNX 输出期望 [1,8,8400] 或 [1,68,8400]，实际 [" +
                                     std::to_string(out_shape[0]) + "," +
                                     std::to_string(out_shape[1]) + "," +
                                     std::to_string(out_shape[2]) + "]");
        }
        out_shape_str_ = "[" + std::to_string(out_shape[0]) + "," +
                         std::to_string(out_shape[1]) + "," + std::to_string(out_shape[2]) + "]";
    }

    OutputTensor infer(const LetterboxedImage& input) override {
        if (input.meta.input_size != 640) {
            throw std::invalid_argument("ONNX 后端只支持 640 输入");
        }
        if (input.pixels.size() != 640U * 640U * 3U) {
            throw std::invalid_argument("ONNX 输入应为 640x640x3 uint8，实际 " +
                                        std::to_string(input.pixels.size()) + " 字节");
        }

        // 唯一的归一化点：HWC uint8 -> NCHW float32 /255
        to_nchw_float(input, nchw_);

        Ort::MemoryInfo mem = Ort::MemoryInfo::CreateCpu(OrtArenaAllocator, OrtMemTypeDefault);
        Ort::Value tensor = Ort::Value::CreateTensor<float>(
            mem, nchw_.data(), nchw_.size(), input_shape_.data(), input_shape_.size());

        const char* in_names[] = {input_name_.c_str()};
        const char* out_names[] = {output_name_.c_str()};
        auto outs = session_->Run(Ort::RunOptions{nullptr}, in_names, &tensor, 1, out_names, 1);
        if (outs.size() != 1) {
            throw std::runtime_error("ONNX 返回了 " + std::to_string(outs.size()) + " 个输出");
        }

        // 注意：GetTensorTypeAndShapeInfo() 返回的对象内部持有对 TypeInfo 的引用，
        // 所以必须先落到具名局部变量再取 shape，不能直接串成一串临时对象。
        Ort::TensorTypeAndShapeInfo info = outs.front().GetTensorTypeAndShapeInfo();
        auto shape = info.GetShape();
        if (shape.size() != 3 || static_cast<std::size_t>(shape[1]) != channels_ ||
            static_cast<std::size_t>(shape[2]) != candidates_) {
            throw std::runtime_error("ONNX 输出形状变了");
        }

        const float* p = outs.front().GetTensorData<float>();
        OutputTensor t;
        t.channels = channels_;
        t.candidates = candidates_;
        t.data.assign(p, p + channels_ * candidates_);
        return t;
    }

    std::string describe() const override {
        // 走 C API 的 OrtGetApiBase()，不走 Ort::GetVersionString() ——
        // 后者在 ORT 1.12 的 C++ 包装里还没有。这里只要一个版本号，
        // 犯不着为它引一个跟版本绑定的封装。
        const char* ver = OrtGetApiBase()->GetVersionString();
        return "ONNXRuntime " + std::string(ver ? ver : "?") + "  输出=" + out_shape_str_;
    }

private:
    Ort::Env env_;
    Ort::SessionOptions opts_;
    std::unique_ptr<Ort::Session> session_;
    std::string input_name_;
    std::string output_name_;
    std::vector<int64_t> input_shape_;
    std::size_t channels_ = 0;
    std::size_t candidates_ = 0;
    std::string out_shape_str_;
    std::vector<float> nchw_;
};

}  // namespace

std::unique_ptr<IBackend> make_onnx_backend(const std::string& model_path, int threads) {
    return std::make_unique<OnnxBackend>(model_path, threads);
}

}  // namespace apple
