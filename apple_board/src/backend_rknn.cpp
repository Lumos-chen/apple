// 板端 RKNN 后端。只在 APPLE_BACKEND=rknn 时编译。
//
// 生命周期要点（照抄 rk3588-yolo-release-v1.0/yolo/yolov5s.cpp 的结构）：
//   rknn_init 一次 -> rknn_set_core_mask -> rknn_query 拿形状 -> 循环里只
//   rknn_inputs_set / rknn_run / rknn_outputs_get。
//   这里用 rknn_inputs_set 而不是 create_mem + set_io_mem 的零拷贝路径：
//   每帧多一次 1.2 MB 的拷贝（约 0.3 ms），相对 25 ms 的 NPU 时间可以忽略，
//   换来的是少一大类生命周期 bug。真成瓶颈了再优化，先用 benchmark 说话。

#include <cstdint>
#include <fstream>
#include <iterator>
#include <stdexcept>
#include <string>
#include <vector>

#include "backend.h"
#include "rknn_api.h"

namespace apple {
namespace {

std::string ret_str(int ret) {
    return std::to_string(ret);
}

void check(int ret, const char* what) {
    if (ret != 0) {
        throw std::runtime_error(std::string("RKNN ") + what + " 失败, ret=" + ret_str(ret));
    }
}

rknn_core_mask cores_to_mask(int n) {
    switch (n) {
        case 0: return RKNN_NPU_CORE_AUTO;
        case 1: return RKNN_NPU_CORE_0;
        case 2: return RKNN_NPU_CORE_0_1;
        case 3: return RKNN_NPU_CORE_0_1_2;
        default:
            throw std::invalid_argument("npu_cores 只能是 0(自动)/1/2/3，收到 " +
                                        std::to_string(n));
    }
}

class RknnBackend final : public IBackend {
public:
    RknnBackend(const std::string& model_path, int npu_cores) {
        std::ifstream f(model_path, std::ios::binary);
        if (!f) {
            throw std::runtime_error("打不开 RKNN 模型: " + model_path);
        }
        std::vector<char> blob((std::istreambuf_iterator<char>(f)),
                               std::istreambuf_iterator<char>());
        if (blob.empty()) {
            throw std::runtime_error("RKNN 模型是空的: " + model_path);
        }
        blob_size_ = blob.size();

        check(rknn_init(&ctx_, blob.data(), static_cast<uint32_t>(blob.size()), 0, nullptr),
              "rknn_init");

        // 核掩码必须在 init 之后设。注意三核对小模型不一定更快 ——
        // 调度开销可能盖过并行收益，用 --npu-cores 实测。
        check(rknn_set_core_mask(ctx_, cores_to_mask(npu_cores)), "rknn_set_core_mask");

        rknn_sdk_version ver{};
        if (rknn_query(ctx_, RKNN_QUERY_SDK_VERSION, &ver, sizeof(ver)) == 0) {
            api_version_ = ver.api_version;
            drv_version_ = ver.drv_version;
        }

        rknn_input_output_num io_num{};
        check(rknn_query(ctx_, RKNN_QUERY_IN_OUT_NUM, &io_num, sizeof(io_num)),
              "query IN_OUT_NUM");
        if (io_num.n_input != 1) {
            throw std::runtime_error("期望 1 个输入，实际 " + std::to_string(io_num.n_input));
        }
        if (io_num.n_output != 1) {
            throw std::runtime_error("期望 1 个输出，实际 " + std::to_string(io_num.n_output));
        }
        n_output_ = io_num.n_output;

        // 输入必须是 [1,640,640,3] uint8。模型是 mean=0/std=255 转的，
        // 所以喂 uint8、让 RKNN 自己归一化。
        rknn_tensor_attr in_attr{};
        in_attr.index = 0;
        check(rknn_query(ctx_, RKNN_QUERY_INPUT_ATTR, &in_attr, sizeof(in_attr)),
              "query INPUT_ATTR");
        if (in_attr.n_dims != 4 || in_attr.dims[1] != 640 || in_attr.dims[2] != 640 ||
            in_attr.dims[3] != 3) {
            throw std::runtime_error(
                "输入形状不是 [1,640,640,3]，实际 n_dims=" + std::to_string(in_attr.n_dims) +
                " dims=[" + std::to_string(in_attr.dims[0]) + "," +
                std::to_string(in_attr.dims[1]) + "," + std::to_string(in_attr.dims[2]) + "," +
                std::to_string(in_attr.dims[3]) + "]");
        }

        // 输出是 [1,8,8400,1]（4 维，尾维是 1）—— 从 convert_fp16.log 里看到的
        // OutputOperator (1,8,8400,1)。也兼容 3 维写法。
        rknn_tensor_attr out_attr{};
        out_attr.index = 0;
        check(rknn_query(ctx_, RKNN_QUERY_OUTPUT_ATTR, &out_attr, sizeof(out_attr)),
              "query OUTPUT_ATTR");
        if (out_attr.n_dims == 4) {
            channels_ = out_attr.dims[1];
            candidates_ = out_attr.dims[2];
        } else if (out_attr.n_dims == 3) {
            channels_ = out_attr.dims[1];
            candidates_ = out_attr.dims[2];
        } else {
            throw std::runtime_error("输出维数不支持: " + std::to_string(out_attr.n_dims));
        }
        if (out_attr.dims[0] != 1) {
            throw std::runtime_error("batch 不是 1，实际 " + std::to_string(out_attr.dims[0]));
        }
        {
            std::string d;
            for (uint32_t i = 0; i < out_attr.n_dims; ++i) {
                d += (i ? "," : "") + std::to_string(out_attr.dims[i]);
            }
            out_shape_ = "[" + d + "]";
        }
        // 两种模型都收：
        //   8  通道 = 带 DFL 尾巴的整模型（old，框已解码）
        //   68 通道 = 切掉 DFL 尾巴的 headcut（框是 4×16 个 logit，C++ 侧解码）
        // 谁是谁由 postprocess_auto() 按通道数判断，这里只保证形状认识。
        if (candidates_ != 8400 || !(channels_ == 8 || channels_ == 68)) {
            throw std::runtime_error(
                "期望输出 [.,8,8400,.] 或 [.,68,8400,.]，实际 " + out_shape_);
        }
    }

    ~RknnBackend() override {
        if (ctx_ != 0) {
            rknn_destroy(ctx_);
            ctx_ = 0;
        }
    }

    RknnBackend(const RknnBackend&) = delete;
    RknnBackend& operator=(const RknnBackend&) = delete;

    OutputTensor infer(const LetterboxedImage& input) override {
        const std::size_t expect = 640U * 640U * 3U;
        if (input.pixels.size() != expect) {
            throw std::invalid_argument("RKNN 输入应为 640x640x3 uint8，实际 " +
                                        std::to_string(input.pixels.size()) + " 字节");
        }

        rknn_input in{};
        in.index = 0;
        in.buf = const_cast<uint8_t*>(input.pixels.data());
        in.size = static_cast<uint32_t>(input.pixels.size());
        in.type = RKNN_TENSOR_UINT8;
        in.fmt = RKNN_TENSOR_NHWC;
        // pass_through=0：让 RKNN 按模型的 mean/std 做归一化。
        // 这里如果图省事改成 1，就绕过了模型里的归一化 —— 又是一次精度全崩。
        in.pass_through = 0;
        check(rknn_inputs_set(ctx_, 1, &in), "rknn_inputs_set");

        check(rknn_run(ctx_, nullptr), "rknn_run");

        rknn_output out{};
        out.index = 0;
        out.want_float = 1;   // 让 RKNN 把 fp16/int8 输出转成 float32
        out.is_prealloc = 0;
        check(rknn_outputs_get(ctx_, n_output_, &out, nullptr), "rknn_outputs_get");

        const std::size_t n = static_cast<std::size_t>(channels_) * candidates_;
        if (out.size / sizeof(float) < n) {
            rknn_outputs_release(ctx_, n_output_, &out);
            throw std::runtime_error("输出字节数不足: " + std::to_string(out.size));
        }

        OutputTensor t;
        t.channels = channels_;
        t.candidates = candidates_;
        const float* p = static_cast<const float*>(out.buf);
        t.data.assign(p, p + n);

        check(rknn_outputs_release(ctx_, n_output_, &out), "rknn_outputs_release");
        return t;
    }

    std::string describe() const override {
        return "RKNN  api=" + api_version_ + "  driver=" + drv_version_ +
               "  输出=" + out_shape_ + "  模型=" + std::to_string(blob_size_) + "B";
    }

private:
    rknn_context ctx_ = 0;
    uint32_t n_output_ = 0;
    std::size_t channels_ = 0;
    std::size_t candidates_ = 0;
    std::size_t blob_size_ = 0;
    std::string out_shape_;
    std::string api_version_ = "?";
    std::string drv_version_ = "?";
};

}  // namespace

std::unique_ptr<IBackend> make_rknn_backend(const std::string& model_path, int npu_cores) {
    return std::make_unique<RknnBackend>(model_path, npu_cores);
}

}  // namespace apple
