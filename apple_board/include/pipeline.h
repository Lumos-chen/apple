#pragma once

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "apple_types.h"
#include "backend.h"
#include "image.h"
#include "mailbox.h"
#include "overlay.h"
#include "postprocess.h"

namespace apple {

using Clock = std::chrono::steady_clock;

// 三线程流水线：
//
//   [采集] --邮箱A--> [推理] --邮箱B--> [取流]
//    30 fps            letterbox            写 FIFO / 存盘
//    立刻归还驱动      rknn_run             编码推流
//                      postprocess + 画框
//
// 两个邮箱都是**单槽**。30 fps 采集 + 15 fps 推理时，邮箱 A 会把每个推理
// 周期里多出来的那一帧丢掉 —— 这就是要的"丢过时帧"，而且是结构自带的，
// 不用另写队列管理逻辑（写队列反而会让延迟无界增长，见 mailbox.h）。
//
// 三个线程**同一份源码在 PC 和板子上编译**。板端特有的只是两个接口的实现
// （IFrameSource 用 V4L2，IFrameSink 写 FIFO 给 gst-launch），
// 线程/丢帧/统计这些逻辑在 WSL 上用文件源就能完整验证。

// 帧的来源。板端是 V4L2 摄像头，PC 上是文件（让流水线能离线跑通）。
class IFrameSource {
public:
    virtual ~IFrameSource() = default;

    // 取下一帧。**必须填拥有型的 Image** —— 采集线程要立刻归还驱动缓冲，
    // 不能把指向 V4L2 mmap 内存的指针传出这个函数。
    // 结束或出错返回 false。
    virtual bool next(Image& out) = 0;

    // 让阻塞中的 next() 尽快返回 false。从别的线程调（比如收到 Ctrl-C）。
    virtual void stop() {}

    virtual std::string describe() const = 0;
};

// 帧的去处。板端是 FIFO -> gst-launch，PC 上是存盘或空跑。
class IFrameSink {
public:
    virtual ~IFrameSink() = default;

    // 写一帧。返回 false 表示下游断了（FIFO 读端退出之类），流水线可以收工。
    virtual bool write(const Image& img) = 0;

    virtual std::string describe() const = 0;
};

// 一帧的**检测结果**（不含图像本体）。
//
// 为什么单独有一条通道，而不是把框塞进 Frame 跟图一起走：
//   1) Frame 要过「推理 -> 取流」那个**单槽覆盖邮箱**。取流一慢（比如
//      客户端跟不上），Frame 就被覆盖丢弃 —— 图像可以丢（永远显示最新的就对），
//      但按 frame_id 设计的元数据不该跟着悄悄缺帧；
//   2) 图像本身可能根本没人看（sink null），而元数据还是要发出去的。
// 所以在推理线程里**直接投递**，不走 Frame 那条路。
struct MetaFrame {
    FrameSeq seq = 0;               // 和 Frame::seq 是同一个号，用来对齐视频帧
    std::int64_t capture_ts_ms = 0; // 采集时刻（steady_clock 起的毫秒数）
    int image_width = 0;            // 检测框所在的原图坐标系
    int image_height = 0;
    std::vector<Detection> detections;   // 坐标已是原图坐标（postprocess 反 letterbox 过了）
};

// 元数据的去处。板端是 MetaServer（TCP），PC 上是空跑。
//
// ⚠️ publish() 是**在推理线程里**调的：实现必须非阻塞，慢客户端不能拖住推理。
//    正确的做法参考 MjpegServer —— 每客户端一个单槽，publish 只做一次 memcpy。
class IMetaSink {
public:
    virtual ~IMetaSink() = default;

    virtual void publish(const MetaFrame& frame) = 0;

    virtual std::string describe() const = 0;
};

struct PipelineConfig {
    int input_size = 640;
    PostConfig post;
    OverlayStyle overlay;

    int report_interval_ms = 1000;   // 多久打一行统计

    // CPU 亲和性。板子上 4 小核(0-3) + 4 大核(4-7)：
    // 采集和推流是 IO 密集，钉小核；推理是计算密集，钉大核。
    // PC 上默认关掉 —— 你 WSL 的核数和编号跟板子不一样，钉了反而添乱。
    bool pin_cpu = false;
    int capture_cpu_last = 3;
    int infer_cpu_first = 4;

    // 测试用：给推理人为加延时。用来在没有真 NPU 的 PC 上验证"过供给时
    // 邮箱会不会正确丢帧"。0 = 关。
    int fake_infer_ms = 0;

    // 跑到多少帧就停（0 = 一直跑到源结束）。
    std::uint64_t max_frames = 0;
};

struct PipelineStats {
    // 采集
    std::uint64_t captured = 0;
    double capture_ms = 0.0;         // 均值
    // 推理
    std::uint64_t inferred = 0;
    double preprocess_ms = 0.0;
    double infer_ms = 0.0;
    double postprocess_ms = 0.0;
    double overlay_ms = 0.0;
    std::uint64_t total_detections = 0;
    // 取流
    std::uint64_t streamed = 0;
    double stream_ms = 0.0;
    // 邮箱（丢帧就在这两个数里）
    std::uint64_t dropped_capture_to_infer = 0;
    std::uint64_t dropped_infer_to_stream = 0;
    // 端到端：采集拿到帧 -> 取流写完，只统计真正走完全程的那些帧
    double e2e_ms_mean = 0.0;
    double e2e_ms_p95 = 0.0;
    double e2e_ms_max = 0.0;
    // 稳定后的实际帧率
    double fps_capture = 0.0;
    double fps_infer = 0.0;
    double fps_stream = 0.0;
    double elapsed_s = 0.0;
};

class Pipeline {
public:
    Pipeline(IFrameSource& source, IBackend& backend, IFrameSink& sink, PipelineConfig cfg = {});
    ~Pipeline();

    Pipeline(const Pipeline&) = delete;
    Pipeline& operator=(const Pipeline&) = delete;

    // 阻塞跑完（源结束 / max_frames / 有人调 stop()）。
    void run();

    // 从别的线程（信号处理、Ctrl-C）调。幂等。
    void stop();

    bool stopped() const { return stop_.load(); }

    // 跑完再看。跑的过程中想看进度就读打印出来的那几行。
    PipelineStats stats() const;

    // 有没有出错。run() 结束后看这个决定退出码。
    bool failed() const { return failed_.load(); }
    std::string fail_reason() const;

    // 元数据出口。**必须在 run() 之前设置**（run() 之后改它没有意义，
    // 而且会变成对推理线程的数据竞争）。传 nullptr 关掉。
    // 非拥有，和 source_/sink_ 一样，调用方保证活得比 Pipeline 长。
    void set_meta_sink(IMetaSink* sink) { meta_ = sink; }

    // 后处理阈值的热更新。**这是给别的线程调的**（板端是 TCP 控制通道：
    // Qt 端拖滑块 -> 板端改阈值），所以必须走锁。
    //
    // 为什么不能直接暴露 cfg_.post 的引用：infer_loop 每帧都要读它，
    // 而读的地方在热路径上。原来的写法是**无锁读** —— 单线程时没问题，
    // 一旦有第二个线程来写就是数据竞争（PostConfig 是个结构体，
    // 不是单个原子量，撕裂读出来的是"一半新一半旧"的阈值组合）。
    PostConfig post_config() const;
    void set_post_config(const PostConfig& post);

private:
    void capture_loop();
    void infer_loop();
    void stream_loop();
    void report_loop();

    void set_fail(const std::string& why);

    struct Frame {
        Image image;
        Clock::time_point captured_at{};
        FrameSeq seq = 0;
    };

    IFrameSource& source_;
    IBackend& backend_;
    IFrameSink& sink_;
    PipelineConfig cfg_;

    // 元数据出口。只在 run() 之前写，之后只读 —— 所以不用锁
    // （run() 之后的写会由 set_meta_sink 的调用方自己负责不要做）。
    IMetaSink* meta_ = nullptr;

    // 只保护 cfg_.post。别的字段仍然是"构造完就不动"的语义。
    mutable std::mutex post_mu_;

    LatestFrameMailbox<Frame> to_infer_;
    LatestFrameMailbox<Frame> to_stream_;

    std::atomic<bool> stop_{false};
    std::atomic<bool> failed_{false};
    mutable std::mutex fail_mu_;
    std::string fail_reason_;

    std::thread th_capture_, th_infer_, th_stream_, th_report_;

    // 各阶段累计值，每个只被一个线程写；报告线程读的时候加锁。
    mutable std::mutex stat_mu_;
    std::uint64_t captured_ = 0;
    double capture_ms_sum_ = 0.0;
    std::uint64_t inferred_ = 0;
    double pre_ms_sum_ = 0.0, infer_ms_sum_ = 0.0, post_ms_sum_ = 0.0, overlay_ms_sum_ = 0.0;
    std::uint64_t det_sum_ = 0;
    std::uint64_t streamed_ = 0;
    double stream_ms_sum_ = 0.0;
    std::uint64_t dropped_a_ = 0;   // 采集->推理 被覆盖
    std::uint64_t dropped_b_ = 0;   // 推理->取流 被覆盖
    std::vector<double> e2e_ms_;    // 端到端延迟样本

    // 每阶段的**起止时刻**。算帧率必须用各自的跨度，不能用"总时长"：
    // 采集跑完 5 秒后推理还要排空 1 秒，用总时长去除会把采集的帧率
    // 从 30 fps 算成 25 fps —— 那个 25 是假的，是被下游拖出来的尾巴。
    Clock::time_point t_start_{};
    Clock::time_point t_first_capture_{}, t_last_capture_{};
    Clock::time_point t_first_infer_{}, t_last_infer_{};
    Clock::time_point t_first_stream_{}, t_last_stream_{};
    bool have_capture_ = false, have_infer_ = false, have_stream_ = false;
};

}  // namespace apple
