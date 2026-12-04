#pragma once

#include <cstddef>
#include <cstdint>
#include <vector>

namespace apple {

enum class PixelFormat { BGR, RGB, GRAY };

// 非拥有视图。V4L2 的 MMAP 缓冲必须用这个来看 ——
// 它有 stride（bytesperline），每行末尾可能有 padding，不能当紧凑数组处理。
struct ImageView {
    const uint8_t* data = nullptr;
    int width = 0;
    int height = 0;
    int stride = 0;  // 每行字节数，>= width * channels
    PixelFormat format = PixelFormat::BGR;

    int channels() const { return format == PixelFormat::GRAY ? 1 : 3; }
    bool empty() const { return data == nullptr || width <= 0 || height <= 0; }

    const uint8_t* row(int y) const {
        return data + static_cast<std::ptrdiff_t>(y) * stride;
    }
};

// 拥有。跨线程传递必须用这个：
// 采集线程要把相机缓冲立刻 QBUF 归还驱动，不能把指向它的指针传出去。
struct Image {
    std::vector<uint8_t> pixels;  // 紧凑排列，stride == width * channels
    int width = 0;
    int height = 0;
    PixelFormat format = PixelFormat::BGR;

    int channels() const { return format == PixelFormat::GRAY ? 1 : 3; }
    int stride() const { return width * channels(); }
    std::size_t size_bytes() const { return pixels.size(); }
    bool empty() const { return pixels.empty() || width <= 0 || height <= 0; }

    uint8_t* row(int y) { return pixels.data() + static_cast<std::ptrdiff_t>(y) * stride(); }
    const uint8_t* row(int y) const {
        return pixels.data() + static_cast<std::ptrdiff_t>(y) * stride();
    }

    ImageView view() const {
        return ImageView{pixels.data(), width, height, stride(), format};
    }

    void allocate(int w, int h, PixelFormat fmt) {
        width = w;
        height = h;
        format = fmt;
        pixels.assign(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) *
                          static_cast<std::size_t>(channels()),
                      0);
    }
};

}  // namespace apple
