// 离线对拍 + 基准测试。
//
// 同一份二进制在 PC 上跑 ONNX、在板子上跑 RKNN，喂同一批 .raw，
// 输出同一格式的检测结果 —— 然后由 tools/compare.py 三方（Python 基准 /
// 旧 C++ / 新 C++）对比。这样"重写"才有意义：不是写出新代码，
// 而是证明新代码和已验证的实现等价。
//
// 两级输入（见 tools/dump_raw.py 的说明）：
//   --pre lb    直接喂已 letterbox 的 640x640 -> 隔离 letterbox，只验推理+后处理
//   --pre orig  从原图跑 C++ 自己的 letterbox -> 验完整链路
// 两者结果不一致时，问题在 letterbox；一致但和基准不一致，问题在后端。

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <iostream>
#include <string>
#include <vector>

#include "backend.h"
#include "letterbox.h"
#include "postprocess.h"

using Clock = std::chrono::steady_clock;

namespace {

double ms_since(const Clock::time_point& t0) {
    return std::chrono::duration<double, std::milli>(Clock::now() - t0).count();
}

struct Stats {
    std::vector<double> v;
    void add(double x) { v.push_back(x); }
    double mean() const {
        if (v.empty()) return 0.0;
        double s = 0.0;
        for (double x : v) s += x;
        return s / static_cast<double>(v.size());
    }
    double min() const { return v.empty() ? 0.0 : *std::min_element(v.begin(), v.end()); }
    double max() const { return v.empty() ? 0.0 : *std::max_element(v.begin(), v.end()); }
    double pct(double p) const {
        if (v.empty()) return 0.0;
        std::vector<double> s = v;
        std::sort(s.begin(), s.end());
        std::size_t i = static_cast<std::size_t>(p * (s.size() - 1) + 0.5);
        return s[std::min(i, s.size() - 1)];
    }
};

struct Entry {
    std::string stem;
    apple::LetterboxMeta meta;
};

bool read_file(const std::string& path, std::vector<uint8_t>& out) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    f.seekg(0, std::ios::end);
    const std::streamoff n = f.tellg();
    f.seekg(0, std::ios::beg);
    if (n <= 0) return false;
    out.resize(static_cast<std::size_t>(n));
    f.read(reinterpret_cast<char*>(out.data()), n);
    return static_cast<bool>(f) || f.eof();
}

std::string dir_join(const std::string& a, const std::string& b) {
    if (a.empty()) return b;
    if (a.back() == '/') return a + b;
    return a + "/" + b;
}

void usage() {
    std::puts(
        "用法: apple_bench --model <模型> --data <dump_raw 的输出目录> [选项]\n"
        "\n"
        "  --pre lb|orig      喂哪种输入（默认 lb）\n"
        "                       lb   = 已 letterbox 的 640x640x3，隔离 letterbox\n"
        "                       orig = 原图 HxWx3，让 C++ 自己 letterbox\n"
        "  --repeat N         整批循环 N 遍取稳态统计（默认 1）\n"
        "  --conf F           置信度阈值（默认 0.25）\n"
        "  --iou F            NMS IoU 阈值（默认 0.45）\n"
        "  --conf-exclusive   用 > 而不是 >=（默认 >= ，对齐 yolo_post.py）\n"
        "  --clip             把框夹到原图范围（默认不夹，对齐 yolo_post.py）\n"
        "  --max-det N        全局最多保留 N 个（默认 0 = 不限制）\n"
        "  --max-nms N        NMS 前最多保留 N 个候选（默认 0 = 不限制）\n"
        "  --dump-letterbox D 把 C++ 的 letterbox 输出写成 raw（配合 --pre orig，\n"
        "                     用来和 cv2 的结果 diff）\n"
        "  --out FILE         把检测结果写出去（制表符分隔，给 compare.py 用）\n"
        "  --npu-cores N      RKNN 核数 0自动/1/2/3（默认 3）\n"
        "  --threads N        ONNX intra-op 线程数（默认 8）\n"
        "  --warmup N         预热帧数，不计入统计（默认 3）");
}

std::vector<Entry> load_manifest(const std::string& path) {
    std::vector<Entry> out;
    std::ifstream f(path);
    if (!f) {
        throw std::runtime_error("打不开 manifest.txt: " + path);
    }
    std::string line;
    while (std::getline(f, line)) {
        if (line.empty() || line[0] == '#') continue;
        char stem[512] = {0};
        int ow = 0, oh = 0, px = 0, py = 0, rw = 0, rh = 0;
        double ratio = 0.0;
        const int n = std::sscanf(line.c_str(), "%511s\t%d\t%d\t%lf\t%d\t%d\t%d\t%d", stem,
                                  &ow, &oh, &ratio, &px, &py, &rw, &rh);
        if (n < 6) continue;
        Entry e;
        e.stem = stem;
        e.meta.original_width = ow;
        e.meta.original_height = oh;
        e.meta.input_size = 640;
        e.meta.scale = ratio;
        e.meta.pad_left = px;
        e.meta.pad_top = py;
        e.meta.resized_width = rw;
        e.meta.resized_height = rh;
        out.push_back(e);
    }
    return out;
}

}  // namespace

int main(int argc, char** argv) {
    std::string model, data, out_path, dump_lb;
    std::string pre = "lb";
    int repeat = 1, warmup = 3, npu_cores = 3, threads = 8;
    apple::PostConfig cfg;

    for (int i = 1; i < argc; ++i) {
        const std::string a = argv[i];
        auto next = [&](const char* what) -> std::string {
            if (i + 1 >= argc) {
                std::fprintf(stderr, "[FAIL] %s 后面缺参数\n", what);
                std::exit(2);
            }
            return argv[++i];
        };
        if (a == "--model") model = next("--model");
        else if (a == "--data") data = next("--data");
        else if (a == "--pre") pre = next("--pre");
        else if (a == "--repeat") repeat = std::atoi(next("--repeat").c_str());
        else if (a == "--warmup") warmup = std::atoi(next("--warmup").c_str());
        else if (a == "--conf") cfg.conf_threshold = std::strtof(next("--conf").c_str(), nullptr);
        else if (a == "--iou") cfg.iou_threshold = std::strtof(next("--iou").c_str(), nullptr);
        else if (a == "--conf-exclusive") cfg.conf_inclusive = false;
        else if (a == "--clip") cfg.clip_to_image = true;
        else if (a == "--max-det") cfg.max_detections = std::atoi(next("--max-det").c_str());
        else if (a == "--max-nms") cfg.max_nms_candidates = std::atoi(next("--max-nms").c_str());
        else if (a == "--dump-letterbox") dump_lb = next("--dump-letterbox");
        else if (a == "--out") out_path = next("--out");
        else if (a == "--npu-cores") npu_cores = std::atoi(next("--npu-cores").c_str());
        else if (a == "--threads") threads = std::atoi(next("--threads").c_str());
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else {
            std::fprintf(stderr, "[FAIL] 未知参数: %s\n", a.c_str());
            usage();
            return 2;
        }
    }

    if (model.empty() || data.empty()) {
        usage();
        return 2;
    }
    if (pre != "lb" && pre != "orig") {
        std::fprintf(stderr, "[FAIL] --pre 只能是 lb 或 orig\n");
        return 2;
    }

    try {
        std::vector<Entry> entries = load_manifest(dir_join(data, "manifest.txt"));
        if (entries.empty()) {
            std::fprintf(stderr, "[FAIL] manifest.txt 里没有条目\n");
            return 1;
        }

        std::unique_ptr<apple::IBackend> backend;
#if defined(APPLE_BACKEND_RKNN)
        // 反过来：RKNN 后端没有"intra-op 线程数"这个概念（推理整个在 NPU 上，
        // 跟 CPU 线程无关），--threads 只在 PC 的 ONNX 后端有意义。
        // 但**参数还是要接受** —— 脚本里写了 --threads 不该在板子上报错。
        (void)threads;
        backend = apple::make_rknn_backend(model, npu_cores);
#else
        // ONNX 后端没有"NPU 核数"这个概念，--npu-cores 只在板端有意义。
        // 显式吃掉这个参数，免得 -Wextra 每次都报一个没用的 warning 淹掉真问题。
        (void)npu_cores;
        backend = apple::make_onnx_backend(model, threads);
#endif

        std::printf("后端      : %s\n", backend->describe().c_str());
        std::printf("模型      : %s\n", model.c_str());
        std::printf("输入模式  : %s\n", pre.c_str());
        std::printf("样本      : %zu 张, repeat=%d, warmup=%d\n", entries.size(), repeat, warmup);
        std::printf("阈值      : conf %s %.3f, iou %.3f%s%s\n",
                    cfg.conf_inclusive ? ">=" : ">", cfg.conf_threshold, cfg.iou_threshold,
                    cfg.clip_to_image ? ", clip" : "",
                    cfg.max_detections ? ", max_det" : "");
        std::puts("");

        const std::string lb_dir = dir_join(data, "lb");
        const std::string orig_dir = dir_join(data, "orig");

        // 读盘和 letterbox **分开计**。合成一个的话，在 /mnt/c 上读
        // 1.2 MB 的 .raw（WSL 的 9p 文件系统，单次能到 100 ms）会把
        // letterbox 的真实耗时完全淹掉 —— 板端要报的是 letterbox 本身，
        // 不是 SD 卡/flash 的读速。
        Stats t_read, t_lb, t_infer, t_post, t_total;
        int total_dets = 0;
        std::vector<std::string> result_lines;

        const int passes = warmup + repeat;
        for (int pass = 0; pass < passes; ++pass) {
            const bool record = (pass >= warmup);
            if (record) {
                result_lines.clear();
                total_dets = 0;
            }

            for (const Entry& e : entries) {
                const auto t_all0 = Clock::now();

                apple::LetterboxedImage lb;
                std::vector<uint8_t> buf;

                const auto t_read0 = Clock::now();
                if (pre == "lb") {
                    if (!read_file(dir_join(lb_dir, e.stem + ".raw"), buf)) {
                        std::fprintf(stderr, "[FAIL] 读不到 %s\n", e.stem.c_str());
                        return 1;
                    }
                    if (buf.size() != 640U * 640U * 3U) {
                        std::fprintf(stderr, "[FAIL] %s 大小不对: %zu\n", e.stem.c_str(),
                                     buf.size());
                        return 1;
                    }
                } else {
                    if (!read_file(dir_join(orig_dir, e.stem + ".raw"), buf)) {
                        std::fprintf(stderr, "[FAIL] 读不到 orig/%s.raw\n", e.stem.c_str());
                        return 1;
                    }
                    const std::size_t want =
                        static_cast<std::size_t>(e.meta.original_width) *
                        static_cast<std::size_t>(e.meta.original_height) * 3U;
                    if (buf.size() != want) {
                        std::fprintf(stderr, "[FAIL] %s 原图大小不对: %zu != %zu\n",
                                     e.stem.c_str(), buf.size(), want);
                        return 1;
                    }
                }
                const double read_ms = ms_since(t_read0);

                const auto t_lb0 = Clock::now();
                if (pre == "lb") {
                    lb.pixels = buf;   // 已经是 letterbox 好的，直接喂
                    lb.meta = e.meta;
                } else {
                    apple::ImageView view{buf.data(), e.meta.original_width,
                                          e.meta.original_height,
                                          e.meta.original_width * 3,
                                          apple::PixelFormat::RGB};
                    lb = apple::letterbox(view, 640);
                    lb.meta = e.meta;  // 用 manifest 的账，好和 Python 侧逐位对齐
                }
                const double lb_ms = ms_since(t_lb0);

                if (!dump_lb.empty() && record) {
                    // 目录不存在就建。不然 ofstream 静默失败，跑完得到个空目录，
                    // 还得回头查是写入没触发还是路径写错了。
                    std::error_code ec;
                    std::filesystem::create_directories(dump_lb, ec);
                    std::ofstream d(dir_join(dump_lb, e.stem + ".raw"), std::ios::binary);
                    if (!d) {
                        std::fprintf(stderr, "[FAIL] 写不了 %s\n",
                                     dir_join(dump_lb, e.stem + ".raw").c_str());
                        return 1;
                    }
                    d.write(reinterpret_cast<const char*>(lb.pixels.data()),
                            static_cast<std::streamsize>(lb.pixels.size()));
                }

                const auto t_infer0 = Clock::now();
                apple::OutputTensor tensor = backend->infer(lb);
                const double infer_ms = ms_since(t_infer0);

                const auto t_post0 = Clock::now();
                std::vector<apple::Detection> dets = apple::postprocess_auto(
                    tensor.ptr(), tensor.channels, tensor.candidates, e.meta, cfg);
                const double post_ms = ms_since(t_post0);

                const double total_ms = ms_since(t_all0);

                if (record) {
                    t_read.add(read_ms);
                    t_lb.add(lb_ms);
                    t_infer.add(infer_ms);
                    t_post.add(post_ms);
                    t_total.add(total_ms);
                    total_dets += static_cast<int>(dets.size());

                    char line[512];
                    for (const auto& d : dets) {
                        std::snprintf(line, sizeof(line), "%s\t%d\t%.6f\t%.3f\t%.3f\t%.3f\t%.3f",
                                      e.stem.c_str(), d.class_id, d.confidence,
                                      d.box_xyxy[0], d.box_xyxy[1], d.box_xyxy[2], d.box_xyxy[3]);
                        result_lines.push_back(line);
                    }
                }
            }
        }

        std::printf("阶段耗时（ms，%d 次统计）\n", repeat * static_cast<int>(entries.size()));
        std::printf("  阶段        mean     p50      p99      min      max\n");
        auto row = [](const char* name, const Stats& s) {
            std::printf("  %-10s %7.3f  %7.3f  %7.3f  %7.3f  %7.3f\n", name, s.mean(), s.pct(0.50),
                        s.pct(0.99), s.min(), s.max());
        };
        row("read", t_read);
        row("letterbox", t_lb);
        row("infer", t_infer);
        row("postproc", t_post);
        row("total", t_total);
        std::printf("\n  稳态 FPS（按 total 均值算）: %.2f\n", 1000.0 / t_total.mean());
        std::printf("  检测框总数: %d\n", total_dets);
        if (pre == "lb") {
            std::puts("  注：--pre lb 模式下 letterbox 一栏是 0（输入就是 letterbox 好的），"
                      "read 是读 .raw 的开销；\n"
                      "      要看 letterbox 的真实耗时请用 --pre orig。");
        }

        if (!out_path.empty()) {
            std::ofstream o(out_path, std::ios::binary);
            if (!o) {
                std::fprintf(stderr, "[FAIL] 写不了 %s\n", out_path.c_str());
                return 1;
            }
            o << "# stem\tcls\tscore\tx1\ty1\tx2\ty2\n";
            for (const std::string& l : result_lines) {
                o << l << "\n";
            }
            std::printf("  结果已写入: %s\n", out_path.c_str());
        }
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "[FAIL] %s\n", ex.what());
        return 1;
    }
}
