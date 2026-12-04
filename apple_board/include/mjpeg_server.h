#pragma once

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "image.h"
#include "jpeg.h"
#include "pipeline.h"

namespace apple {

// MJPEG-over-HTTP：把画好框的帧编成 JPEG，用 multipart/x-mixed-replace 推给
// 浏览器 / VLC / ffmpeg。**零额外依赖** —— 只用 POSIX socket 和已有的 libjpeg。
//
// 为什么先做这个再上 RTSP：
//   RTSP 那条路要 gst-launch + mpph264enc + rtspclientsink + mediamtx 四个东西
//   都装对、都对得上，任何一环出问题都要一层层往下剥。而这个只要板子和电脑
//   在同一网段，浏览器打开 `http://<板子IP>:8080/` 就有画面 ——
//   它是**验证"摄像头→推理→画框→网络"整条链路**最快的方式。
//   链路一旦通了，再把 RTSP 换上只是换 IFrameSink 的实现，前面的都已经被证明是对的。
//
// 和 FifoSink 的分工：
//   FifoSink 往管道里写**裸像素**，编码交给 gst（H.264 硬编，省 CPU，适合正式推流）。
//   这个自己编 JPEG（软编，费一点 CPU），换来的是**不依赖任何外部程序**。
//   两个都在，用 --sink fifo / --sink mjpeg 选。
//
// ⚠️ 每帧 JPEG 编码是**有代价**的（1080p 约 3-6 ms，看质量）。所以没有客户端
//    连着的时候**根本不编** —— 不是"编了再丢掉"。板子上那几毫秒很值钱。
class MjpegServer final : public IFrameSink {
public:
    struct Options {
        std::string bind_addr = "0.0.0.0";
        int port = 8080;
        int quality = 80;        // JPEG 质量。调低能省编码时间，画面会糙
        int max_clients = 4;     // 超过就回 503 立刻关掉，不占资源
        // 单个客户端的**发送**超时。超了就认定它掉线并踢掉。
        // 为什么要这个：客户端断网时 TCP 不会立刻告诉你，send 会一直阻塞。
        // 以前没有它的时候，一个拔了网线的浏览器能让整个取流线程卡在那儿 ——
        // 表现是"整个流卡住"，但根因在一个已经不在的客户端上，很难查。
        int send_timeout_ms = 2000;
    };

    explicit MjpegServer(Options opts);
    ~MjpegServer() override;

    MjpegServer(const MjpegServer&) = delete;
    MjpegServer& operator=(const MjpegServer&) = delete;

    // 流水线的取流线程调这个。**没有客户端时只加一个计数就返回**。
    bool write(const Image& img) override;
    std::string describe() const override;

    // 主动停掉监听并断开所有客户端。析构会自动调，但显式调能早点释放端口。
    void stop();

    // 给用户看的那个"打开这个网址"的地址（尽力而为：探测本机对外 IP）。
    std::string url() const;

    struct Stats {
        std::uint64_t frames_encoded = 0;   // 真的编了 JPEG 的帧数
        std::uint64_t frames_sent = 0;      // 各客户端加起来发出去的帧数
        std::uint64_t frames_skipped = 0;   // 客户端没跟上被覆盖掉的（正常，不是错）
        std::uint64_t clients_total = 0;    // 累计接入过的客户端数
        std::uint64_t clients_dropped = 0;  // 掉线/超时被踢掉的
        int clients_now = 0;
    };
    Stats stats() const;

private:
    struct Client;

    void accept_loop();
    void serve(Client& c);
    void reap();          // 回收已结束的客户端线程（自己加锁，join 在锁外）

    Options opts_;
    JpegCodec codec_;

    int listen_fd_ = -1;
    std::thread accept_thread_;
    std::atomic<bool> stopped_{false};

    mutable std::mutex mu_;                  // 保护下面这些
    std::vector<std::unique_ptr<Client>> clients_;
    std::string local_ip_;
    Stats stats_;
};

}  // namespace apple
