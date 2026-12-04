#pragma once

#include <cstddef>
#include <memory>
#include <string>
#include <vector>

#include "letterbox.h"

namespace apple {

// 推理后端吐出来的原始张量。ONNX 和 RKNN 都归一化成这个形状，
// 好让 postprocess() 对两边完全一样地工作 —— 这是"前后处理只写一次"的接缝。
struct OutputTensor {
    std::vector<float> data;   // 连续 float32，长度 = channels * candidates
    std::size_t channels = 0;  // = 4 + num_classes
    std::size_t candidates = 0;  // = 8400

    const float* ptr() const { return data.data(); }
};

// 后端接口。
//
// 输入统一是 letterbox 后的 **uint8** 图（HWC RGB，640x640）。归一化谁做、
// 怎么做，由各后端自己负责，而且**两边必须都只做一次**：
//   RKNN —— 模型 config 里声明了 mean=0/std=255，RKNN 内部会除，喂 uint8 就行
//   ONNX —— 模型没声明，后端自己 /255 并转 NCHW
// 这个不对称是设计上的，不是疏漏：源头是转换时把归一化写进了 RKNN 模型。
class IBackend {
public:
    virtual ~IBackend() = default;
    virtual OutputTensor infer(const LetterboxedImage& input) = 0;
    virtual std::string describe() const = 0;
};

// 下面两个工厂只有对应的 .cpp 会被编译（CMake 里按 APPLE_BACKEND 二选一），
// 所以 PC 上不需要 rknn_api.h，板子上也不需要 onnxruntime。

// threads: ONNX Runtime 的 intra-op 线程数（PC 侧有效）
std::unique_ptr<IBackend> make_onnx_backend(const std::string& model_path, int threads = 8);

// npu_cores: 1 = 单核, 2 = 双核, 3 = 三核, 0 = 自动（板端有效）
std::unique_ptr<IBackend> make_rknn_backend(const std::string& model_path, int npu_cores = 3);

}  // namespace apple
