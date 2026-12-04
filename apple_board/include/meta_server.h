#pragma once

// 检测结果的 TCP 服务端（板 -> Qt）。协议见 wire.h。
//
// 和 MJPEG 那条路的分工：
//   MJPEG/RTSP 通道：图像。板端把框**画进去**了，客户端只是显示。
//   这条通道      ：检测结果的结构化数据（类别/分数/坐标/帧号/时间戳）
//                   + 设备状态 + 反向的控制（阈值下发）。
//
// 为什么框要两头都有：图像里的框是"给人看的"，位置对不上任何东西；
// 这条通道给的是**可编程**的数据 —— Qt 端的目标列表、告警统计、
// 以后要接的 MES/数据库都从这里来。而且它不依赖图像通道：
// sink 是 null（根本不推视频）的时候，检测结果照样在发。
//
// 线程模型（和 MjpegServer 是同一套，坑也一样）：
//
//   推理线程                 accept 线程              每客户端 1 个线程
//   ────────                 ──────────               ────────────────
//   publish(meta)
//     ├ 没客户端? → 直接返回（连 JSON 都不拼）
//     └ 拼一次包（所有客户端共用）
//        └ 覆盖每个客户端的槽 ──►  wait 槽有变化 → 取走 → send()
//                                  ↑ 顺手 poll 一下收包（控制命令走这里）
//
// 每个客户端**只有一个槽**，理由和流水线的邮箱一模一样：队列在客户端
// 跟不上时会无界增长，而且越积越旧，最后要么 OOM 要么延迟到没法看。
// 单槽覆盖的话，跟不上的客户端只是**跳过**中间那些帧，永远拿到最新的一帧。

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "pipeline.h"
#include "wire.h"

namespace apple {

class Pipeline;

class MetaServer : public IMetaSink {
public:
    struct Options {
        std::string bind_addr = "0.0.0.0";
        int port = 9000;
        int max_clients = 4;

        // 单个客户端的发送超时：超了就把它踢掉。
        // 没有这个的话，一个拔了网线的客户端能把它的发送线程永久卡住
        // （TCP 的发送窗口满了之后 send 会一直阻塞）。
        int send_timeout_ms = 500;

        // 客户端**一个字节都没发过来**多久算掉线。
        // 客户端每 2 秒发一次心跳，所以 5 秒是很宽的余量。
        // 这个超时是必要的：拔网线时 TCP 不会立刻告诉服务端对端没了，
        // 光靠 recv 返回 0 要等内核重传超时（几十秒到几分钟）。
        int client_idle_timeout_ms = 5000;

        // 状态包（0x02）的发送间隔。0 = 不发。
        int status_interval_ms = 1000;
    };

    struct Stats {
        std::uint64_t clients_total = 0;
        std::uint64_t clients_dropped = 0;
        int clients_now = 0;
        std::uint64_t frames_published = 0;   // 真的发出去的检测结果包
        std::uint64_t frames_skipped = 0;     // 客户端跟不上、被新帧覆盖掉的
        std::uint64_t msgs_sent = 0;
        // 对端发来的数据里**被丢掉的字节数**（CRC 错/魔数错/长度超限）。
        // 不是"坏包个数" —— 重同步逐字节前进，一个坏包会记多次。
        // 见 wire.h 的 bad_packets()。
        std::uint64_t bad_packets = 0;
        std::uint64_t heartbeats = 0;
        std::uint64_t controls_applied = 0;   // 成功应用的阈值下发
        std::uint64_t controls_rejected = 0;  // 参数非法被拒的
    };

    explicit MetaServer(Options opts);
    ~MetaServer() override;

    MetaServer(const MetaServer&) = delete;
    MetaServer& operator=(const MetaServer&) = delete;

    // IMetaSink：**在推理线程里调**，必须非阻塞。
    void publish(const MetaFrame& frame) override;
    std::string describe() const override;

    // 接上流水线：状态包从它读统计，控制包改它的阈值（走 set_post_config，
    // 那条路是加锁的）。**必须在 publish() 开始被调之前接好**（即 run() 之前）。
    void attach(Pipeline& p) { pipeline_ = &p; }

    // 幂等。析构里也会调。
    void stop();

    Stats stats() const;
    std::string url() const;

private:
    struct Client;

    void accept_loop();
    void serve(Client& c);

    // 加锁版的广播。给状态包用（推理线程之外的第二个发送来源）。
    void broadcast(const std::vector<std::uint8_t>& pkt);

    // 从 socket 上尽量多读一轮。返回 false = 这个连接该结束了。
    bool pump_recv(Client& c);

    // 处理一个控制包（0x03 / 0x05），必要时回 ACK / 心跳回应。
    void handle_control(Client& c, const wire::Decoder::Message& msg);

    std::string build_status_json() const;

    void reap();

    Options opts_;
    int listen_fd_ = -1;
    std::string local_ip_;
    Pipeline* pipeline_ = nullptr;   // 非拥有

    std::atomic<bool> stopped_{false};

    // 保护 clients_ 和 stats_。**锁序固定是 mu_ -> client->m**，绝不能反过来：
    // 反过来的话，serve() 结尾（先 c.m 再 mu_）和 stop()（先 mu_ 再 c.m）
    // 就会互相等，是标准的死锁。
    mutable std::mutex mu_;
    std::vector<std::unique_ptr<Client>> clients_;
    Stats stats_;

    std::thread accept_thread_;
};

}  // namespace apple
