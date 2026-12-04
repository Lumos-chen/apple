#include "overlay.h"

#include <algorithm>
#include <cctype>

namespace apple {
namespace {

// 5x7 点阵字库。每个字符 5 个字节，一字节一列，**bit0 是最上面那一行**
// （和常见的 font5x7 表一致，抄的时候别把位序弄反，反了字会上下颠倒）。
//
// 只做大写字母/数字/少量符号：标签本来就是机器生成的（"ROTTEN 0.97"），
// 不需要小写。宁可少 26 个字形，也不要为了好看把表撑成两倍还容易抄错。
struct Glyph {
    char c;
    std::uint8_t col[5];
};

constexpr Glyph kFont[] = {
    {' ', {0x00, 0x00, 0x00, 0x00, 0x00}},
    {'-', {0x08, 0x08, 0x08, 0x08, 0x08}},
    {'.', {0x00, 0x60, 0x60, 0x00, 0x00}},
    {':', {0x00, 0x36, 0x36, 0x00, 0x00}},
    {'/', {0x20, 0x10, 0x08, 0x04, 0x02}},
    {'#', {0x14, 0x7F, 0x14, 0x7F, 0x14}},
    {'%', {0x23, 0x13, 0x08, 0x64, 0x62}},
    {'(', {0x00, 0x1C, 0x22, 0x41, 0x00}},
    {')', {0x00, 0x41, 0x22, 0x1C, 0x00}},
    {'0', {0x3E, 0x51, 0x49, 0x45, 0x3E}},
    {'1', {0x00, 0x42, 0x7F, 0x40, 0x00}},
    {'2', {0x42, 0x61, 0x51, 0x49, 0x46}},
    {'3', {0x21, 0x41, 0x45, 0x4B, 0x31}},
    {'4', {0x18, 0x14, 0x12, 0x7F, 0x10}},
    {'5', {0x27, 0x45, 0x45, 0x45, 0x39}},
    {'6', {0x3C, 0x4A, 0x49, 0x49, 0x30}},
    {'7', {0x01, 0x71, 0x09, 0x05, 0x03}},
    {'8', {0x36, 0x49, 0x49, 0x49, 0x36}},
    {'9', {0x06, 0x49, 0x49, 0x29, 0x1E}},
    {'A', {0x7E, 0x11, 0x11, 0x11, 0x7E}},
    {'B', {0x7F, 0x49, 0x49, 0x49, 0x36}},
    {'C', {0x3E, 0x41, 0x41, 0x41, 0x22}},
    {'D', {0x7F, 0x41, 0x41, 0x22, 0x1C}},
    {'E', {0x7F, 0x49, 0x49, 0x49, 0x41}},
    {'F', {0x7F, 0x09, 0x09, 0x01, 0x01}},
    {'G', {0x3E, 0x41, 0x41, 0x51, 0x32}},
    {'H', {0x7F, 0x08, 0x08, 0x08, 0x7F}},
    {'I', {0x00, 0x41, 0x7F, 0x41, 0x00}},
    {'J', {0x20, 0x40, 0x41, 0x3F, 0x01}},
    {'K', {0x7F, 0x08, 0x14, 0x22, 0x41}},
    {'L', {0x7F, 0x40, 0x40, 0x40, 0x40}},
    {'M', {0x7F, 0x02, 0x04, 0x02, 0x7F}},
    {'N', {0x7F, 0x04, 0x08, 0x10, 0x7F}},
    {'O', {0x3E, 0x41, 0x41, 0x41, 0x3E}},
    {'P', {0x7F, 0x09, 0x09, 0x09, 0x06}},
    {'Q', {0x3E, 0x41, 0x51, 0x21, 0x5E}},
    {'R', {0x7F, 0x09, 0x19, 0x29, 0x46}},
    {'S', {0x46, 0x49, 0x49, 0x49, 0x31}},
    {'T', {0x01, 0x01, 0x7F, 0x01, 0x01}},
    {'U', {0x3F, 0x40, 0x40, 0x40, 0x3F}},
    {'V', {0x1F, 0x20, 0x40, 0x20, 0x1F}},
    {'W', {0x7F, 0x20, 0x18, 0x20, 0x7F}},
    {'X', {0x63, 0x14, 0x08, 0x14, 0x63}},
    {'Y', {0x03, 0x04, 0x78, 0x04, 0x03}},
    {'Z', {0x61, 0x51, 0x49, 0x45, 0x43}},
};

constexpr int kGlyphW = 5;
constexpr int kGlyphH = 7;
constexpr int kGlyphGap = 1;

const std::uint8_t* find_glyph(char c) {
    const char up = static_cast<char>(std::toupper(static_cast<unsigned char>(c)));
    for (const Glyph& g : kFont) {
        if (g.c == up) return g.col;
    }
    return kFont[0].col;  // 找不到就画空白，不画问号 —— 画面上的噪声比空白更难忍
}

// 按图的通道顺序写一个像素。越界静默丢弃：框可能部分在画面外，裁剪是正常情况。
inline void put(Image& img, int x, int y, std::uint8_t r, std::uint8_t g, std::uint8_t b) {
    if (x < 0 || y < 0 || x >= img.width || y >= img.height) return;
    std::uint8_t* p = img.row(y) + static_cast<std::ptrdiff_t>(x) * img.channels();
    switch (img.format) {
        case PixelFormat::BGR:
            p[0] = b; p[1] = g; p[2] = r;
            break;
        case PixelFormat::RGB:
            p[0] = r; p[1] = g; p[2] = b;
            break;
        case PixelFormat::GRAY: {
            // BT.601 亮度，整数权重。灰度图只是兜底，不为它做浮点。
            const int v = (77 * r + 150 * g + 29 * b) >> 8;
            p[0] = static_cast<std::uint8_t>(v);
            break;
        }
    }
}

inline void fill_rect(Image& img, int x1, int y1, int x2, int y2, std::uint8_t r,
                      std::uint8_t g, std::uint8_t b) {
    for (int y = y1; y <= y2; ++y) {
        for (int x = x1; x <= x2; ++x) {
            put(img, x, y, r, g, b);
        }
    }
}

}  // namespace

int text_width(const std::string& text, int scale) {
    if (text.empty()) return 0;
    return (static_cast<int>(text.size()) * (kGlyphW + kGlyphGap) - kGlyphGap) * scale;
}

int text_height(int scale) { return kGlyphH * scale; }

void draw_rect(Image& img, int x1, int y1, int x2, int y2, std::uint8_t r, std::uint8_t g,
               std::uint8_t b, int thickness) {
    // 统一成 x1<=x2 / y1<=y2。检测框理论上不会倒，但逆 letterbox 之后
    // 出现负宽度的退化框不是不可能，让它别画出鬼影。
    if (x1 > x2) std::swap(x1, x2);
    if (y1 > y2) std::swap(y1, y2);
    const int t = std::max(1, thickness);
    for (int i = 0; i < t; ++i) {
        for (int x = x1; x <= x2; ++x) {
            put(img, x, y1 + i, r, g, b);
            put(img, x, y2 - i, r, g, b);
        }
        for (int y = y1; y <= y2; ++y) {
            put(img, x1 + i, y, r, g, b);
            put(img, x2 - i, y, r, g, b);
        }
    }
}

void draw_text(Image& img, int x, int y, const std::string& text, std::uint8_t r,
               std::uint8_t g, std::uint8_t b, int scale) {
    const int s = std::max(1, scale);
    int cx = x;
    for (const char ch : text) {
        const std::uint8_t* col = find_glyph(ch);
        for (int i = 0; i < kGlyphW; ++i) {
            // bit0 = 最上面一行
            for (int j = 0; j < kGlyphH; ++j) {
                if ((col[i] >> j) & 1U) {
                    if (s == 1) {
                        put(img, cx + i, y + j, r, g, b);
                    } else {
                        fill_rect(img, cx + i * s, y + j * s, cx + i * s + s - 1,
                                  y + j * s + s - 1, r, g, b);
                    }
                }
            }
        }
        cx += (kGlyphW + kGlyphGap) * s;
    }
}

void draw_detections(Image& img, const std::vector<Detection>& dets, const OverlayStyle& style) {
    // 关掉时直接返回，调用方**不用**在每次循环里判断 —— 判断只在这一处，
    // 而且"要不要画"本来就是 style 的一部分（见 overlay.h 的 --no-overlay 说明）。
    if (!style.enabled) return;

    const int s = std::max(1, style.font_scale);
    const int th = std::max(1, style.thickness);

    for (const Detection& d : dets) {
        std::uint8_t r = 255, g = 255, b = 255;
        if (d.class_id >= 0 && d.class_id < 4) {
            r = kClassColors[d.class_id][0];
            g = kClassColors[d.class_id][1];
            b = kClassColors[d.class_id][2];
        }
        const int x1 = static_cast<int>(d.box_xyxy[0]);
        const int y1 = static_cast<int>(d.box_xyxy[1]);
        const int x2 = static_cast<int>(d.box_xyxy[2]);
        const int y2 = static_cast<int>(d.box_xyxy[3]);
        draw_rect(img, x1, y1, x2, y2, r, g, b, th);

        if (!style.draw_labels) continue;

        // 标签内容是机器生成的，就地拼一个 —— 不引入 std::format / printf，
        // 免得为了百分比符号和宽度格式在两端编译器上纠结。
        std::string label = d.class_name;
        if (label.empty() && d.class_id >= 0 && d.class_id < 4) {
            label = kClassNames[d.class_id];
        }
        label += ' ';
        const int pct = static_cast<int>(d.confidence * 100.0F + 0.5F);
        if (pct >= 100) {
            label += "100";
        } else {
            label += static_cast<char>('0' + (pct / 10) % 10);
            label += static_cast<char>('0' + pct % 10);
        }
        label += '%';

        const int tw = text_width(label, s);
        const int thgt = text_height(s);
        // 标签画在框上方；顶到画面上沿就翻到框里面，不然会被裁掉
        int ty = y1 - thgt - 2 * s;
        if (ty < 0) {
            ty = y1 + 1;
        }
        int tx = x1;
        if (tx + tw + 2 * s > img.width) {
            tx = std::max(0, img.width - tw - 2 * s);
        }

        if (style.draw_filled_tag) {
            fill_rect(img, tx - s, ty - s, tx + tw + s - 1, ty + thgt + s - 1, r, g, b);
            // 实底上写黑字对比最强。深色底（比如蓝 60,120,255）上黑字也够看。
            draw_text(img, tx, ty, label, 0, 0, 0, s);
        } else {
            draw_text(img, tx, ty, label, r, g, b, s);
        }
    }
}

void draw_status(Image& img, const std::vector<std::string>& lines, const OverlayStyle& style) {
    const int s = std::max(1, style.font_scale);
    const int lh = text_height(s) + 3 * s;
    int y = 2 * s;
    for (const std::string& line : lines) {
        if (line.empty()) continue;
        const int tw = text_width(line, s);
        if (style.draw_filled_tag) {
            fill_rect(img, 2 * s, y - s, 2 * s + tw + s, y + text_height(s) + s - 1, 0, 0, 0);
            draw_text(img, 3 * s, y, line, 255, 255, 255, s);
        } else {
            draw_text(img, 2 * s, y, line, 255, 255, 255, s);
        }
        y += lh;
    }
}

}  // namespace apple
