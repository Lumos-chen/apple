#pragma once

#include <array>
#include <cstddef>
#include <vector>

#include "apple_types.h"

namespace apple {

// 后处理配置。
//
// 默认值 = rknn_convert/scripts/yolo_post.py 的语义，因为 rknn_convert/reports/
// baselines/baselines.json 就是用它跑出来的 —— 对拍的硬门槛是「和它对上」。
// 下面三个 bool/int 就是新实现和旧 cpp/apple_postprocess.cpp 已知的不一致点，
// 全部提成显式开关，免得再靠"我记得是……"来对数字。
struct PostConfig {
    int num_classes = 4;

    float conf_threshold = 0.25F;
    float iou_threshold = 0.45F;

    // 置信度比较是否含等号。
    //   yolo_post.py:  keep = scores >= conf   -> true
    //   旧 C++:        if (conf <= thresh) continue  -> 等价于 >  -> false
    bool conf_inclusive = true;

    // 0 = 不限制。
    //   yolo_post.py 不做截断；ultralytics utils/nms.py 用 max_nms=30000 / max_det=300
    int max_nms_candidates = 0;
    int max_detections = 0;

    // 是否把框夹到原图范围内。
    //   yolo_post.py 的 scale_boxes 不夹；ultralytics utils/ops.py 的 clip_boxes 夹
    //   （闭区间 [0, w] / [0, h]，注意不是 w-1）
    bool clip_to_image = false;
};

// output 指向 (1, 4+num_classes, candidates) 的连续 float32 缓冲。
// 行布局是 **channel-major**：第 r 行第 i 个元素在 output[r*candidates + i]。
//     前 4 行            = cx, cy, w, h —— 已是解码后的框（DFL + dist2bbox 都在
//                          ONNX 图里做完了），单位是 640 输入空间的像素
//     后 num_classes 行  = 类别分数 —— 没有单独 objectness，导出时已乘进去
// 8400 = 80*80 + 40*40 + 20*20。
//
// 返回的框已经反 letterbox 回原图坐标，顺序与 yolo_post.py 一致（按候选原始下标升序）。
std::vector<Detection> postprocess(const float* output, std::size_t channels,
                                   std::size_t candidates, const LetterboxMeta& meta,
                                   const PostConfig& config);

// 暴露出来给单元测试用。分母加 1e-9，和 yolo_post.py 的 pair_iou 一致。
float box_iou(const std::array<float, 4>& a, const std::array<float, 4>& b);

// ---------------------------------------------------------------------------
// 切掉 DFL 尾巴的模型：[1, 68, 8400] 而不是 [1, 8, 8400]
//
// 动机、切点依据、为什么不用重新训练，全在 ../rknn_convert/dfl-tail-cut.md。
// 一句话：YOLOv8 的 DFL 尾巴里有个 `16×8400 = 134400` 的 Transpose，
// 超过 RK3588 NPU 的上限（8192），会把 8 个节点一起拖到 CPU。
// 把这段切出图、在 CPU 侧做，那个 Transpose 就没了。
//
// 输入布局（channel-major，和 postprocess() 的约定一样）：
//   第 (e*16 + b) 行 = 第 e 条边的第 b 个 DFL bin 的 logit   , e ∈ {l,t,r,b}, b ∈ [0,16)
//   第 64..64+nc-1 行 = 类别 logit（**sigmoid 之前**）
// 输出布局：和 postprocess() 的期望完全一致 —— [1, 4+nc, 8400]，框已解码成像素。
// ---------------------------------------------------------------------------

inline constexpr int kRegMax = 16;  // DFL 的 bin 数，写死在图里（见 dfl-tail-cut.md §一）

// channels == 4*kRegMax + num_classes（默认 68）就是切尾输出。
bool is_headcut_output(std::size_t channels, int num_classes = 4);

// DFL + anchors + dist2bbox + sigmoid，把切尾输出解码成 postprocess() 能吃的样子。
//
// 输出宽度只支持 8400（= 80²+40²+20²，即 640 输入）。别的分辨率会直接抛异常，
// 不会静默算错：那三组 anchors 是导出时烘进 ONNX 的常量，换了 imgsz 必须回去
// 从图里重新读（`scripts/make_headcut.py` 的 read_decode_constants）。
std::vector<float> dfl_decode(const float* output, std::size_t channels,
                              std::size_t candidates, int num_classes = 4);

// 自动识别通道数：68 通道先 dfl_decode 再 postprocess，8 通道直接 postprocess。
// 调用方不用关心模型切没切过尾巴。
std::vector<Detection> postprocess_auto(const float* output, std::size_t channels,
                                        std::size_t candidates, const LetterboxMeta& meta,
                                        const PostConfig& config);

}  // namespace apple
