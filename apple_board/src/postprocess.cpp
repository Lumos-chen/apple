#include "postprocess.h"

#include <algorithm>
#include <cmath>
#include <stdexcept>
#include <string>

#include "letterbox.h"

namespace apple {
namespace {

struct Candidate {
    int class_id = -1;
    float confidence = 0.0F;
    std::size_t index = 0;  // 在 8400 里的原始下标，最后按它排序以对齐 yolo_post.py
    std::array<float, 4> box{};
};

}  // namespace

float box_iou(const std::array<float, 4>& a, const std::array<float, 4>& b) {
    const float lt_x = std::max(a[0], b[0]);
    const float lt_y = std::max(a[1], b[1]);
    const float rb_x = std::min(a[2], b[2]);
    const float rb_y = std::min(a[3], b[3]);
    const float w = std::max(0.0F, rb_x - lt_x);
    const float h = std::max(0.0F, rb_y - lt_y);
    const float inter = w * h;
    const float area_a = (a[2] - a[0]) * (a[3] - a[1]);
    const float area_b = (b[2] - b[0]) * (b[3] - b[1]);
    return inter / (area_a + area_b - inter + 1e-9F);
}

std::vector<Detection> postprocess(const float* output, std::size_t channels,
                                   std::size_t candidates, const LetterboxMeta& meta,
                                   const PostConfig& config) {
    if (output == nullptr) {
        throw std::invalid_argument("postprocess: output 为空");
    }
    if (candidates == 0) {
        throw std::invalid_argument("postprocess: candidates 为 0");
    }
    const std::size_t expected = 4U + static_cast<std::size_t>(config.num_classes);
    if (channels != expected) {
        // 常见原因：拿老版 ultralytics 导出的 [1, 4+nc] xyxy 输出喂进来了。
        throw std::invalid_argument("postprocess: 通道数不是 4+num_classes，实际 " +
                                    std::to_string(channels));
    }

    const float* cx_row = output;
    const float* cy_row = output + candidates;
    const float* w_row = output + 2U * candidates;
    const float* h_row = output + 3U * candidates;
    const float* score_base = output + 4U * candidates;

    std::vector<Candidate> cands;
    cands.reserve(256);

    for (std::size_t i = 0; i < candidates; ++i) {
        // 用严格 > 逐类比较 —— 并列时保留小的类号，和 np.argmax 一致。
        int best_cls = 0;
        float best = score_base[i];
        for (int c = 1; c < config.num_classes; ++c) {
            const float s = score_base[static_cast<std::size_t>(c) * candidates + i];
            if (s > best) {
                best = s;
                best_cls = c;
            }
        }

        const bool keep = config.conf_inclusive
                              ? (best >= config.conf_threshold)
                              : (best > config.conf_threshold);
        if (!keep) {
            continue;
        }

        const float cx = cx_row[i];
        const float cy = cy_row[i];
        const float half_w = w_row[i] * 0.5F;
        const float half_h = h_row[i] * 0.5F;

        Candidate cand;
        cand.class_id = best_cls;
        cand.confidence = best;
        cand.index = i;
        cand.box = {cx - half_w, cy - half_h, cx + half_w, cy + half_h};
        cands.push_back(cand);
    }

    if (cands.empty()) {
        return {};
    }

    // 预备截断（ultralytics 的 max_nms）。默认 0 = 关，yolo_post.py 不做这步。
    if (config.max_nms_candidates > 0 &&
        cands.size() > static_cast<std::size_t>(config.max_nms_candidates)) {
        std::stable_sort(cands.begin(), cands.end(),
                         [](const Candidate& a, const Candidate& b) {
                             return a.confidence > b.confidence;
                         });
        cands.resize(static_cast<std::size_t>(config.max_nms_candidates));
    }

    // 分类别 NMS（agnostic=False）。
    // 按类号升序遍历（对齐 np.unique 的输出顺序），类内按分数降序贪心。
    std::vector<int> classes;
    classes.reserve(cands.size());
    for (const Candidate& c : cands) {
        classes.push_back(c.class_id);
    }
    std::sort(classes.begin(), classes.end());
    classes.erase(std::unique(classes.begin(), classes.end()), classes.end());

    std::vector<std::size_t> kept;
    kept.reserve(cands.size());

    for (int cls : classes) {
        std::vector<std::size_t> order;
        for (std::size_t k = 0; k < cands.size(); ++k) {
            if (cands[k].class_id == cls) {
                order.push_back(k);
            }
        }
        // stable_sort 而不是 np.argsort 的默认快排：分数完全相等时结果才确定。
        // 神经网络输出出现完全相等几乎不可能，但确定性不该靠运气。
        std::stable_sort(order.begin(), order.end(),
                         [&](std::size_t a, std::size_t b) {
                             return cands[a].confidence > cands[b].confidence;
                         });

        while (!order.empty()) {
            const std::size_t head = order.front();
            kept.push_back(head);
            if (order.size() == 1) {
                break;
            }
            std::vector<std::size_t> rest;
            rest.reserve(order.size() - 1);
            for (std::size_t k = 1; k < order.size(); ++k) {
                // 保留条件用 <=，和 yolo_post.py 的 `order = rest[iou <= iou_thres]` 一致
                if (box_iou(cands[head].box, cands[order[k]].box) <= config.iou_threshold) {
                    rest.push_back(order[k]);
                }
            }
            order.swap(rest);
        }
    }

    // 全局 top-N（ultralytics 的 max_det）。默认 0 = 关。
    if (config.max_detections > 0 &&
        kept.size() > static_cast<std::size_t>(config.max_detections)) {
        std::stable_sort(kept.begin(), kept.end(), [&](std::size_t a, std::size_t b) {
            return cands[a].confidence > cands[b].confidence;
        });
        kept.resize(static_cast<std::size_t>(config.max_detections));
    }

    // 按候选原始下标升序 —— yolo_post.py 最后是 `sorted(keep)`，
    // 所以输出顺序是「框在 8400 里出现的先后」，不是按分数排的。
    std::sort(kept.begin(), kept.end(),
              [&](std::size_t a, std::size_t b) { return cands[a].index < cands[b].index; });

    std::vector<Detection> dets;
    dets.reserve(kept.size());
    for (std::size_t k : kept) {
        const Candidate& c = cands[k];
        Detection d;
        d.class_id = c.class_id;
        d.confidence = c.confidence;
        d.box_xyxy = c.box;
        unletterbox(d.box_xyxy, meta);

        if (config.clip_to_image) {
            // ultralytics clip_boxes：闭区间 [0, w] / [0, h]
            const float max_x = static_cast<float>(meta.original_width);
            const float max_y = static_cast<float>(meta.original_height);
            d.box_xyxy[0] = std::min(std::max(d.box_xyxy[0], 0.0F), max_x);
            d.box_xyxy[1] = std::min(std::max(d.box_xyxy[1], 0.0F), max_y);
            d.box_xyxy[2] = std::min(std::max(d.box_xyxy[2], 0.0F), max_x);
            d.box_xyxy[3] = std::min(std::max(d.box_xyxy[3], 0.0F), max_y);
        }

        if (c.class_id >= 0 &&
            c.class_id < static_cast<int>(kClassNames.size())) {
            d.class_name = kClassNames[static_cast<std::size_t>(c.class_id)];
        }
        dets.push_back(std::move(d));
    }
    return dets;
}

// ===========================================================================
// 切尾模型（[1,68,8400]）的解码。原理见 ../rknn_convert/dfl-tail-cut.md
// ===========================================================================

namespace {

// 640 输入下的三档网格。anchors / stride 在 ONNX 里是烘死的常量
// （Constant_12 / Constant_15），这里按同一套规则重建：
//   make_anchors(feats, strides, grid_cell_offset=0.5)  —— ultralytics/utils/tal.py:424
// 即每格点 (i,j) 的 anchor = (j + 0.5, i + 0.5)，行主序（y 外、x 内）。
constexpr int kGrids[3] = {80, 40, 20};
constexpr float kStrides[3] = {8.0F, 16.0F, 32.0F};
constexpr std::size_t kCandidates640 = 8400;  // 80² + 40² + 20²

// 进程内只建一次。2*8400 float = 67 KB，不值得每帧重建。
const std::vector<float>& anchors_table() {
    static const std::vector<float> v = [] {
        std::vector<float> a;
        a.reserve(2U * kCandidates640);
        for (int g = 0; g < 3; ++g) {
            for (int y = 0; y < kGrids[g]; ++y) {
                for (int x = 0; x < kGrids[g]; ++x) {
                    a.push_back(static_cast<float>(x) + 0.5F);
                    a.push_back(static_cast<float>(y) + 0.5F);
                }
            }
        }
        return a;
    }();
    return v;
}

const std::vector<float>& strides_table() {
    static const std::vector<float> v = [] {
        std::vector<float> s;
        s.reserve(kCandidates640);
        for (int g = 0; g < 3; ++g) {
            s.insert(s.end(), static_cast<std::size_t>(kGrids[g]) * kGrids[g], kStrides[g]);
        }
        return s;
    }();
    return v;
}

}  // namespace

bool is_headcut_output(std::size_t channels, int num_classes) {
    return channels ==
           static_cast<std::size_t>(4 * kRegMax) + static_cast<std::size_t>(num_classes);
}

std::vector<float> dfl_decode(const float* output, std::size_t channels,
                              std::size_t candidates, int num_classes) {
    if (output == nullptr) {
        throw std::invalid_argument("dfl_decode: output 为空");
    }
    if (num_classes <= 0) {
        throw std::invalid_argument("dfl_decode: num_classes 必须为正");
    }
    const std::size_t expected =
        static_cast<std::size_t>(4 * kRegMax) + static_cast<std::size_t>(num_classes);
    if (channels != expected) {
        throw std::invalid_argument("dfl_decode: 通道数不是 4*16+num_classes=" +
                                    std::to_string(expected) + "，实际 " +
                                    std::to_string(channels));
    }
    if (candidates != kCandidates640) {
        // anchors 是导出时烘进图的常量，换了分辨率必须回去重读，不能猜。
        throw std::invalid_argument("dfl_decode: 只支持 640 输入的 8400 个候选，实际 " +
                                    std::to_string(candidates) +
                                    "。换 imgsz 的话用 scripts/make_headcut.py 的 "
                                    "read_decode_constants 重新取 anchors/stride");
    }

    constexpr std::size_t kSides = 4;
    const std::size_t nc = static_cast<std::size_t>(num_classes);
    const std::vector<float>& anchors = anchors_table();
    const std::vector<float>& strides = strides_table();

    std::vector<float> out((kSides + nc) * candidates);

    // 按候选分块：每块只碰 4*16 行的一小段连续内存（每行 n 个 float），
    // 中间量留在 L1 里。整块遍历是行主序的，不像"逐候选扫 64 行"那样
    // 每读一个 float 就跳 33.6 KB。
    constexpr std::size_t kBlock = 256;
    float mx[kSides][kBlock];
    float sum[kSides][kBlock];
    float acc[kSides][kBlock];

    for (std::size_t i0 = 0; i0 < candidates; i0 += kBlock) {
        const std::size_t n = std::min(kBlock, candidates - i0);

        // ---- 1) 每边每候选的 max（softmax 的数值稳定项）----
        for (int e = 0; e < static_cast<int>(kSides); ++e) {
            const float* row =
                output + static_cast<std::size_t>(e) * kRegMax * candidates + i0;
            for (std::size_t k = 0; k < n; ++k) {
                mx[e][k] = row[k];
            }
        }
        for (int b = 1; b < kRegMax; ++b) {
            for (int e = 0; e < static_cast<int>(kSides); ++e) {
                const float* row =
                    output + (static_cast<std::size_t>(e) * kRegMax + b) * candidates + i0;
                for (std::size_t k = 0; k < n; ++k) {
                    mx[e][k] = std::max(mx[e][k], row[k]);
                }
            }
        }

        // ---- 2) exp + 归一化 + 按 bin 加权 ----
        for (int e = 0; e < static_cast<int>(kSides); ++e) {
            for (std::size_t k = 0; k < n; ++k) {
                sum[e][k] = 0.0F;
                acc[e][k] = 0.0F;
            }
        }
        for (int b = 0; b < kRegMax; ++b) {
            const float bf = static_cast<float>(b);
            for (int e = 0; e < static_cast<int>(kSides); ++e) {
                const float* row =
                    output + (static_cast<std::size_t>(e) * kRegMax + b) * candidates + i0;
                for (std::size_t k = 0; k < n; ++k) {
                    const float p = std::exp(row[k] - mx[e][k]);
                    sum[e][k] += p;
                    acc[e][k] += bf * p;
                }
            }
        }

        // ---- 3) 距离 -> xywh。顺序和 ultralytics 一致：先 dist2bbox 再 ×stride ----
        for (std::size_t k = 0; k < n; ++k) {
            const std::size_t i = i0 + k;
            const float l = acc[0][k] / sum[0][k];
            const float t = acc[1][k] / sum[1][k];
            const float r = acc[2][k] / sum[2][k];
            const float bo = acc[3][k] / sum[3][k];

            const float ax = anchors[2U * i];
            const float ay = anchors[2U * i + 1U];
            const float st = strides[i];

            const float x1 = ax - l;
            const float y1 = ay - t;
            const float x2 = ax + r;
            const float y2 = ay + bo;

            out[i] = (x1 + x2) / 2.0F * st;
            out[candidates + i] = (y1 + y2) / 2.0F * st;
            out[2U * candidates + i] = (x2 - x1) * st;
            out[3U * candidates + i] = (y2 - y1) * st;
        }
    }

    // ---- 4) 分数：sigmoid（导出时没有单独 objectness，已经乘进去了）----
    const float* score_base = output + 4U * kRegMax * candidates;
    for (std::size_t c = 0; c < nc; ++c) {
        const float* row = score_base + c * candidates;
        float* dst = out.data() + (kSides + c) * candidates;
        for (std::size_t i = 0; i < candidates; ++i) {
            dst[i] = 1.0F / (1.0F + std::exp(-row[i]));
        }
    }
    return out;
}

std::vector<Detection> postprocess_auto(const float* output, std::size_t channels,
                                        std::size_t candidates, const LetterboxMeta& meta,
                                        const PostConfig& config) {
    if (!is_headcut_output(channels, config.num_classes)) {
        return postprocess(output, channels, candidates, meta, config);
    }
    const std::vector<float> decoded =
        dfl_decode(output, channels, candidates, config.num_classes);
    return postprocess(decoded.data(),
                       4U + static_cast<std::size_t>(config.num_classes), candidates, meta,
                       config);
}

}  // namespace apple
