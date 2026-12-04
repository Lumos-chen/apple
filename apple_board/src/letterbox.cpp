#include "letterbox.h"

#include <algorithm>
#include <cmath>
#include <cstring>
#include <stdexcept>

namespace apple {
namespace {

// 等价 Python 的 round()：四舍六入五成双。
// std::nearbyint 默认舍入模式就是 FE_TONEAREST（五成双），
// 而 std::lround 是「五入远离零」—— 在 x.5 上两者差 1，会移动框。
inline int py_round_to_int(double v) {
    return static_cast<int>(std::nearbyint(v));
}

// 等价 cv::saturate_cast<uchar>(float)：cvRound 也是五成双，然后夹到 [0,255]。
inline uint8_t saturate_u8(float v) {
    const float r = std::nearbyint(v);
    if (r <= 0.0F) return 0;
    if (r >= 255.0F) return 255;
    return static_cast<uint8_t>(r);
}

// 一个方向的采样表：目标下标 -> (源下标, 权重)。
// 映射用 (dst+0.5)*scale - 0.5，越界按 replicate 处理 —— 和 OpenCV resize 一致。
struct Axis {
    int idx0 = 0;   // 左/上抽样点
    int idx1 = 0;   // 右/下抽样点
    float w1 = 0.0F;  // idx1 的权重；idx0 是 1-w1
};

void build_axis(int dst_size, int src_size, std::vector<Axis>& out) {
    out.resize(static_cast<std::size_t>(dst_size));
    const double scale = static_cast<double>(src_size) / dst_size;
    for (int d = 0; d < dst_size; ++d) {
        float f = static_cast<float>((d + 0.5) * scale - 0.5);
        int i = static_cast<int>(std::floor(f));
        float frac = f - i;
        if (i < 0) {
            i = 0;
            frac = 0.0F;
        }
        if (i >= src_size - 1) {
            i = src_size - 1;
            frac = 0.0F;
        }
        Axis a;
        a.idx0 = i;
        a.idx1 = std::min(i + 1, src_size - 1);
        a.w1 = frac;
        out[static_cast<std::size_t>(d)] = a;
    }
}

}  // namespace

LetterboxMeta letterbox_geometry(int src_w, int src_h, int input_size) {
    if (src_w <= 0 || src_h <= 0) {
        throw std::invalid_argument("letterbox_geometry: 源图尺寸非法");
    }
    if (input_size <= 0) {
        throw std::invalid_argument("letterbox_geometry: input_size 非法");
    }

    // ratio 用 double。基准 yolo_post.py 是 Python float（float64）；
    // 用 float32 存会在舍入临界点上差出 1 个像素。
    const double ratio = std::min(static_cast<double>(input_size) / src_h,
                                  static_cast<double>(input_size) / src_w);

    LetterboxMeta m;
    m.original_width = src_w;
    m.original_height = src_h;
    m.input_size = input_size;
    m.scale = ratio;
    m.resized_width = py_round_to_int(src_w * ratio);
    m.resized_height = py_round_to_int(src_h * ratio);
    m.pad_left = (input_size - m.resized_width) / 2;
    m.pad_top = (input_size - m.resized_height) / 2;
    return m;
}

LetterboxedImage letterbox(const ImageView& src, int input_size, int pad_value,
                           PixelFormat output_format) {
    if (src.empty()) {
        throw std::invalid_argument("letterbox: 输入为空");
    }
    if (src.channels() != 3) {
        throw std::invalid_argument("letterbox: 只支持 3 通道输入");
    }

    LetterboxedImage out;
    out.meta = letterbox_geometry(src.width, src.height, input_size);

    const int dst_w = out.meta.resized_width;
    const int dst_h = out.meta.resized_height;
    const int pad_left = out.meta.pad_left;
    const int pad_top = out.meta.pad_top;

    const std::size_t row_bytes = static_cast<std::size_t>(input_size) * 3U;
    out.pixels.assign(row_bytes * static_cast<std::size_t>(input_size),
                      static_cast<uint8_t>(pad_value));

    std::vector<Axis> ax;
    std::vector<Axis> ay;
    build_axis(dst_w, src.width, ax);
    build_axis(dst_h, src.height, ay);

    const bool swap = (src.format != output_format);

    for (int dy = 0; dy < dst_h; ++dy) {
        const Axis& ya = ay[static_cast<std::size_t>(dy)];
        const uint8_t* r0 = src.row(ya.idx0);
        const uint8_t* r1 = src.row(ya.idx1);
        const float wy0 = 1.0F - ya.w1;
        const float wy1 = ya.w1;

        uint8_t* drow = out.pixels.data() +
                        static_cast<std::size_t>(pad_top + dy) * row_bytes +
                        static_cast<std::size_t>(pad_left) * 3U;

        for (int dx = 0; dx < dst_w; ++dx) {
            const Axis& xa = ax[static_cast<std::size_t>(dx)];
            const float wx0 = 1.0F - xa.w1;
            const float wx1 = xa.w1;

            const std::size_t o0 = static_cast<std::size_t>(xa.idx0) * 3U;
            const std::size_t o1 = static_cast<std::size_t>(xa.idx1) * 3U;

            float c[3];
            for (int k = 0; k < 3; ++k) {
                const float v00 = r0[o0 + k];
                const float v01 = r0[o1 + k];
                const float v10 = r1[o0 + k];
                const float v11 = r1[o1 + k];
                c[k] = wy0 * (wx0 * v00 + wx1 * v01) +
                       wy1 * (wx0 * v10 + wx1 * v11);
            }

            uint8_t* p = drow + static_cast<std::size_t>(dx) * 3U;
            if (swap) {
                p[0] = saturate_u8(c[2]);
                p[1] = saturate_u8(c[1]);
                p[2] = saturate_u8(c[0]);
            } else {
                p[0] = saturate_u8(c[0]);
                p[1] = saturate_u8(c[1]);
                p[2] = saturate_u8(c[2]);
            }
        }
    }
    return out;
}

void to_nchw_float(const LetterboxedImage& lb, std::vector<float>& out) {
    const std::size_t plane = static_cast<std::size_t>(lb.meta.input_size) *
                              static_cast<std::size_t>(lb.meta.input_size);
    out.resize(plane * 3U);

    const uint8_t* p = lb.pixels.data();
    for (std::size_t i = 0; i < plane; ++i) {
        out[i] = static_cast<float>(p[i * 3U + 0U]) / 255.0F;
        out[plane + i] = static_cast<float>(p[i * 3U + 1U]) / 255.0F;
        out[2U * plane + i] = static_cast<float>(p[i * 3U + 2U]) / 255.0F;
    }
}

void unletterbox(std::array<float, 4>& box, const LetterboxMeta& meta) {
    // 用 double 做 `(x - pad) / scale`，和 yolo_post.py 的
    // `(out - pad) / ratio`（Python float 即 float64）逐位对齐。
    // 不要改成「乘以 1/scale 的 float 倒数」—— 那会引入 ~1e-7 的相对误差，
    // 虽然只值 1e-4 像素，但对拍时会变成排除不掉的脏数字。
    const double px = meta.pad_left;
    const double py = meta.pad_top;
    box[0] = static_cast<float>((static_cast<double>(box[0]) - px) / meta.scale);
    box[1] = static_cast<float>((static_cast<double>(box[1]) - py) / meta.scale);
    box[2] = static_cast<float>((static_cast<double>(box[2]) - px) / meta.scale);
    box[3] = static_cast<float>((static_cast<double>(box[3]) - py) / meta.scale);
}

}  // namespace apple
