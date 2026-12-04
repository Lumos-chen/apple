#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "apple_types.h"
#include "image.h"

namespace apple {

// 画框 + 写字，**不依赖 OpenCV**。
//
// 为什么不用 OpenCV 画：这个工程刻意避开 OpenCV（见 README 的依赖表），
// 一旦为了画个矩形把 4 MB 的 libopencv_imgproc 拖进 sysroot，
// 交叉编译这条路的成本就从"14 个文件"变成"整套 opencv-dev + 传递依赖"。
// 画个矩形和 5x7 点阵字不值得付这个代价 —— 加起来一百来行。

// 每个类别一个颜色，方便一眼区分。值是 RGB（写进图里时会按图的 PixelFormat 换序）。
inline constexpr std::uint8_t kClassColors[4][3] = {
    {0, 220, 0},     // healthy     绿
    {255, 160, 0},   // wound_bite  橙
    {230, 30, 30},   // rotten      红
    {60, 120, 255},  // burn_other  蓝
};

struct OverlayStyle {
    int thickness = 2;       // 框线宽（像素）
    int font_scale = 1;      // 字号倍数，1 = 5x7 原始大小
    bool draw_labels = true;
    bool draw_filled_tag = true;  // 文字后面垫一块实色底，不然浅色背景上看不清

    // 整个叠加层开不开。**默认开**（板子自己推 RTSP 的时候，画面上有框才看得懂）。
    // 但 Qt 监控端那条路上必须关掉：框是 Qt 端画的，板端再烧一遍就是两层框，
    // 而且烧进去的框**和像素焊死在同一帧**、Qt 端画的框受视频链路延迟影响会偏，
    // 两层框不重合，看起来像"检测抖"。见 src/apple_pipeline.cpp 的 --no-overlay。
    bool enabled = true;
};

// 把框和标签画到 img 上（原地修改）。img 的 PixelFormat 决定通道顺序。
void draw_detections(Image& img, const std::vector<Detection>& dets,
                     const OverlayStyle& style = OverlayStyle{});

// 画一个左上角固定的状态行（FPS、丢帧数之类），给 RTSP 画面用。
void draw_status(Image& img, const std::vector<std::string>& lines, const OverlayStyle& style);

// 下面三个是底层件，暴露出来是因为测试和别处要用。
void draw_rect(Image& img, int x1, int y1, int x2, int y2, std::uint8_t r, std::uint8_t g,
               std::uint8_t b, int thickness);
void draw_text(Image& img, int x, int y, const std::string& text, std::uint8_t r,
               std::uint8_t g, std::uint8_t b, int scale);

// 单行文字要占多大（宽, 高），单位像素。调用方要在画底衬之前先问一下。
int text_width(const std::string& text, int scale);
int text_height(int scale);

}  // namespace apple
