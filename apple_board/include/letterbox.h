#pragma once

#include <array>
#include <cstdint>
#include <vector>

#include "apple_types.h"
#include "image.h"

namespace apple {

inline constexpr int kLetterboxPadValue = 114;  // ultralytics 的灰边

// letterbox 结果：紧凑的 HWC uint8。
struct LetterboxedImage {
    std::vector<uint8_t> pixels;  // input_size * input_size * 3
    LetterboxMeta meta;
};

// 只算几何，不做像素。这是**唯一真源**：ONNX 端和 RKNN 端必须用同一份，
// 否则两端框坐标对不上，就分不清差异是前后处理来的还是推理来的。
//
// 必须和 rknn_convert/scripts/yolo_post.py 的 letterbox() 一致：
//   ratio  = min(new/h, new/w)             —— 不做放大限制（scaleup=True 的语义）
//   nh, nw = round(h*ratio), round(w*ratio) —— Python round 是五成双，故用 nearbyint
//   pad_y, pad_x = (new-nh)//2, (new-nw)//2
LetterboxMeta letterbox_geometry(int src_w, int src_h, int input_size);

// 完整 letterbox：双线性缩放 + 居中灰边填充。
//
// 通道顺序：**输入是什么就输出什么**，除非 output_format 和输入不同才做交换。
// 基准链路是 read_rgb() 出 RGB -> letterbox -> 直接喂 RKNN，所以默认 output RGB。
// （注意 cv2.imread 出的是 BGR，基准里先 cvtColor 过一遍 —— 别在这上面栽跟头。）
//
// ⚠️ 与 cv2.resize(INTER_LINEAR) 的关系：**几何逐位相同**（ratio / 舍入 / 居中
//    padding / pad 114），但**像素值不保证逐位相同** —— OpenCV 内部走定点
//    （hResize/vResize，11 位系数、分两次移位），这里用 float 权重，理论精度更高。
//    差异是 LSB 级别，不会移动框。`--dump-letterbox` 可以把本函数输出写出来和
//    cv2 的结果直接 diff，用实测数字说话，不靠断言。
LetterboxedImage letterbox(const ImageView& src, int input_size,
                           int pad_value = kLetterboxPadValue,
                           PixelFormat output_format = PixelFormat::RGB);

// ONNX 专用：HWC uint8 -> NCHW float32，并 /255。
//
// ⚠️⚠️ RKNN 端**绝对不要**调这个。模型是用 mean=[0,0,0] / std=[255,255,255]
//     转的，RKNN 会在推理时替你做 (x-0)/255。再除一遍就是归一化两次，
//     精度全崩 —— 这是这个项目头号翻车原因，见 rknn_convert/README.md §6。
void to_nchw_float(const LetterboxedImage& lb, std::vector<float>& out);

// 反 letterbox：640 空间的 xyxy 还原到原图空间：(x - pad) / scale。
// 默认**不夹**范围 —— 对齐 yolo_post.py 的 scale_boxes。
// 需要夹的话由 PostConfig::clip_to_image 控制（ultralytics clip_boxes 会夹）。
void unletterbox(std::array<float, 4>& box, const LetterboxMeta& meta);

}  // namespace apple
