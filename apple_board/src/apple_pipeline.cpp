// 三线程流水线 CLI：采集 -> 推理 -> 取流。
//
// 这是"实际运行的代码"——回答"要不要在后处理之后加丢过时帧的逻辑"。
// 答：丢帧在**采集到推理**这一跳（单槽邮箱覆盖），不是后处理之后；
// 后处理之后再丢只能省编码，省不掉推理，那是开销的大头。
//
// PC 上用文件源 + --fake-infer-ms 就能把丢帧和延迟行为验死；
// 板端把 --source-dir 换成 V4L2 摄像头、--sink fifo 就是真推流。

#include <atomic>
#include <csignal>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <stdexcept>
#include <string>

#include "backend.h"
#include "camera.h"        // V4l2Camera / CameraOptions / CameraFormat
#include "meta_server.h"   // MetaServer（检测结果的 TCP 通道，Qt 端用）
#include "mjpeg_server.h"  // MjpegServer（零依赖的推流兜底）
#include "pipeline.h"
#include "postprocess.h"
#include "sources.h"

namespace {

apple::Pipeline* g_pipeline = nullptr;   // 只给信号处理用

// FIFO 的默认路径。和构造 FifoSink 时用的是同一个值 ——
// 打印 gst 命令和真正打开的路径必须一致，不然用户抄了命令却发现是另一个管道。
std::string fifo_path_or_default(const std::string& p) {
    return p.empty() ? "/tmp/apple_board.fifo" : p;
}

// `--device auto`：在"能采集"的设备里挑一个。
//
// ⚠️ 为什么要这个开关，而不是默认 /dev/video0：
//    板子上有 46 个 /dev/video*，只有 video41/42 是那颗 USB 摄像头，
//    其余**全是 RK3588 自己的 ISP / MIPI 节点**（实测 /dev/video0 的
//    name 是 `stream_cif_mipi_id0`）。打过去报的是"格式不支持"或者
//    DQBUF 一直超时，和真因（设备挑错了）完全对不上 ——
//    这类"提示和真因不匹配"的错最费时间。
//
// 挑法分两种，都不猜：
//   只有一个候选 → 就是它。
//   多个候选     → 挑**真的支持我们要的格式**的那个（默认要 MJPG）。
//                  不是随便挑第一个 —— 板子上确实存在"能采集但不给 MJPG"
//                  的节点，随便挑一个的结果就是被驱动强行降成 YUYV 5fps。
std::string resolve_auto_device(const std::string& want_fourcc) {
    const std::vector<std::string> devs = apple::V4l2Camera::list_capture_devices();
    if (devs.empty()) return "";
    if (devs.size() == 1) return devs.front();

    const std::uint32_t want = want_fourcc.empty() ? apple::fourcc_from_str("MJPG")
                                                   : apple::fourcc_from_str(want_fourcc);
    for (const std::string& d : devs) {
        std::string err;
        for (const apple::CameraFormat& f : apple::V4l2Camera::enumerate(d, err)) {
            if (f.fourcc == want) return d;
        }
    }
    return devs.front();
}

void on_signal(int) {
    if (g_pipeline != nullptr) {
        // 信号处理里只能碰 async-signal-safe 的东西。stop() 里会加锁、
        // 会 notify，严格说都不算 safe —— 但这是"想干净退出"的常用做法，
        // 且最坏情况是退出慢一点，不会损坏数据。要绝对严格就得用
        // signalfd / sigwait 起一个专门的线程，这里不值得。
        g_pipeline->stop();
    }
}

void usage() {
    std::puts(
        "用法: apple_pipeline --model <模型> [--source file|v4l2] ... [选项]\n"
        "\n"
        "帧来源（file = 用 .raw 文件当合成摄像头，PC 上验证用；v4l2 = 真摄像头）:\n"
        "  --source file|v4l2   默认 file\n"
        "  --source-dir DIR   (file) .raw 目录（dump_raw.py 的 orig/），配合 --manifest\n"
        "  --manifest FILE    (file) manifest.txt，默认 <source-dir>/../manifest.txt\n"
        "  --fps F            (file) 源帧率（默认 30）\n"
        "  --no-loop          (file) 播完就停（默认循环）\n"
        "  --device PATH      (v4l2) 设备节点；写 auto 让程序自己挑（板子上建议用这个 ——\n"
        "                     46 个 /dev/video* 里只有两个是 USB 摄像头，其余是 ISP 节点）\n"
        "                     默认 /dev/video0\n"
        "  --cam-size WxH     (v4l2) 默认 1280x720\n"
        "  --cam-fourcc F     (v4l2) MJPG|YUYV，默认自动（优先 MJPG）\n"
        "  --cam-fps N        (v4l2) 默认 30\n"
        "  --cam-buffers N    (v4l2) 驱动缓冲个数，默认 4\n"
        "  --list-cameras     列出能采集的 /dev/video* 及各自支持的格式，然后退出\n"
        "\n"
        "只打印不运行:\n"
        "  --print-gst        打印配套的 gst-launch 命令行然后退出（不需要模型）。\n"
        "                     tools/rtsp.sh 就是调这个，免得 shell 里再拼一份、\n"
        "                     拼着拼着和 C++ 写进管道的格式对不上了。\n"
        "\n"
        "帧去处:\n"
        "  --sink null|rawdir|fifo|mjpeg   （默认 null）\n"
        "  --sink-dir DIR     rawdir 模式写到哪\n"
        "  --fifo PATH        fifo 模式写哪个管道（默认 /tmp/apple_board.fifo）\n"
        "  --fifo-format F    bgr|rgb|gray8（默认 rgb，要和 gst 的 rawvideoparse 一致）\n"
        "  --fifo-size WxH    预先声明尺寸。**建议给**：不给的话要等第一帧才知道，\n"
        "                     而这个程序会先卡在 open(FIFO) 上等读端 —— 先知道尺寸\n"
        "                     才能把配套的 gst-launch 命令打出来给你抄\n"
        "  --mjpeg-port N     mjpeg 模式监听端口（默认 8080）\n"
        "  --mjpeg-bind IP    mjpeg 绑定地址（默认 0.0.0.0，即局域网都能连）\n"
        "  --mjpeg-quality N  JPEG 质量 1-100（默认 80；调低省编码时间，画面会糙）\n"
        "  --no-overlay       不把检测框烧进输出画面。**Qt 监控端要加这个**：\n"
        "                     框由 Qt 端画，板端再烧一遍就是两层框；而且烧进去的框\n"
        "                     和像素焊死在同一帧，Qt 端画的那层会偏，两层不重合\n"
        "\n"
        "检测结果通道（Qt 监控端用。**和 --sink 无关，可以同时开**）：\n"
        "  --meta-port N      检测结果的 TCP 端口（默认 0 = 不开）\n"
        "  --meta-bind IP     绑定地址（默认 0.0.0.0）\n"
        "  --meta-status-ms N 状态包间隔（默认 1000，0 = 不发）\n"
        "                     协议：12 字节头（magic 'AP' + 版本 + 类型 + 长度 + CRC16）+ JSON\n"
        "                     发检测框/设备状态，收阈值下发（改了立刻生效，不用重启）\n"
        "\n"
        "跑法:\n"
        "  --max-frames N     跑够 N 帧就停（0 = 不限）\n"
        "  --report-ms N      统计行打印间隔（默认 1000）\n"
        "  --fake-infer-ms N  给推理人为加延时，PC 上模拟 NPU 慢（0 = 关）\n"
        "  --pin-cpu          开 CPU 亲和性（板端用；PC 上核编号不一样，别开）\n"
        "\n"
        "后处理（默认和图 1 脚本 yolo_post.py 一致）:\n"
        "  --conf F --iou F   默认 0.25 / 0.45\n"
        "  --conf-exclusive   用 > 而不是 >=（旧 C++ 的语义）\n"
        "  --clip             把框夹到图内（旧 C++ 的语义）\n"
        "  --device-auto-split  板端大核/小核分配：采集 0-3，推理 4-7（隐含 --pin-cpu）\n"
        "  --npu-cores N      RKNN 核数 0自动/1/2/3（默认 3）\n"
        "  --threads N        ONNX intra-op 线程数（默认 8）");
}

}  // namespace

int main(int argc, char** argv) {
    // stdout 一被重定向（`| tee`、`> log`）就变成**块缓冲**，4 KB 才刷一次。
    // 而本程序打的是"要用户马上照做"的东西：MJPEG 的地址、要抄到另一个终端去的
    // gst 命令。这些行如果压在校验里没出来（程序正卡在等读端、或者被 timeout 杀），
    // 用户看到的就是"什么都没打印就卡住了" —— 明明打过了。
    // 强制行缓冲：多花的那点 syscall 在 1 Hz 的日志面前完全不算什么。
    std::setvbuf(stdout, nullptr, _IOLBF, 0);

    std::string model, source_kind = "file", source_dir, manifest, sink_kind = "null", sink_dir,
                fifo_path, fifo_format = "rgb";
    std::string device = "/dev/video0", cam_fourcc;
    int cam_w = 1280, cam_h = 720, cam_fps = 30, cam_buffers = 4;
    std::string mjpeg_bind = "0.0.0.0";
    int mjpeg_port = 8080, mjpeg_quality = 80;
    // 检测结果通道。**和 --sink 是两个独立的东西**：sink 决定"图像去哪"，
    // meta 决定"检测结果去哪"。所以 --sink fifo（推 RTSP）和
    // --meta-port 9000（给 Qt 发检测框）**必须能同时用** ——
    // 这正是 Qt 监控端要的组合：画面走 RTSP，框走这条。
    std::string meta_bind = "0.0.0.0";
    int meta_port = 0, meta_status_ms = 1000;
    int fifo_w = 0, fifo_h = 0;   // 0 = 等第一帧来定
    bool list_cameras = false, print_gst = false;
    double fps = 30.0;
    int max_frames = 0, report_ms = 1000, fake_infer_ms = 0;
    int npu_cores = 3, threads = 8;
    bool loop = true, pin_cpu = false;
    // 框烧不烧进输出画面。默认烧（板子自己用 RTSP 看的时候得看得懂）；
    // Qt 监控端用 --no-overlay 关掉，理由见 usage 和 overlay.h。
    bool overlay = true;
    apple::PostConfig post;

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
        else if (a == "--source") source_kind = next("--source");
        else if (a == "--source-dir") source_dir = next("--source-dir");
        else if (a == "--manifest") manifest = next("--manifest");
        else if (a == "--fps") fps = std::atof(next("--fps").c_str());
        else if (a == "--no-loop") loop = false;
        else if (a == "--no-overlay") overlay = false;
        else if (a == "--device") device = next("--device");
        else if (a == "--cam-size") {
            const std::string s = next("--cam-size");
            const std::size_t x = s.find('x');
            if (x == std::string::npos) {
                std::fprintf(stderr, "[FAIL] --cam-size 要写成 WxH，比如 1280x720\n");
                return 2;
            }
            cam_w = std::atoi(s.substr(0, x).c_str());
            cam_h = std::atoi(s.substr(x + 1).c_str());
        }
        else if (a == "--cam-fourcc") cam_fourcc = next("--cam-fourcc");
        else if (a == "--cam-fps") cam_fps = std::atoi(next("--cam-fps").c_str());
        else if (a == "--cam-buffers") cam_buffers = std::atoi(next("--cam-buffers").c_str());
        else if (a == "--list-cameras") list_cameras = true;
        else if (a == "--print-gst") print_gst = true;
        else if (a == "--sink") sink_kind = next("--sink");
        else if (a == "--sink-dir") sink_dir = next("--sink-dir");
        else if (a == "--fifo") fifo_path = next("--fifo");
        else if (a == "--fifo-format") fifo_format = next("--fifo-format");
        else if (a == "--fifo-size") {
            const std::string s = next("--fifo-size");
            const std::size_t x = s.find('x');
            if (x == std::string::npos) {
                std::fprintf(stderr, "[FAIL] --fifo-size 要写成 WxH，比如 1280x720\n");
                return 2;
            }
            fifo_w = std::atoi(s.substr(0, x).c_str());
            fifo_h = std::atoi(s.substr(x + 1).c_str());
        }
        else if (a == "--mjpeg-bind") mjpeg_bind = next("--mjpeg-bind");
        else if (a == "--mjpeg-port") mjpeg_port = std::atoi(next("--mjpeg-port").c_str());
        else if (a == "--mjpeg-quality") mjpeg_quality = std::atoi(next("--mjpeg-quality").c_str());
        else if (a == "--meta-port") meta_port = std::atoi(next("--meta-port").c_str());
        else if (a == "--meta-bind") meta_bind = next("--meta-bind");
        else if (a == "--meta-status-ms") meta_status_ms = std::atoi(next("--meta-status-ms").c_str());
        else if (a == "--max-frames") max_frames = std::atoi(next("--max-frames").c_str());
        else if (a == "--report-ms") report_ms = std::atoi(next("--report-ms").c_str());
        else if (a == "--fake-infer-ms") fake_infer_ms = std::atoi(next("--fake-infer-ms").c_str());
        else if (a == "--pin-cpu") pin_cpu = true;
        else if (a == "--device-auto-split") pin_cpu = true;
        else if (a == "--conf") post.conf_threshold = std::strtof(next("--conf").c_str(), nullptr);
        else if (a == "--iou") post.iou_threshold = std::strtof(next("--iou").c_str(), nullptr);
        else if (a == "--conf-exclusive") post.conf_inclusive = false;
        else if (a == "--clip") post.clip_to_image = true;
        else if (a == "--npu-cores") npu_cores = std::atoi(next("--npu-cores").c_str());
        else if (a == "--threads") threads = std::atoi(next("--threads").c_str());
        else if (a == "-h" || a == "--help") { usage(); return 0; }
        else {
            std::fprintf(stderr, "[FAIL] 未知参数: %s\n", a.c_str());
            usage();
            return 2;
        }
    }

    // --list-cameras 单独一条路径：不需要模型，也不开流。
    // 板子上插好摄像头**先跑这个** —— 确认 MJPG 1080p30 真的在支持列表里，
    // 别等跑起来才发现驱动只给 YUYV 5fps（那是 USB2 带宽的物理限制）。
    if (list_cameras) {
        const std::vector<std::string> devs = apple::V4l2Camera::list_capture_devices();
        if (devs.empty()) {
            std::puts("没找到能采集的 /dev/video*。摄像头插好了吗？dmesg | tail 看看 uvcvideo。");
            return 1;
        }
        std::printf("能采集的设备有 %zu 个：\n", devs.size());
        for (const std::string& d : devs) {
            std::printf("\n=== %s ===\n", d.c_str());
            std::string err;
            const std::vector<apple::CameraFormat> fmts = apple::V4l2Camera::enumerate(d, err);
            if (fmts.empty()) {
                std::printf("  （列不出来: %s）\n", err.c_str());
                continue;
            }
            for (const apple::CameraFormat& f : fmts) {
                std::printf("  %s   %s\n", f.str().c_str(), f.description.c_str());
            }
        }
        std::puts("\n提示：1080p 想要 30fps 必须选 MJPG；YUYV 未压缩，USB2 喂不动。");
        return 0;
    }

    // --print-gst 也不开流、不要模型：它只算一条命令行，好让 shell 脚本
    // 不用重写一遍 rawvideoparse 的 caps。默认按 1280x720 算（板子上摄像头
    // 最常用的档），要别的尺寸就带 --fifo-size。
    if (print_gst) {
        const int w = fifo_w > 0 ? fifo_w : 1280;
        const int h = fifo_h > 0 ? fifo_h : 720;
        const apple::PixelFormat pf = (fifo_format == "rgb")   ? apple::PixelFormat::RGB
                                    : (fifo_format == "bgr")   ? apple::PixelFormat::BGR
                                    : (fifo_format == "gray8") ? apple::PixelFormat::GRAY
                                                              : apple::PixelFormat::RGB;
        std::printf("%s\n",
                    apple::gst_rtsp_command(fifo_path_or_default(fifo_path), pf, w, h).c_str());
        return 0;
    }

    if (model.empty()) {
        usage();
        return 2;
    }

    // ---- 参数合法性：**在碰任何外部资源之前**一次查完 ----
    //
    // 顺序为什么重要：源的构造会去开设备/开文件（那两条路都可能失败）。
    // 如果 --sink 拼错了却等到源构造**之后**才发现，用户看到的是
    // "打不开 manifest" —— 那是源的问题，不是他真正犯的错。冒烟测试就是
    // 这么抓到的：`--sink rtsp` 报出来的是一句关于 /tmp 的错，莫名其妙。
    // **参数错误只该和参数有关，和环境无关**，否则同一句话在这台机器上报 A、
    // 换台机器上报 B，就没法排查了。
    if (source_kind != "file" && source_kind != "v4l2") {
        std::fprintf(stderr, "[FAIL] --source 只能是 file 或 v4l2，收到 %s\n", source_kind.c_str());
        return 2;
    }
    if (source_kind == "file" && source_dir.empty()) {
        std::fprintf(stderr, "[FAIL] --source file 需要 --source-dir\n");
        usage();
        return 2;
    }
    if (sink_kind != "null" && sink_kind != "rawdir" && sink_kind != "fifo" &&
        sink_kind != "mjpeg") {
        std::fprintf(stderr, "[FAIL] --sink 只能是 null/rawdir/fifo/mjpeg，收到 %s\n",
                     sink_kind.c_str());
        return 2;
    }
    if (sink_kind == "fifo" && fifo_format != "rgb" && fifo_format != "bgr" &&
        fifo_format != "gray8") {
        std::fprintf(stderr, "[FAIL] --fifo-format 只能是 rgb/bgr/gray8，收到 %s\n",
                     fifo_format.c_str());
        return 2;
    }
    if (sink_kind == "fifo" && (fifo_w < 0 || fifo_h < 0)) {
        std::fprintf(stderr, "[FAIL] --fifo-size 的宽高不能为负，收到 %dx%d\n", fifo_w, fifo_h);
        return 2;
    }
    if (sink_kind == "mjpeg") {
        // 端口 0 让内核随便挑一个，但那样用户就不知道该连哪儿了 —— 而
        // 这个 sink 存在的全部意义就是"给人一个能打开的网址"。所以不给 0。
        if (mjpeg_port < 1 || mjpeg_port > 65535) {
            std::fprintf(stderr, "[FAIL] --mjpeg-port 要在 1-65535 之间，收到 %d\n", mjpeg_port);
            return 2;
        }
        if (mjpeg_quality < 1 || mjpeg_quality > 100) {
            std::fprintf(stderr, "[FAIL] --mjpeg-quality 要在 1-100 之间，收到 %d\n", mjpeg_quality);
            return 2;
        }
    }
    if (meta_port != 0 && (meta_port < 1 || meta_port > 65535)) {
        // 0 是"不开"的哨兵值，所以单独放行；其余非 0 的非法值都拦下来。
        std::fprintf(stderr, "[FAIL] --meta-port 要在 1-65535 之间（0 = 不开），收到 %d\n",
                     meta_port);
        return 2;
    }
    if (meta_status_ms < 0) {
        std::fprintf(stderr, "[FAIL] --meta-status-ms 不能为负，收到 %d\n", meta_status_ms);
        return 2;
    }
    if (source_kind == "v4l2") {
        if (cam_w <= 0 || cam_h <= 0) {
            std::fprintf(stderr, "[FAIL] --cam-size 的宽高必须为正，收到 %dx%d\n", cam_w, cam_h);
            return 2;
        }
        if (cam_fps <= 0) {
            std::fprintf(stderr, "[FAIL] --cam-fps 必须为正，收到 %d\n", cam_fps);
            return 2;
        }
        // 至少 2 个缓冲：1 个的话 DQBUF 之后就没缓冲可排队了，V4L2 会直接
        // 报 EINVAL 或者干脆死等 —— 而且报错点离参数很远，不好查。
        if (cam_buffers < 2) {
            std::fprintf(stderr, "[FAIL] --cam-buffers 至少 2，收到 %d\n", cam_buffers);
            return 2;
        }
        if (!cam_fourcc.empty() && apple::fourcc_from_str(cam_fourcc) == 0) {
            std::fprintf(stderr, "[FAIL] --cam-fourcc 要 4 个字符，比如 MJPG / YUYV，收到 %s\n",
                         cam_fourcc.c_str());
            return 2;
        }
    }

    // FIFO 模式的 gst 命令**必须在构造 FifoSink 之前打印**：
    // FifoSink 的构造函数会阻塞在 open(FIFO) 上直到有读端 —— 那正是我们要用户
    // 去跑的东西。先构造再打印的话，这行永远出不来，用户只看到程序卡住。
    if (sink_kind == "fifo" && fifo_w > 0 && fifo_h > 0) {
        const apple::PixelFormat pf = (fifo_format == "rgb")   ? apple::PixelFormat::RGB
                                    : (fifo_format == "bgr")   ? apple::PixelFormat::BGR
                                                               : apple::PixelFormat::GRAY;
        std::printf("\n>>> 先在**另一个终端**起读端，再回来看这个终端的输出：\n>>> %s\n\n",
                    apple::gst_rtsp_command(fifo_path_or_default(fifo_path), pf, fifo_w, fifo_h)
                        .c_str());
    }

    try {
        // 源用基类指针持有，好让 file / v4l2 两条路走同一套流水线。
        // 这也是"多线程代码不用在板端写"的具体体现：换的只是这个实现。
        std::unique_ptr<apple::IFrameSource> source;
        if (source_kind == "v4l2") {
            // `--device auto`：把"挑哪个节点"这件事交给程序，别让用户去猜
            // /dev/videoN。挑不到就明确报出来，不要退回一个我们知道可能是 ISP 的节点。
            if (device == "auto") {
                const std::string picked = resolve_auto_device(cam_fourcc);
                if (picked.empty()) {
                    std::fprintf(stderr,
                                 "[FAIL] --device auto 没找到能采集的设备。\n"
                                 "       摄像头插好了吗？`dmesg | tail` 看看 uvcvideo，\n"
                                 "       或者 `--list-cameras` 列一下。\n");
                    return 1;
                }
                device = picked;
                std::printf("摄像头      : %s（--device auto 挑的）\n", device.c_str());
            }
            apple::CameraOptions co;
            co.device = device;
            co.width = cam_w;
            co.height = cam_h;
            co.fps = cam_fps;
            co.buffer_count = cam_buffers;
            // 空字符串 = 让 V4l2Camera 自己挑（优先 MJPG）。合法性上面已经查过。
            if (!cam_fourcc.empty()) co.fourcc = apple::fourcc_from_str(cam_fourcc);
            source = std::make_unique<apple::V4l2Camera>(co);
        } else {   // 即 file。其它取值上面已经拦掉了，这里不再重复判
            if (manifest.empty()) {
                manifest = source_dir + "/../manifest.txt";
            }
            apple::RawDirSource::Options so;
            so.dir = source_dir;
            so.manifest = manifest;
            so.fps = fps;
            so.loop = loop;
            source = std::make_unique<apple::RawDirSource>(so);
        }

        std::unique_ptr<apple::IFrameSink> sink;
        apple::MjpegServer* mjpeg = nullptr;   // 非拥有；只为收尾打统计
        apple::FifoSink* fifo = nullptr;       // 同上
        std::string mjpeg_url;
        if (sink_kind == "null") {
            sink = std::make_unique<apple::NullSink>();
        } else if (sink_kind == "rawdir") {
            if (sink_dir.empty()) sink_dir = "/tmp/apple_frames";
            sink = std::make_unique<apple::RawDirSink>(sink_dir, max_frames);
        } else if (sink_kind == "fifo") {
            apple::FifoSink::Options fo;
            fo.path = fifo_path_or_default(fifo_path);
            // 两种源（file 的 .raw 和 V4L2 摄像头）**都出 RGB**，所以默认 rgb。
            // 写进去的字节和 gst 的 rawvideoparse format= 必须是同一个东西 ——
            // 对不上不会崩，只会红蓝颠倒，是那种"看着不对劲但说不上哪不对"的错。
            // 取值上面已经查过，这里只管翻译。
            fo.format = (fifo_format == "rgb")   ? apple::PixelFormat::RGB
                      : (fifo_format == "bgr")   ? apple::PixelFormat::BGR
                                                 : apple::PixelFormat::GRAY;   // gray8
            if (fo.format != apple::PixelFormat::RGB) {
                std::fprintf(stderr,
                             "[WARN] 源是 RGB，FIFO 却按 %s 写。颜色会不对。\n"
                             "       gst 那边要写 format=%s 才自洽。\n",
                             fifo_format.c_str(), fifo_format.c_str());
            }
            if (fifo_w > 0 && fifo_h > 0) {
                fo.width = fifo_w;
                fo.height = fifo_h;
            }
            auto fs = std::make_unique<apple::FifoSink>(fo);
            fifo = fs.get();
            sink = std::move(fs);
        } else if (sink_kind == "mjpeg") {
            apple::MjpegServer::Options mo;
            mo.bind_addr = mjpeg_bind;
            mo.port = mjpeg_port;
            mo.quality = mjpeg_quality;
            auto srv = std::make_unique<apple::MjpegServer>(mo);
            mjpeg = srv.get();          // 只借来收尾打统计，所有权马上转给 sink
            mjpeg_url = srv->url();
            sink = std::move(srv);
        }


        // 检测结果通道。建在流水线之前，但 attach() 要等流水线建好 ——
        // 它要拿流水线的统计（状态包）和 set_post_config（阈值下发）。
        std::unique_ptr<apple::MetaServer> meta;
        std::string meta_url;
        if (meta_port > 0) {
            apple::MetaServer::Options mo;
            mo.bind_addr = meta_bind;
            mo.port = meta_port;
            mo.status_interval_ms = meta_status_ms;
            meta = std::make_unique<apple::MetaServer>(mo);
            meta_url = meta->url();
        }

        std::unique_ptr<apple::IBackend> backend;
#if defined(APPLE_BACKEND_RKNN)
        // RKNN 后端不吃 intra-op 线程数（推理在 NPU 上，和 CPU 线程无关），
        // 但 --threads 仍要接受，免得同名脚本在板子上报参数错。
        (void)threads;
        backend = apple::make_rknn_backend(model, npu_cores);
#else
        (void)npu_cores;
        backend = apple::make_onnx_backend(model, threads);
#endif

        apple::PipelineConfig cfg;
        cfg.post = post;
        cfg.report_interval_ms = report_ms;
        cfg.fake_infer_ms = fake_infer_ms;
        cfg.max_frames = static_cast<std::uint64_t>(max_frames < 0 ? 0 : max_frames);
        cfg.pin_cpu = pin_cpu;
        cfg.overlay.font_scale = 2;
        cfg.overlay.thickness = 3;
        cfg.overlay.enabled = overlay;

        apple::Pipeline pipeline(*source, *backend, *sink, cfg);
        g_pipeline = &pipeline;
        std::signal(SIGINT, on_signal);
        std::signal(SIGTERM, on_signal);

        // 元数据通道接上流水线。**必须在 run() 之前** ——
        // set_meta_sink 之后推理线程才会往这里发；attach 之后
        // 阈值下发才改得动流水线。
        if (meta != nullptr) {
            meta->attach(pipeline);
            pipeline.set_meta_sink(meta.get());
        }

        std::printf("后端      : %s\n", backend->describe().c_str());
        std::printf("模型      : %s\n", model.c_str());
        std::printf("帧来源    : %s\n", source->describe().c_str());
        std::printf("帧去处    : %s\n", sink->describe().c_str());
        if (!mjpeg_url.empty()) {
            // 这一行是**打印出来给人抄的**，所以单独占一行、不跟别的挤在一起。
            std::printf("\n>>> 看画面就打开这个地址（板子和电脑要在同一网段）:\n"
                        ">>> %s    流在 %s/live\n\n",
                        mjpeg_url.c_str(), mjpeg_url.c_str());
        }
        if (fifo != nullptr && (fifo_w <= 0 || fifo_h <= 0)) {
            // 没给 --fifo-size 的情况。尺寸到这会儿（第一帧已经写进去了）才定，
            // 所以这条命令只能算"事后核对"：万一读端那边的 caps 写错了，能看出来。
            // **正路还是给 --fifo-size**，那样命令在程序卡住之前就打出来了。
            const std::string cmd = fifo->gst_command(fifo_path_or_default(fifo_path));
            if (!cmd.empty()) {
                std::printf("\n>>> 没给 --fifo-size，尺寸现在才定。核对一下读端是不是这么起的：\n"
                            ">>> %s\n"
                            ">>> 对不上画面就会花。下次加 --fifo-size WxH 可以在卡住之前"
                            "就拿到这条命令。\n\n",
                            cmd.c_str());
            }
        }
        if (!meta_url.empty()) {
            // 和 MJPEG 那行一样，这是**打印出来给人抄的**，单独占一行。
            // 注意它和"帧去处"是两回事：画面走 sink，检测结果走这里。
            std::printf("\n>>> 检测结果通道（Qt 监控端连这个）:\n>>> %s\n\n", meta_url.c_str());
        }
        std::printf("阈值      : conf %s %.3f, iou %.3f%s\n",
                    post.conf_inclusive ? ">=" : ">", post.conf_threshold, post.iou_threshold,
                    post.clip_to_image ? ", clip" : "");
        if (fake_infer_ms > 0) {
            std::printf("⚠️  --fake-infer-ms %d：推理被**人为**拖慢，"
                        "用来验证邮箱丢帧。数字不是真实性能。\n", fake_infer_ms);
        }
        if (pin_cpu) {
            std::printf("CPU 亲和  : 采集/取流 0-%d，推理 4-（--device-auto-split）\n", 3);
        }
        std::puts("");

        pipeline.run();

        const apple::PipelineStats s = pipeline.stats();
        std::printf("\n================ 结果 ================\n");
        std::printf("跑了         : %.1f 秒（含下游排空）\n", s.elapsed_s);
        std::printf("采集         : %llu 帧 (%.1f fps)\n",
                    (unsigned long long)s.captured, s.fps_capture);
        std::printf("  取一帧     : %.2f ms（含等下一帧的空闲）\n", s.capture_ms);
        std::printf("推理         : %llu 帧 (%.1f fps)\n",
                    (unsigned long long)s.inferred, s.fps_infer);
        std::printf("  letterbox  : %.2f ms\n", s.preprocess_ms);
        std::printf("  推理       : %.2f ms\n", s.infer_ms);
        std::printf("  后处理     : %.2f ms\n", s.postprocess_ms);
        std::printf("  画框       : %.2f ms\n", s.overlay_ms);
        std::printf("取流         : %llu 帧 (%.1f fps, 单帧 %.2f ms)\n",
                    (unsigned long long)s.streamed, s.fps_stream, s.stream_ms);
        std::printf("检测框总数   : %llu\n", (unsigned long long)s.total_detections);
        if (fake_infer_ms > 0) {
            // 人为延时故意没记进上面任何一个阶段 —— 那会让"真实性能"这几个字变味。
            // 但它确实占了时间，所以这里单独说一句，免得总耗时对不上。
            std::printf("（上面各阶段**不含** --fake-infer-ms 的 %d ms，"
                        "所以加起来小于 1000/推理fps）\n", fake_infer_ms);
        }
        std::printf("丢帧         : 采集->推理 %llu，推理->取流 %llu\n",
                    (unsigned long long)s.dropped_capture_to_infer,
                    (unsigned long long)s.dropped_infer_to_stream);
        if (s.captured > 0) {
            std::printf("丢帧率       : %.1f%%（采集 %llu 帧，最后只有 %llu 帧走完全程）\n",
                        100.0 * static_cast<double>(s.dropped_capture_to_infer + s.dropped_infer_to_stream)
                            / static_cast<double>(s.captured + s.dropped_capture_to_infer),
                        (unsigned long long)s.captured, (unsigned long long)s.streamed);
        }
        std::printf("端到端延迟   : 均值 %.1f ms，p95 %.1f ms，最大 %.1f ms\n",
                    s.e2e_ms_mean, s.e2e_ms_p95, s.e2e_ms_max);

        // 摄像头的账**单独报**。这两类"丢帧"完全不是一回事：
        // 上面那个丢帧率是我们**主动**丢过时帧（设计如此，是好事）；
        // 这里是摄像头/USB 层面出的问题（超时、坏帧、格式对不上），
        // 混在一起看会以为是邮箱丢得太狠，其实是链路本身不稳。
        if (auto* cam = dynamic_cast<apple::V4l2Camera*>(source.get())) {
            const apple::V4l2Camera::Stats cs = cam->stats();
            std::printf("摄像头       : 取到 %llu 帧；DQBUF 超时 %llu 次，"
                        "解码失败 %llu 次，尺寸不符 %llu 次\n",
                        (unsigned long long)cs.frames, (unsigned long long)cs.dequeue_timeouts,
                        (unsigned long long)cs.decode_errors,
                        (unsigned long long)cs.size_mismatches);
            const apple::CameraFormat& af = cam->actual_format();
            std::printf("实际格式     : %s（S_FMT 回读，和你要的未必一样）\n", af.str().c_str());
            if (cs.frames > 0 && cs.size_mismatches > 0) {
                std::printf("⚠️  有 %llu 帧的码流尺寸和驱动报的不一致，值得查\n",
                            (unsigned long long)cs.size_mismatches);
            }
        }

        // 推流的账也单独报。**"跳帧"在这里是功能不是故障** ——
        // 客户端跟不上时我们主动只给最新帧（见 MjpegServer 里的单槽覆盖），
        // 跳过中间帧换来的是延迟不累积。所以它和上面那个丢帧率一样，
        // 是设计好的行为，不是要修的 bug。
        if (mjpeg != nullptr) {
            const apple::MjpegServer::Stats ms = mjpeg->stats();
            std::printf("MJPEG        : 编了 %llu 帧，发出 %llu 帧，"
                        "客户端跟不上被覆盖 %llu 帧\n",
                        (unsigned long long)ms.frames_encoded,
                        (unsigned long long)ms.frames_sent,
                        (unsigned long long)ms.frames_skipped);
            std::printf("               接入过 %llu 个客户端，掉线/超时踢掉 %llu 个，"
                        "现在还连着 %d 个\n",
                        (unsigned long long)ms.clients_total,
                        (unsigned long long)ms.clients_dropped, ms.clients_now);
        }
        // 检测结果通道的账。"被覆盖"在这里同样是**功能不是故障** ——
        // 客户端跟不上时只给最新一包，换来的是延迟不累积。
        if (meta != nullptr) {
            const apple::MetaServer::Stats ms = meta->stats();
            std::printf("元数据通道   : 发了 %llu 包，共 %llu 条消息；"
                        "客户端跟不上被覆盖 %llu 包\n",
                        (unsigned long long)ms.frames_published,
                        (unsigned long long)ms.msgs_sent,
                        (unsigned long long)ms.frames_skipped);
            std::printf("               接入过 %llu 个客户端，断开 %llu 个，现在还连着 %d 个；"
                        "收到心跳 %llu 次，丢掉垃圾字节 %llu 个\n",
                        (unsigned long long)ms.clients_total,
                        (unsigned long long)ms.clients_dropped, ms.clients_now,
                        (unsigned long long)ms.heartbeats,
                        (unsigned long long)ms.bad_packets);
            if (ms.controls_applied > 0 || ms.controls_rejected > 0) {
                std::printf("               阈值下发：生效 %llu 次，被拒 %llu 次\n",
                            (unsigned long long)ms.controls_applied,
                            (unsigned long long)ms.controls_rejected);
            }
        }
        std::puts("======================================");

        if (pipeline.failed()) {
            std::fprintf(stderr, "\n[FAIL] %s\n", pipeline.fail_reason().c_str());
            return 1;
        }
        return 0;
    } catch (const std::exception& ex) {
        std::fprintf(stderr, "[FAIL] %s\n", ex.what());
        return 1;
    }
}
