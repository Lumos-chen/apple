// YUYV -> RGB 的对拍测试。**不需要摄像头**，PC 和板子上都能跑。
//
// 为什么值得单独测：这段代码在默认配置（MJPG）下根本不会被执行。
// 也就是说它是"平时不跑、一跑就错"的典型 —— 哪天换了摄像头、
// 或者分辨率降到 YUYV 更划算的时候才会走到，那时才发现颜色不对就晚了。
//
// 判据不是"我觉得对"，而是和 OpenCV 的 COLOR_YUV2RGB_YUYV 逐像素比。
// 数据由 tests/gen_yuyv_ref.py 生成（那边要 cv2，这边不要）。
//
// 编：g++ -std=c++17 -O2 -Iinclude tests/test_yuyv.cpp src/camera_v4l2.cpp -ljpeg -o test_yuyv
// 跑：./test_yuyv [数据目录，默认 tests/data/yuyv]
//
// ⚠️ 链接了 camera_v4l2.cpp，所以需要 linux/videodev2.h（PC 上本来就有）。
//    不需要真的摄像头 —— 这个测试只调 yuyv_to_rgb 这个纯函数。

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fstream>
#include <string>
#include <vector>

#include "camera.h"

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

bool read_file(const std::string& path, std::vector<std::uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    f.seekg(0, std::ios::beg);
    if (n <= 0) return false;
    out.resize(static_cast<std::size_t>(n));
    f.read(reinterpret_cast<char*>(out.data()), n);
    return static_cast<std::size_t>(f.gcount()) == out.size();
}

double rmse(const std::vector<std::uint8_t>& a, const std::uint8_t* b, std::size_t n) {
    double se = 0.0;
    for (std::size_t i = 0; i < n; ++i) {
        const double d = static_cast<double>(a[i]) - static_cast<double>(b[i]);
        se += d * d;
    }
    return std::sqrt(se / static_cast<double>(n));
}

int max_abs_diff(const std::vector<std::uint8_t>& a, const std::uint8_t* b, std::size_t n) {
    int m = 0;
    for (std::size_t i = 0; i < n; ++i) {
        const int d = std::abs(static_cast<int>(a[i]) - static_cast<int>(b[i]));
        if (d > m) m = d;
    }
    return m;
}

}  // namespace

int main(int argc, char** argv) {
    const std::string dir = argc > 1 ? argv[1] : "tests/data/yuyv";
    std::printf("YUYV -> RGB 对拍（数据目录 %s）\n", dir.c_str());

    std::vector<std::uint8_t> in, ref;
    if (!read_file(dir + "/in.raw", in) || !read_file(dir + "/ref.raw", ref)) {
        std::printf("\n[跳过] 找不到 %s/in.raw 或 ref.raw\n"
                    "       先在 WSL 的 apple 环境里跑：\n"
                    "       /home/lumos/miniconda3/envs/apple/bin/python tests/gen_yuyv_ref.py\n",
                    dir.c_str());
        return 2;
    }

    // 尺寸和 stride 从 meta.txt 读（不和生成脚本各写一份常量）。
    int w = 0, h = 0, stride = 0;
    {
        std::ifstream mf(dir + "/meta.txt");
        if (!mf) {
            std::printf("[FAIL] 读不到 meta.txt\n");
            return 1;
        }
        std::string line;
        bool got = false;
        while (std::getline(mf, line)) {
            if (line.empty() || line[0] == '#') continue;
            if (std::sscanf(line.c_str(), "%d\t%d\t%d", &w, &h, &stride) == 3) {
                got = true;
                break;
            }
        }
        if (!got) {
            std::printf("[FAIL] meta.txt 里没有数据行\n");
            return 1;
        }
    }
    std::printf("       数据 %dx%d，stride %d（宽度 *2 = %d，故意带 padding）\n", w, h, stride,
                w * 2);

    check(in.size() >= static_cast<std::size_t>(stride) * h, "in.raw 够大（含 padding）");
    check(ref.size() == static_cast<std::size_t>(w) * h * 3U, "ref.raw 大小 = w*h*3");

    const std::size_t out_bytes = static_cast<std::size_t>(w) * h * 3U;

    // ---- 正式比对 ----
    std::printf("\n== 按正确的 stride 转换，和 cv2 比 ==\n");
    std::vector<std::uint8_t> got(out_bytes, 0);
    yuyv_to_rgb(in.data(), w, h, static_cast<std::size_t>(stride), got.data());

    const double e = rmse(got, ref.data(), out_bytes);
    const int mad = max_abs_diff(got, ref.data(), out_bytes);
    std::printf("       对 cv2 的 RMSE = %.4f，最大单点差 = %d\n", e, mad);

    // 判据卡得很紧（max<=1）是**有意的**，不是碰巧。
    // 之前这里只能放 "RMSE < 4"，因为实现和 OpenCV 在暗部差了最多 19：
    // 原因是 Y<16 时 (Y-16) 算成了负数，而 OpenCV 会把 Y 裁到 16。
    // 改成 max(Y,16) 之后最大单点差降到 1（纯舍入），于是可以卡紧 ——
    // 卡紧的价值是：将来任何系数改动、U/V 顺序改动都会立刻炸出来，
    // 而不是"还没超过 4，先这样吧"。定位过程见 camera_v4l2.cpp 里的注释。
    check(mad <= 1, "最大单点差 <= 1（和 OpenCV 只差最后一位舍入）");
    check(e < 0.5, "RMSE < 0.5");

    // ---- 反例一：U/V 读反 ----
    // 手工做一遍"把 U 和 V 对调"的转换，量它的误差。如果这个数和上面
    // 那个数是一个量级，说明**这个测试根本区分不出 U/V 顺序**，
    // 那上面的"通过"就没有意义了 —— 所以必须把对照组的数字打出来。
    std::printf("\n== 反例：把 U/V 读反会差多少（用来确认这个测试有区分力）==\n");
    std::vector<std::uint8_t> swapped_in = in;
    for (int y = 0; y < h; ++y) {
        std::uint8_t* row = swapped_in.data() + static_cast<std::size_t>(y) * stride;
        for (int x = 0; x + 3 < w * 2; x += 4) {
            std::swap(row[x + 1], row[x + 3]);   // U <-> V
        }
    }
    std::vector<std::uint8_t> swapped_out(out_bytes, 0);
    yuyv_to_rgb(swapped_in.data(), w, h, static_cast<std::size_t>(stride), swapped_out.data());
    const double e_swap = rmse(swapped_out, ref.data(), out_bytes);
    std::printf("       U/V 互换后对 cv2 的 RMSE = %.1f\n", e_swap);
    check(e_swap > 50.0, "U/V 互换会明显变差（说明这个测试能发现 U/V 反了）");
    check(e * 10.0 < e_swap, "正确实现的误差比 U/V 互换小一个数量级以上");

    // ---- 反例二：stride 用 width*2 ----
    // 这就是参考实现踩的坑（它不处理 bytesperline）。数据是带 padding 的，
    // 所以按 128 逐行取从第 2 行起就整体错位。
    std::printf("\n== 反例：stride 当成 width*2（参考实现的坑）==\n");
    std::vector<std::uint8_t> wrong_stride(out_bytes, 0);
    yuyv_to_rgb(in.data(), w, h, static_cast<std::size_t>(w * 2), wrong_stride.data());
    const double e_ws = rmse(wrong_stride, ref.data(), out_bytes);
    std::printf("       stride 用 %d 时对 cv2 的 RMSE = %.1f\n", w * 2, e_ws);
    check(e_ws > 20.0, "stride 算错会明显变差（说明这个测试能发现 stride 没处理）");
    check(e < e_ws, "正确按 stride 取行比按 width*2 取行好");

    std::printf("\n========== %d/%d 通过 ==========\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
