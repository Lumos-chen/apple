#pragma once

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

#include "image.h"

namespace apple {

// libjpeg-turbo 的薄封装：MJPG 解成 RGB、RGB 编成 JPEG。
//
// 为什么自己包一层而不是用 cv::imdecode：
//   板子上没有 OpenCV。而交叉编译往 sysroot 里拖 OpenCV 会毁掉"只用十几个
//   头文件"这个前提（见 README 的取舍表）—— OpenCV 的 -dev 带着几十个传递
//   依赖，是交叉编译最容易翻车的地方。libjpeg-turbo 板端已有运行时，
//   只需补一个 -dev 头 + 两个 .so。
//
// 为什么输出 RGB 而不是 BGR：
//   V4L2 摄像头原生的 YUYV/MJPG 走 libjpeg 的 JCS_RGB 是**零拷贝**直接得到
//   RGB 的（JCS_BGR 在标准 libjpeg 里不存在，只有 turbo 的 JCS_EXT_BGR 才有）。
//   而流水线的 letterbox(output_format=RGB) 本来就要 RGB —— 让源直接给 RGB，
//   这条链路上**一次通道交换都不需要**。反过来如果这里出 BGR，letterbox 还得
//   再逐像素换回来，白付一遍 2.7M 次操作。
//
// 这个类**不持有跨帧状态**，每次 decode/encode 自己建/毁 cinfo。
// 每帧多几百 KB 的 malloc/free（约 0.5 ms），换来的是 libjpeg 的 longjmp
// 错误恢复不会被上一次调用的残留状态污染 —— 摄像头偶尔吐一帧坏 MJPG 是常事，
// 复用 cinfo 时那种"坏帧之后永久解不出来"的 bug 很难查。
class JpegCodec {
public:
    struct Options {
        int quality = 80;      // 编码质量（MJPEG-over-HTTP 兜底用）
        bool fast_dct = true;  // 解码走 turbo 的快速 DCT，快 2 倍、画质差一点
    };

    JpegCodec() = default;
    explicit JpegCodec(Options opts) : opts_(opts) {}

    // MJPG -> RGB，紧凑排列。灰度 JPEG 也能解（输出按 RGB 三通道展开）。
    bool decode(const std::uint8_t* data, std::size_t size, Image& out);

    // RGB -> JPEG。编到内存里（MJPEG-over-HTTP 每帧发一个独立的 JPEG）。
    bool encode(const ImageView& src, std::vector<std::uint8_t>& out);

    // 只读头不解像素：不付解码代价就能确认尺寸和颜色分量。
    // 用来判断"驱动报的 640x480 和实际码流里的尺寸是否一致"——
    // 不一致说明 S_FMT 被驱动改过而没回读，那种花屏查起来很费劲。
    bool probe(const std::uint8_t* data, std::size_t size, int& w, int& h, int& components);

    const std::string& last_error() const { return err_; }

private:
    Options opts_;
    std::string err_;
};

}  // namespace apple
