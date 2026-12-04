#include "pipeline.h"

#include <algorithm>
#include <cmath>
#include <cstdio>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#endif

#include "letterbox.h"

namespace apple {
namespace {

double ms_between(Clock::time_point a, Clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

#if defined(__linux__)
// 把当前线程钉在一段 CPU 上。板子上是 4 小核(0-3) + 4 大核(4-7)：
// 采集/推流走小核，推理走大核 —— 沿用已有工程 detect_realtime.py 的结论。
//
// 失败不报错也不中断：容器里、核数不够、权限不足都会失败，
// 那时退化成"系统自己调度"，比直接崩掉合理。
void pin_current_thread(int first, int last) {
    if (last < first) return;
    cpu_set_t set;
    CPU_ZERO(&set);
    const int ncpu = static_cast<int>(std::thread::hardware_concurrency());
    for (int c = first; c <= last; ++c) {
        if (ncpu <= 0 || c < ncpu) {
            CPU_SET(c, &set);
        }
    }
    pthread_setaffinity_np(pthread_self(), sizeof(set), &set);
}
#else
void pin_current_thread(int, int) {}
#endif

double percentile(std::vector<double> v, double p) {
    if (v.empty()) return 0.0;
    std::sort(v.begin(), v.end());
    const std::size_t i = static_cast<std::size_t>(p * (v.size() - 1) + 0.5);
    return v[std::min(i, v.size() - 1)];
}

}  // namespace

Pipeline::Pipeline(IFrameSource& source, IBackend& backend, IFrameSink& sink, PipelineConfig cfg)
    : source_(source), backend_(backend), sink_(sink), cfg_(std::move(cfg)) {}

Pipeline::~Pipeline() {
    stop();
    // 线程对象必须 join 掉，否则 std::thread 析构时会 terminate。
    if (th_capture_.joinable()) th_capture_.join();
    if (th_infer_.joinable()) th_infer_.join();
    if (th_stream_.joinable()) th_stream_.join();
    if (th_report_.joinable()) th_report_.join();
}

void Pipeline::set_fail(const std::string& why) {
    {
        std::lock_guard<std::mutex> lk(fail_mu_);
        if (!failed_.load()) {
            fail_reason_ = why;
        }
    }
    failed_ = true;
    stop();
}

std::string Pipeline::fail_reason() const {
    std::lock_guard<std::mutex> lk(fail_mu_);
    return fail_reason_;
}

PostConfig Pipeline::post_config() const {
    std::lock_guard<std::mutex> lk(post_mu_);
    return cfg_.post;
}

void Pipeline::set_post_config(const PostConfig& post) {
    std::lock_guard<std::mutex> lk(post_mu_);
    cfg_.post = post;
}

void Pipeline::stop() {
    if (stop_.exchange(true)) return;
    source_.stop();     // 让阻塞中的 next() 醒过来
    to_infer_.close();  // 让阻塞中的 acquire() 醒过来
    to_stream_.close();
}

void Pipeline::run() {
    t_start_ = Clock::now();
    th_capture_ = std::thread([this] { capture_loop(); });
    th_infer_ = std::thread([this] { infer_loop(); });
    th_stream_ = std::thread([this] { stream_loop(); });
    th_report_ = std::thread([this] { report_loop(); });

    th_capture_.join();
    // 采集结束了不代表下游做完了：还要等推理把已经拿到的帧处理完、取流写完。
    // 靠 close() 让下游自然退出，而不是直接 stop() 把它们砍掉 ——
    // 直接砍会丢掉最后几帧，看起来像"漏检"。
    to_infer_.close();
    th_infer_.join();
    to_stream_.close();
    th_stream_.join();

    stop_ = true;
    if (th_report_.joinable()) th_report_.join();
}

// ---------------------------------------------------------------------------
void Pipeline::capture_loop() {
    if (cfg_.pin_cpu) {
        pin_current_thread(0, cfg_.capture_cpu_last);
    }
    Frame frame;
    FrameSeq seq = 0;
    while (!stop_.load()) {
        const auto t0 = Clock::now();
        if (!source_.next(frame.image)) {
            break;
        }
        const auto t1 = Clock::now();

        frame.captured_at = t1;
        frame.seq = ++seq;

        {
            std::lock_guard<std::mutex> lk(stat_mu_);
            ++captured_;
            capture_ms_sum_ += ms_between(t0, t1);
            if (!have_capture_) {
                t_first_capture_ = t1;
                have_capture_ = true;
            }
            t_last_capture_ = t1;
        }

        // 发出去就完事 —— 不等待、不重试。槽里有货就覆盖，
        // 被覆盖的那帧就是"过时帧"，正是我们想丢的。
        // 注意 publish 的是整个 Frame（图 + 采集时刻 + seq）：
        // 时间戳要一路带到取流线程，端到端延迟才算得出来。
        if (to_infer_.publish(std::move(frame))) {
            std::lock_guard<std::mutex> lk(stat_mu_);
            ++dropped_a_;
        }
        // frame.image 已经被 move 走了，下一轮 source_.next() 会重新
        // allocate 满 —— 这是有意的：Image 的 vector 复用不到（被 move 走了），
        // 换来的是"下游拿到的东西一定归它自己所有"，不会和采集线程共享缓冲。

        if (cfg_.max_frames && seq >= cfg_.max_frames) {
            break;
        }
    }
    to_infer_.close();
}

void Pipeline::infer_loop() {
    if (cfg_.pin_cpu) {
        pin_current_thread(cfg_.infer_cpu_first, 1023);
    }
    Frame frame;
    FrameSeq last = 0;
    while (true) {
        if (!to_infer_.acquire(frame, last)) {
            break;   // close 了
        }

        const auto t_pre0 = Clock::now();
        // letterbox() 自己就把 meta 填好了（几何的唯一真源），不用再算一遍。
        // 默认输出 RGB —— 相机给的是 BGR，转换在这里发生，正好是喂给模型的那个顺序。
        LetterboxedImage lb = letterbox(frame.image.view(), cfg_.input_size);
        const auto t_pre1 = Clock::now();

        OutputTensor tensor;
        try {
            tensor = backend_.infer(lb);
        } catch (const std::exception& ex) {
            set_fail(std::string("推理失败: ") + ex.what());
            break;
        }
        const auto t_inf1 = Clock::now();

        if (cfg_.fake_infer_ms > 0) {
            std::this_thread::sleep_for(std::chrono::milliseconds(cfg_.fake_infer_ms));
        }

        // 阈值每帧取一次**拷贝**（见 post_config() 的说明）。
        // PostConfig 是 7 个标量，一次拷贝在 23 ms 的推理面前连噪声都算不上。
        const PostConfig post = post_config();

        const auto t_post0 = Clock::now();
        std::vector<Detection> dets = postprocess_auto(
            tensor.ptr(), tensor.channels, tensor.candidates, lb.meta, post);
        const auto t_post1 = Clock::now();

        // 元数据在**这里**发，不是等取流线程 —— 见 pipeline.h 里 MetaFrame 的说明。
        // 放在画框之前：画框是纯粹的显示工作，元数据没必要等它。
        if (meta_ != nullptr) {
            MetaFrame m;
            m.seq = frame.seq;
            m.capture_ts_ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                                  frame.captured_at.time_since_epoch())
                                  .count();
            m.image_width = frame.image.width;
            m.image_height = frame.image.height;
            m.detections = dets;   // 拷一份；下面 draw_detections 不消费 dets，
                                   // 但拷贝的语义更清楚：发出去的东西不该被后续改动影响
            meta_->publish(m);
        }

        // 画框画在**原图**上（相机给的那个尺寸），不是 640 的 letterbox 图 ——
        // 推出去的应该是一张能直接看的画面。反 letterbox 已经在 postprocess 里
        // 做完了，所以 dets 里的坐标就是原图坐标，直接画。
        draw_detections(frame.image, dets, cfg_.overlay);
        const auto t_ov1 = Clock::now();

        {
            std::lock_guard<std::mutex> lk(stat_mu_);
            ++inferred_;
            pre_ms_sum_ += ms_between(t_pre0, t_pre1);
            infer_ms_sum_ += ms_between(t_pre1, t_inf1);
            post_ms_sum_ += ms_between(t_post0, t_post1);
            overlay_ms_sum_ += ms_between(t_post1, t_ov1);
            det_sum_ += dets.size();
            const auto now = Clock::now();
            if (!have_infer_) {
                t_first_infer_ = now;
                have_infer_ = true;
            }
            t_last_infer_ = now;
            // 端到端延迟在取流那一侧记账（写出去才算走完），
            // 这里只负责把 captured_at 一路带过去。
        }

        if (to_stream_.publish(std::move(frame))) {
            std::lock_guard<std::mutex> lk(stat_mu_);
            ++dropped_b_;
        }
    }
    to_stream_.close();
}

void Pipeline::stream_loop() {
    if (cfg_.pin_cpu) {
        pin_current_thread(0, cfg_.capture_cpu_last);
    }
    Frame frame;
    FrameSeq last = 0;
    while (true) {
        if (!to_stream_.acquire(frame, last)) {
            break;
        }
        const auto t0 = Clock::now();
        const bool ok = sink_.write(frame.image);
        const auto t1 = Clock::now();

        {
            std::lock_guard<std::mutex> lk(stat_mu_);
            ++streamed_;
            stream_ms_sum_ += ms_between(t0, t1);
            e2e_ms_.push_back(ms_between(frame.captured_at, t1));
            if (!have_stream_) {
                t_first_stream_ = t1;
                have_stream_ = true;
            }
            t_last_stream_ = t1;
        }
        if (!ok) {
            // 下游断了（比如 VLC 关掉了、gst-launch 退了）。
            // 不当作错误 —— 推流断了让用户重连就行，不该把整个检测停掉。
            break;
        }
    }
}

void Pipeline::report_loop() {
    const auto interval = std::chrono::milliseconds(std::max(100, cfg_.report_interval_ms));
    while (!stop_.load()) {
        std::this_thread::sleep_for(interval);
        if (stop_.load()) break;

        const PipelineStats s = stats();
        std::printf("[%6.1fs] 采集 %5.1f fps | 推理 %5.1f fps | 推流 %5.1f fps | "
                    "推理 %.1fms | 端到端 %.0fms | 丢帧 %llu/%llu\n",
                    s.elapsed_s, s.fps_capture, s.fps_infer, s.fps_stream, s.infer_ms,
                    s.e2e_ms_mean,
                    static_cast<unsigned long long>(s.dropped_capture_to_infer),
                    static_cast<unsigned long long>(s.dropped_infer_to_stream));
        std::fflush(stdout);
    }
}

// ---------------------------------------------------------------------------
PipelineStats Pipeline::stats() const {
    PipelineStats s;
    std::lock_guard<std::mutex> lk(stat_mu_);
    const double sec = std::max(1e-6, std::chrono::duration<double>(Clock::now() - t_start_).count());

    s.captured = captured_;
    s.capture_ms = captured_ ? capture_ms_sum_ / static_cast<double>(captured_) : 0.0;
    s.inferred = inferred_;
    s.preprocess_ms = inferred_ ? pre_ms_sum_ / static_cast<double>(inferred_) : 0.0;
    s.infer_ms = inferred_ ? infer_ms_sum_ / static_cast<double>(inferred_) : 0.0;
    s.postprocess_ms = inferred_ ? post_ms_sum_ / static_cast<double>(inferred_) : 0.0;
    s.overlay_ms = inferred_ ? overlay_ms_sum_ / static_cast<double>(inferred_) : 0.0;
    s.total_detections = det_sum_;
    s.streamed = streamed_;
    s.stream_ms = streamed_ ? stream_ms_sum_ / static_cast<double>(streamed_) : 0.0;
    s.dropped_capture_to_infer = dropped_a_;
    s.dropped_infer_to_stream = dropped_b_;

    if (!e2e_ms_.empty()) {
        double sum = 0.0;
        for (double v : e2e_ms_) sum += v;
        s.e2e_ms_mean = sum / static_cast<double>(e2e_ms_.size());
        s.e2e_ms_p95 = percentile(e2e_ms_, 0.95);
        s.e2e_ms_max = *std::max_element(e2e_ms_.begin(), e2e_ms_.end());
    }

    // 每阶段用**自己**的起止跨度算帧率，见 pipeline.h 里那几行的说明。
    s.elapsed_s = sec;
    auto stage_fps = [](std::uint64_t n, Clock::time_point a, Clock::time_point b,
                        bool have) -> double {
        if (!have || n < 2) return 0.0;
        const double span = std::chrono::duration<double>(b - a).count();
        // n 帧之间有 n-1 个间隔，用间隔数除才对得上"帧率"的定义
        return span > 1e-9 ? static_cast<double>(n - 1) / span : 0.0;
    };
    s.fps_capture = stage_fps(captured_, t_first_capture_, t_last_capture_, have_capture_);
    s.fps_infer = stage_fps(inferred_, t_first_infer_, t_last_infer_, have_infer_);
    s.fps_stream = stage_fps(streamed_, t_first_stream_, t_last_stream_, have_stream_);
    return s;
}

}  // namespace apple
