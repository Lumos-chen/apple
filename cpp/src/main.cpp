#include "apple_detector.h"

#include <opencv2/highgui.hpp>
#include <opencv2/imgcodecs.hpp>
#include <opencv2/imgproc.hpp>
#include <opencv2/videoio.hpp>

#include <algorithm>
#include <chrono>
#include <cctype>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <iomanip>
#include <iostream>
#include <stdexcept>
#include <string>
#include <vector>

namespace {

struct Args {
    std::string model;
    std::string source;
    std::string output;
    std::string csv;
    int threads = 8;
    float conf = 0.25F;
    float iou = 0.70F;
    int limit = 0;        // 只处理前 N 张（批量模式用）
    bool no_show = false;
};

std::string value(int argc, char** argv, int& i) {
    if (i + 1 >= argc) throw std::invalid_argument(std::string("Missing value for ") + argv[i]);
    return argv[++i];
}

void usage() {
    std::cout <<
        "用法:\n"
        "  apple_detect --model best.onnx --source <摄像头序号|图片|视频|目录> [选项]\n"
        "\n"
        "  --source 0             USB 摄像头，实时窗口显示\n"
        "  --source a.jpg         单张图片，结果存到 --output\n"
        "  --source a.mp4         视频文件，结果存到 --output\n"
        "  --source dir/          整个目录批量推理，逐张写 --csv（不开窗口，做对比用）\n"
        "\n"
        "选项:\n"
        "  --output PATH   输出图片/视频路径（摄像头模式忽略）\n"
        "  --csv PATH      把检测结果逐行写成 CSV\n"
        "  --conf F        置信度阈值，默认 0.25\n"
        "  --iou F         NMS 的 IoU 阈值，默认 0.70\n"
        "  --threads N     ONNX Runtime 线程数，默认 8\n"
        "  --limit N       批量模式只跑前 N 张\n"
        "  --no-show       不显示窗口（摄像头模式写成视频用）\n"
        "  -h, --help      显示这个\n";
}

Args parse(int argc, char** argv) {
    Args args;
    for (int i = 1; i < argc; ++i) {
        const std::string option = argv[i];
        if (option == "--model") args.model = value(argc, argv, i);
        else if (option == "--source") args.source = value(argc, argv, i);
        else if (option == "--output") args.output = value(argc, argv, i);
        else if (option == "--csv") args.csv = value(argc, argv, i);
        else if (option == "--threads") args.threads = std::stoi(value(argc, argv, i));
        else if (option == "--conf") args.conf = std::stof(value(argc, argv, i));
        else if (option == "--iou") args.iou = std::stof(value(argc, argv, i));
        else if (option == "--limit") args.limit = std::stoi(value(argc, argv, i));
        else if (option == "--no-show") args.no_show = true;
        else if (option == "--help" || option == "-h") { usage(); std::exit(0); }
        else throw std::invalid_argument("Unknown argument: " + option);
    }
    if (args.model.empty()) throw std::invalid_argument("--model is required");
    if (args.source.empty()) throw std::invalid_argument("--source is required");
    return args;
}

bool all_digits(const std::string& text) {
    return !text.empty() && std::all_of(text.begin(), text.end(),
                                        [](unsigned char c) { return std::isdigit(c) != 0; });
}

bool is_image(const std::filesystem::path& path) {
    std::string ext = path.extension().string();
    std::transform(ext.begin(), ext.end(), ext.begin(),
                   [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
    return ext == ".jpg" || ext == ".jpeg" || ext == ".png" || ext == ".bmp" || ext == ".webp";
}

cv::Scalar class_color(int class_id) {
    // 固定颜色，四类各不一样，便于肉眼看混淆
    static const cv::Scalar palette[] = {
        {0, 200, 0},    // healthy     绿
        {0, 165, 255},  // wound_bite  橙
        {0, 0, 255},    // rotten      红
        {255, 0, 180},  // burn_other  紫
    };
    return palette[static_cast<std::size_t>(class_id) % 4U];
}

void draw(cv::Mat& image, const apple::InferenceResult& result) {
    for (const apple::Detection& det : result.detections) {
        const cv::Scalar color = class_color(det.class_id);
        const cv::Point top_left(static_cast<int>(std::lround(det.box_xyxy[0])),
                                 static_cast<int>(std::lround(det.box_xyxy[1])));
        const cv::Point bottom_right(static_cast<int>(std::lround(det.box_xyxy[2])),
                                     static_cast<int>(std::lround(det.box_xyxy[3])));
        cv::rectangle(image, top_left, bottom_right, color, 2);

        char label[128];
        std::snprintf(label, sizeof(label), "%s %.2f", det.class_name.c_str(),
                      static_cast<double>(det.confidence));
        int baseline = 0;
        const cv::Size text_size = cv::getTextSize(label, cv::FONT_HERSHEY_SIMPLEX, 0.6, 1, &baseline);
        const int text_top = std::max(top_left.y - text_size.height - 6, 0);
        cv::rectangle(image, cv::Point(top_left.x, text_top),
                      cv::Point(top_left.x + text_size.width + 6, text_top + text_size.height + 6),
                      color, cv::FILLED);
        cv::putText(image, label, cv::Point(top_left.x + 3, text_top + text_size.height + 1),
                    cv::FONT_HERSHEY_SIMPLEX, 0.6, cv::Scalar(255, 255, 255), 1, cv::LINE_AA);
    }
}

void write_csv_header(std::ostream& out) {
    out << "image,class_id,class_name,confidence,x1,y1,x2,y2\n";
}

void write_csv_rows(std::ostream& out, const std::string& name, const apple::InferenceResult& result) {
    for (const apple::Detection& det : result.detections) {
        out << name << ',' << det.class_id << ',' << det.class_name << ','
            << std::fixed << std::setprecision(6) << det.confidence << ','
            << std::setprecision(3) << det.box_xyxy[0] << ',' << det.box_xyxy[1] << ','
            << det.box_xyxy[2] << ',' << det.box_xyxy[3] << '\n';
    }
}

// 批量：一个目录里的所有图片，逐张推理，结果写 CSV。
// 这个模式是用来和 Python / ultralytics 对答案的，所以不开窗口、不画图。
void run_batch(apple::AppleDetector& detector, const Args& args) {
    std::vector<std::filesystem::path> images;
    for (const auto& entry : std::filesystem::directory_iterator(args.source)) {
        if (entry.is_regular_file() && is_image(entry.path())) images.push_back(entry.path());
    }
    std::sort(images.begin(), images.end());
    if (args.limit > 0 && images.size() > static_cast<std::size_t>(args.limit)) {
        images.resize(static_cast<std::size_t>(args.limit));
    }
    if (images.empty()) throw std::runtime_error("目录里没有图片: " + args.source);

    std::ofstream csv(args.csv.empty() ? std::string("detections.csv") : args.csv);
    if (!csv) throw std::runtime_error("写不了 CSV: " + args.csv);
    write_csv_header(csv);

    double total_ms = 0.0;
    std::size_t total_detections = 0;
    for (const auto& path : images) {
        const cv::Mat image = cv::imread(path.string(), cv::IMREAD_COLOR);
        if (image.empty()) {
            std::cerr << "[WARN] 读不了 " << path << "，跳过\n";
            continue;
        }
        const auto begin = std::chrono::steady_clock::now();
        const apple::InferenceResult result = detector.infer(image);
        total_ms += std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();
        total_detections += result.detections.size();
        write_csv_rows(csv, path.filename().string(), result);
    }
    std::cout << "  跑了 " << images.size() << " 张，共 " << total_detections << " 个框，"
              << "平均 " << std::fixed << std::setprecision(1) << (total_ms / static_cast<double>(images.size()))
              << " ms/张\n";
    std::cout << "  CSV 写到 " << (args.csv.empty() ? "detections.csv" : args.csv) << "\n";
}

void run_single_image(apple::AppleDetector& detector, const Args& args) {
    cv::Mat image = cv::imread(args.source, cv::IMREAD_COLOR);
    if (image.empty()) throw std::runtime_error("读不了图片: " + args.source);

    const auto begin = std::chrono::steady_clock::now();
    const apple::InferenceResult result = detector.infer(image);
    const double ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();

    std::cout << "  " << image.cols << "x" << image.rows << "  推理 " << std::fixed
              << std::setprecision(1) << ms << " ms  检出 " << result.detections.size() << " 个\n";
    for (const apple::Detection& det : result.detections) {
        std::cout << "    " << std::setw(12) << std::left << det.class_name << " conf=" << std::setprecision(3)
                  << det.confidence << "  box=(" << std::setprecision(0)
                  << det.box_xyxy[0] << "," << det.box_xyxy[1] << ","
                  << det.box_xyxy[2] << "," << det.box_xyxy[3] << ")\n";
    }

    if (!args.output.empty()) {
        draw(image, result);
        if (!cv::imwrite(args.output, image)) throw std::runtime_error("写不了图片: " + args.output);
        std::cout << "  结果图存到 " << args.output << "\n";
    }
    if (!args.csv.empty()) {
        std::ofstream csv(args.csv);
        write_csv_header(csv);
        write_csv_rows(csv, std::filesystem::path(args.source).filename().string(), result);
    }
}

// 摄像头 / 视频文件，共用一个循环
void run_stream(apple::AppleDetector& detector, const Args& args, bool is_camera) {
    cv::VideoCapture capture;
    if (is_camera) {
        // Linux 板端走 V4L2；Windows 上 CAP_ANY 会自己挑后端
        capture.open(std::stoi(args.source));
#ifdef _WIN32
        if (!capture.isOpened()) capture.open(std::stoi(args.source), cv::CAP_DSHOW);
#else
        if (!capture.isOpened()) capture.open(std::stoi(args.source), cv::CAP_V4L2);
#endif
    } else {
        capture.open(args.source);
    }
    if (!capture.isOpened()) throw std::runtime_error("打不开视频源: " + args.source);

    const int width = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_WIDTH));
    const int height = static_cast<int>(capture.get(cv::CAP_PROP_FRAME_HEIGHT));
    std::cout << "  来源 " << args.source << "  " << width << "x" << height << "\n";

    cv::VideoWriter writer;
    if (!args.output.empty() && is_camera) {
        writer.open(args.output, cv::VideoWriter::fourcc('m', 'p', '4', 'v'), 25.0,
                    cv::Size(width, height));
    } else if (!args.output.empty()) {
        writer.open(args.output, cv::VideoWriter::fourcc('m', 'p', '4', 'v'),
                    capture.get(cv::CAP_PROP_FPS) > 1.0 ? capture.get(cv::CAP_PROP_FPS) : 25.0,
                    cv::Size(width, height));
    }

    std::ofstream csv;
    if (!args.csv.empty()) {
        csv.open(args.csv);
        write_csv_header(csv);
    }

    if (!args.no_show) {
        std::cout << "  操作：q 或 ESC 退出，s 存当前帧\n";
    }

    const std::string window = "apple damage detection - C++/ONNX";
    std::uint64_t frame_index = 0;
    double fps = 0.0;
    auto previous = std::chrono::steady_clock::now();

    while (true) {
        cv::Mat frame;
        if (!capture.read(frame) || frame.empty()) break;

        const auto begin = std::chrono::steady_clock::now();
        const apple::InferenceResult result = detector.infer(frame);
        const double infer_ms =
            std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - begin).count();

        const auto now = std::chrono::steady_clock::now();
        const double instant = 1.0 / std::max(
            std::chrono::duration<double>(now - previous).count(), 1e-6);
        fps = (fps == 0.0) ? instant : fps * 0.9 + instant * 0.1;
        previous = now;

        if (csv) write_csv_rows(csv, std::to_string(frame_index), result);

        draw(frame, result);

        char hud[128];
        std::snprintf(hud, sizeof(hud), "%.1f FPS  infer %.1fms  obj %zu",
                      fps, infer_ms, result.detections.size());
        cv::putText(frame, hud, cv::Point(10, 30), cv::FONT_HERSHEY_SIMPLEX, 0.7,
                    cv::Scalar(0, 0, 0), 4, cv::LINE_AA);
        cv::putText(frame, hud, cv::Point(10, 30), cv::FONT_HERSHEY_SIMPLEX, 0.7,
                    cv::Scalar(255, 255, 255), 1, cv::LINE_AA);

        if (writer.isOpened()) writer.write(frame);

        if (!args.no_show) {
            cv::imshow(window, frame);
            const int key = cv::waitKey(1) & 0xFF;
            if (key == 'q' || key == 27) break;
            if (key == 's') {
                const std::string shot = "cam_shot_" + std::to_string(frame_index) + ".jpg";
                cv::imwrite(shot, frame);
                std::cout << "  已保存 " << shot << "\n";
            }
        } else if (is_camera && !writer.isOpened()) {
            // --no-show 又没有输出文件，那就别死循环空转
            if (++frame_index >= 30) break;
        }
        ++frame_index;
    }

    capture.release();
    if (writer.isOpened()) writer.release();
    if (!args.no_show) cv::destroyAllWindows();
}

}  // namespace

int main(int argc, char** argv) {
    try {
        const Args args = parse(argc, argv);

        apple::DetectorConfig config;
        config.confidence_threshold = args.conf;
        config.nms_iou_threshold = args.iou;
        config.threads = args.threads;

        std::cout << "============================================================\n";
        std::cout << "  苹果损伤检测 —— C++ / ONNX Runtime\n";
        std::cout << "============================================================\n";
        std::cout << "  模型   " << args.model << "\n";
        std::cout << "  参数   conf=" << args.conf << "  iou=" << args.iou
                  << "  imgsz=" << config.input_size << "\n\n";

        apple::AppleDetector detector(args.model, config);

        const std::filesystem::path source(args.source);
        if (std::filesystem::is_directory(source)) {
            run_batch(detector, args);
        } else if (all_digits(args.source)) {
            run_stream(detector, args, true);
        } else if (is_image(source)) {
            run_single_image(detector, args);
        } else {
            run_stream(detector, args, false);
        }
        return 0;
    } catch (const std::exception& error) {
        std::cerr << "[FAIL] " << error.what() << "\n";
        return 1;
    }
}
