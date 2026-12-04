// JpegCodec 的单元测试。PC 和板子上都能编、都能跑（都只需要 libjpeg）。
//
// 重点测三件事，都不是"能解码"这种显然的：
//   1) **坏帧不能把进程带走**。libjpeg 出错默认是 exit()，而摄像头吐坏 MJPG
//      是常态。这里专门喂截断的、全 0 的、随机字节的码流，要求返回 false
//      而不是崩溃 —— 这是这个封装存在的**首要理由**。
//   2) 灰度 JPEG 也要能解（有些摄像头/某些分辨率下驱动会回灰度）。
//   3) 编码器按 stride 逐行走：源图带 padding 时不能解出斜条纹。
//
// 编：g++ -std=c++17 -O2 -Iinclude tests/test_jpeg.cpp src/jpeg.cpp -ljpeg -o test_jpeg
// 跑：./test_jpeg

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

#include "jpeg.h"

using namespace apple;

namespace {

int g_failed = 0;
int g_total = 0;

void check(bool ok, const char* what) {
    ++g_total;
    if (!ok) {
        ++g_failed;
        std::printf("  [FAIL] %s\n", what);
    } else {
        std::printf("  [ ok ] %s\n", what);
    }
}

// 造一张有梯度和色块的图。纯色或纯渐变都测不出通道顺序错乱 ——
// R 和 B 对调的 bug 在灰阶图上完全看不出来。
Image make_test_image(int w, int h, int pad_stride = 0) {
    Image img;
    img.width = w;
    img.height = h;
    img.format = PixelFormat::RGB;
    const int stride = pad_stride > 0 ? pad_stride : w * 3;
    img.pixels.assign(static_cast<std::size_t>(stride) * h, 0);
    for (int y = 0; y < h; ++y) {
        for (int x = 0; x < w; ++x) {
            // 左上角偏红、右上角偏绿、下方偏蓝 —— 三个通道各不相同，
            // 交换任何一个通道都会让下面的逐点比对炸掉。
            const int r = (255 * x) / (w > 1 ? w - 1 : 1);
            const int g = (255 * y) / (h > 1 ? h - 1 : 1);
            const int b = (x + y) % 256;
            std::uint8_t* p = img.pixels.data() + static_cast<std::size_t>(y) * stride + x * 3;
            p[0] = static_cast<std::uint8_t>(r);
            p[1] = static_cast<std::uint8_t>(g);
            p[2] = static_cast<std::uint8_t>(b);
        }
    }
    return img;
}

// 用外部的 cjpeg 造一个真 JPEG 不现实，就用我们自己的编码器造，
// 再让解码器解回来 —— 自产自销，但足以覆盖 JCS_RGB 通路和错误路径。
void test_roundtrip() {
    std::printf("\n== 编解码往返 ==\n");
    JpegCodec codec;
    const Image src = make_test_image(320, 240);

    std::vector<std::uint8_t> jpg;
    check(codec.encode(src.view(), jpg), "编码成功");
    check(jpg.size() > 100, "码流不是空的");
    check(jpg[0] == 0xFF && jpg[1] == 0xD8, "是 JPEG 的 SOI 标记");

    Image dec;
    check(codec.decode(jpg.data(), jpg.size(), dec), "解码成功");
    check(dec.width == 320 && dec.height == 240, "尺寸还原正确");
    check(dec.format == PixelFormat::RGB, "输出格式是 RGB");
    check(dec.pixels.size() == 320u * 240u * 3u, "缓冲大小对");

    // JPEG 是有损的，不能要求逐位相同。但**通道顺序**必须对，所以看的是
    // "每个位置的颜色对不对"，均方误差要小到只有压缩噪声的量级。
    // 如果 R/B 反了，这个数会大得离谱（几十上百），一眼就能看出来。
    double se = 0.0;
    for (std::size_t i = 0; i < dec.pixels.size(); ++i) {
        const double d = static_cast<double>(dec.pixels[i]) - static_cast<double>(src.pixels[i]);
        se += d * d;
    }
    const double rmse = std::sqrt(se / static_cast<double>(dec.pixels.size()));
    std::printf("       往返 RMSE = %.2f（质量 80 的正常量级是 2~6）\n", rmse);
    check(rmse < 15.0, "往返 RMSE 在压缩噪声量级内（通道顺序没错）");
}

void test_probe() {
    std::printf("\n== 只读头不解像素 ==\n");
    JpegCodec codec;
    const Image src = make_test_image(640, 480);
    std::vector<std::uint8_t> jpg;
    check(codec.encode(src.view(), jpg), "编码成功");

    int w = 0, h = 0, comps = 0;
    check(codec.probe(jpg.data(), jpg.size(), w, h, comps), "probe 成功");
    check(w == 640 && h == 480, "probe 报的尺寸对");
    check(comps == 3, "probe 报 3 个分量");
}

// 这一组是核心：坏数据必须**返回 false**，绝不能 longjmp 到你没接管的地方
// 然后 exit()。每个用例单独一行，哪个崩了一眼看得出是哪个。
void test_corrupt_is_not_fatal() {
    std::printf("\n== 坏帧不能把进程带走 ==\n");
    JpegCodec codec;
    const Image src = make_test_image(160, 120);
    std::vector<std::uint8_t> good;
    codec.encode(src.view(), good);

    Image out;

    // 1) 截断：只给前 1/3 的码流
    std::vector<std::uint8_t> truncated(good.begin(), good.begin() + good.size() / 3);
    check(!codec.decode(truncated.data(), truncated.size(), out), "截断的码流 -> false");
    check(!codec.last_error().empty(), "给了错误信息");
    std::printf("       截断的错误信息: %s\n", codec.last_error().c_str());

    // 2) 全 0
    std::vector<std::uint8_t> zeros(4096, 0);
    check(!codec.decode(zeros.data(), zeros.size(), out), "全 0 -> false");

    // 3) 随机字节
    std::vector<std::uint8_t> junk(4096);
    for (std::size_t i = 0; i < junk.size(); ++i) {
        junk[i] = static_cast<std::uint8_t>((i * 1103515245u + 12345u) >> 16);
    }
    check(!codec.decode(junk.data(), junk.size(), out), "随机字节 -> false");

    // 4) 空指针 / 长度为 0
    check(!codec.decode(nullptr, 0, out), "空指针 -> false");
    check(!codec.decode(good.data(), 0, out), "长度为 0 -> false");

    // 5) 前四个字节对、后面全坏（SOI 正确但结构坏）
    std::vector<std::uint8_t> bad_after_soi = {0xFF, 0xD8, 0xAB, 0xCD, 0xEF, 0x01};
    check(!codec.decode(bad_after_soi.data(), bad_after_soi.size(), out), "SOI 对但结构坏 -> false");

    // 6) **坏帧之后再解好帧必须还能成功** —— 这条最重要。libjpeg 的
    //    longjmp 之后如果状态没清干净（比如复用 cinfo），会出现"坏一帧之后
    //    永久解不出来"，那种 bug 在现场表现为"摄像头插拔一次就再也不出画"。
    check(codec.decode(good.data(), good.size(), out), "坏帧之后再解好帧仍然成功");
    check(out.width == 160 && out.height == 120, "好帧解出来的尺寸对");
}

// 带 stride padding 的源图。
//
// ⚠️ 这里**必须**直接用 ImageView，不能用 Image：
//   Image 的定义就是"紧凑排列，stride == width * channels"（image.h），
//   它的 view() 也是这么报的。所以 Image 根本表达不了"有 padding 的存储"。
//   第一版这个测试就是拿 Image 装了 2048 的 stride 再调 view()，
//   结果 ImageView 报的是 1920 —— 编码器老老实实按 1920 读，读出来当然错，
//   RMSE 78。**那不是编码器的 bug，是测试用错了类型**。
//   顺带反而证明了编码器确实认 stride（它没有自作主张按 width*3 算）。
//
//   真正会碰到 stride 的是 V4L2 mmap 出来的缓冲，那边本来就是以
//   ImageView 的形式在用（bytesperline）。所以这条路走 ImageView 是对的。
void test_stride_aware_encode() {
    std::printf("\n== 源图带 stride padding 时逐行走 ==\n");
    JpegCodec codec;
    const int w = 640, h = 8;
    const int padded_stride = 2048;   // 640*3 = 1920，故意多出 128 字节

    Image compact = make_test_image(w, h);          // 紧凑的一份，作为"真值"
    std::vector<std::uint8_t> padded(
        static_cast<std::size_t>(padded_stride) * h, 0xEE);   // 填 0xEE 而不是 0：
                                                              // 万一串进来，一眼能认出是 padding
    for (int y = 0; y < h; ++y) {
        std::memcpy(padded.data() + static_cast<std::size_t>(y) * padded_stride,
                    compact.pixels.data() + static_cast<std::size_t>(y) * w * 3,
                    static_cast<std::size_t>(w) * 3);
    }

    const ImageView src{padded.data(), w, h, padded_stride, PixelFormat::RGB};
    check(src.stride == padded_stride, "ImageView 报的是 padded stride");

    std::vector<std::uint8_t> jpg;
    check(codec.encode(src, jpg), "带 padding 的图能编码");

    Image dec;
    check(codec.decode(jpg.data(), jpg.size(), dec), "解得回来");
    check(dec.width == w && dec.height == h, "尺寸对");

    // 和**紧凑的那一份**比。如果编码时忽略了 stride、按 width*3 逐行取，
    // 第 2 行开始就会读到上一行的错位数据 + padding 的 0xEE，
    // 画面是斜的、右下角一片 0xEE —— RMSE 会直接炸到几十。
    double se = 0.0;
    for (std::size_t i = 0; i < dec.pixels.size(); ++i) {
        const double d = static_cast<double>(dec.pixels[i]) - static_cast<double>(compact.pixels[i]);
        se += d * d;
    }
    const double rmse = std::sqrt(se / static_cast<double>(dec.pixels.size()));
    std::printf("       带 padding 往返 RMSE = %.2f（和第 1 组同一张图，应同量级）\n", rmse);
    check(rmse < 15.0, "padding 没串进画面（逐行按 stride 取）");
}

// 一个真正的**单分量**（灰度）JPEG：16x16，444 字节，内嵌进测试，
// 不依赖任何外部文件 —— 板子上跑的时候也不会因为少一个测试图而跳过。
//
// 为什么非要一个真码流而不是"相信 JCS_RGB 会补成三通道"：
//   out_color_space 设为 JCS_RGB 之后输出分量数必然是 3，这是 libjpeg 的
//   接口约定，但约定和实现是两个东西。摄像头在某些分辨率/驱动下会回灰度
//   （MJPG 里带单分量是合法的），那时如果代码按 3 通道的假设去读，就会
//   按 1/3 的行距读错位 —— 画面是斜的，而且只在特定摄像头上出现。
//   内嵌一个 444 字节的码流，成本几乎为零，却把这条路径钉死了。
const std::uint8_t kGrayJpeg[] = {
    0xFF, 0xD8, 0xFF, 0xE0, 0x00, 0x10, 0x4A, 0x46, 0x49, 0x46, 0x00, 0x01,
    0x01, 0x00, 0x00, 0x01, 0x00, 0x01, 0x00, 0x00, 0xFF, 0xDB, 0x00, 0x43,
    0x00, 0x03, 0x02, 0x02, 0x03, 0x02, 0x02, 0x03, 0x03, 0x03, 0x03, 0x04,
    0x03, 0x03, 0x04, 0x05, 0x08, 0x05, 0x05, 0x04, 0x04, 0x05, 0x0A, 0x07,
    0x07, 0x06, 0x08, 0x0C, 0x0A, 0x0C, 0x0C, 0x0B, 0x0A, 0x0B, 0x0B, 0x0D,
    0x0E, 0x12, 0x10, 0x0D, 0x0E, 0x11, 0x0E, 0x0B, 0x0B, 0x10, 0x16, 0x10,
    0x11, 0x13, 0x14, 0x15, 0x15, 0x15, 0x0C, 0x0F, 0x17, 0x18, 0x16, 0x14,
    0x18, 0x12, 0x14, 0x15, 0x14, 0xFF, 0xC0, 0x00, 0x0B, 0x08, 0x00, 0x10,
    0x00, 0x10, 0x01, 0x01, 0x11, 0x00, 0xFF, 0xC4, 0x00, 0x1F, 0x00, 0x00,
    0x01, 0x05, 0x01, 0x01, 0x01, 0x01, 0x01, 0x01, 0x00, 0x00, 0x00, 0x00,
    0x00, 0x00, 0x00, 0x00, 0x01, 0x02, 0x03, 0x04, 0x05, 0x06, 0x07, 0x08,
    0x09, 0x0A, 0x0B, 0xFF, 0xC4, 0x00, 0xB5, 0x10, 0x00, 0x02, 0x01, 0x03,
    0x03, 0x02, 0x04, 0x03, 0x05, 0x05, 0x04, 0x04, 0x00, 0x00, 0x01, 0x7D,
    0x01, 0x02, 0x03, 0x00, 0x04, 0x11, 0x05, 0x12, 0x21, 0x31, 0x41, 0x06,
    0x13, 0x51, 0x61, 0x07, 0x22, 0x71, 0x14, 0x32, 0x81, 0x91, 0xA1, 0x08,
    0x23, 0x42, 0xB1, 0xC1, 0x15, 0x52, 0xD1, 0xF0, 0x24, 0x33, 0x62, 0x72,
    0x82, 0x09, 0x0A, 0x16, 0x17, 0x18, 0x19, 0x1A, 0x25, 0x26, 0x27, 0x28,
    0x29, 0x2A, 0x34, 0x35, 0x36, 0x37, 0x38, 0x39, 0x3A, 0x43, 0x44, 0x45,
    0x46, 0x47, 0x48, 0x49, 0x4A, 0x53, 0x54, 0x55, 0x56, 0x57, 0x58, 0x59,
    0x5A, 0x63, 0x64, 0x65, 0x66, 0x67, 0x68, 0x69, 0x6A, 0x73, 0x74, 0x75,
    0x76, 0x77, 0x78, 0x79, 0x7A, 0x83, 0x84, 0x85, 0x86, 0x87, 0x88, 0x89,
    0x8A, 0x92, 0x93, 0x94, 0x95, 0x96, 0x97, 0x98, 0x99, 0x9A, 0xA2, 0xA3,
    0xA4, 0xA5, 0xA6, 0xA7, 0xA8, 0xA9, 0xAA, 0xB2, 0xB3, 0xB4, 0xB5, 0xB6,
    0xB7, 0xB8, 0xB9, 0xBA, 0xC2, 0xC3, 0xC4, 0xC5, 0xC6, 0xC7, 0xC8, 0xC9,
    0xCA, 0xD2, 0xD3, 0xD4, 0xD5, 0xD6, 0xD7, 0xD8, 0xD9, 0xDA, 0xE1, 0xE2,
    0xE3, 0xE4, 0xE5, 0xE6, 0xE7, 0xE8, 0xE9, 0xEA, 0xF1, 0xF2, 0xF3, 0xF4,
    0xF5, 0xF6, 0xF7, 0xF8, 0xF9, 0xFA, 0xFF, 0xDA, 0x00, 0x08, 0x01, 0x01,
    0x00, 0x00, 0x3F, 0x00, 0xF9, 0x93, 0xF6, 0x6D, 0xF0, 0xDF, 0xFC, 0x7A,
    0xFC, 0x9E, 0x95, 0xFA, 0x57, 0xE0, 0x6D, 0x5B, 0xFE, 0x15, 0x7F, 0xC2,
    0xBF, 0x14, 0x78, 0xCF, 0xFB, 0x3F, 0xFB, 0x4F, 0xFE, 0x11, 0xDD, 0x16,
    0xEF, 0x57, 0xFB, 0x17, 0x9B, 0xE5, 0x7D, 0xA3, 0xEC, 0xF0, 0x3C, 0xBE,
    0x5E, 0xFD, 0xAD, 0xB7, 0x76, 0xCC, 0x6E, 0xDA, 0x71, 0x9C, 0xE0, 0xF4,
    0xAF, 0x8A, 0xBF, 0x66, 0xDF, 0x0D, 0xFF, 0x00, 0xC7, 0xAF, 0xC9, 0xE9,
    0x5F, 0x40, 0x7E, 0xDD, 0x3A, 0xB7, 0xFC, 0x22, 0x3F, 0xB1, 0xAD, 0xC6,
    0x95, 0xFD, 0x9F, 0xF6, 0xBF, 0xF8, 0x4A, 0x35, 0xAD, 0x3F, 0x48, 0xF3,
    0xBC, 0xDD, 0x9F, 0x66, 0xD8, 0xE6, 0xF7, 0xCC, 0xC6, 0xD3, 0xBF, 0x3F,
    0x63, 0xD9, 0xB7, 0x2B, 0xFE, 0xB3, 0x76, 0x7E, 0x5C, 0x1F, 0xFF, 0xD9,
};

void test_gray_jpeg() {
    std::printf("\n== 灰度（单分量）JPEG ==\n");
    JpegCodec codec;

    // 先确认它**真的**是单分量。如果这个断言挂了，说明内嵌的字节抄错了，
    // 后面那些检查就都没有意义了 —— 先把这个前提钉住。
    int pw = 0, ph = 0, pcomps = 0;
    check(codec.probe(kGrayJpeg, sizeof(kGrayJpeg), pw, ph, pcomps), "probe 成功（码流没抄错）");
    check(pw == 16 && ph == 16, "probe 报 16x16");
    check(pcomps == 1, "probe 报 **1** 个分量（确实是灰度）");

    Image dec;
    check(codec.decode(kGrayJpeg, sizeof(kGrayJpeg), dec), "灰度也能解");
    check(dec.width == 16 && dec.height == 16, "尺寸对");
    check(dec.pixels.size() == 16u * 16u * 3u,
          "输出缓冲是 16*16*3 —— 单分量被补成了三通道");

    // 灰度补成 RGB 之后三个通道应该基本相等。这是"按 3 通道读"这件事的
    // 直接证据：如果代码还按 1 通道的假设去排布，这里会看到三个通道不等。
    int max_spread = 0;
    for (std::size_t i = 0; i + 2 < dec.pixels.size(); i += 3) {
        const int r = dec.pixels[i], g = dec.pixels[i + 1], b = dec.pixels[i + 2];
        const int hi = std::max(r, std::max(g, b));
        const int lo = std::min(r, std::min(g, b));
        max_spread = std::max(max_spread, hi - lo);
    }
    std::printf("       三通道最大差 = %d\n", max_spread);
    check(max_spread <= 2, "R/G/B 基本相等（灰度被正确展开成三通道）");
}

}  // namespace

int main() {
    std::printf("JpegCodec 单元测试\n");
    test_roundtrip();
    test_probe();
    test_corrupt_is_not_fatal();
    test_stride_aware_encode();
    test_gray_jpeg();

    std::printf("\n========== %d/%d 通过 ==========\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
