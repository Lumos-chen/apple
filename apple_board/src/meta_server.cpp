// 检测结果 TCP 服务端。整体说明和线程模型见 include/meta_server.h。
//
// 这个文件的骨架是照着 mjpeg_server.cpp 写的 —— 那里面的每一条
// （poll 收连接、shutdown 不是 close、MSG_NOSIGNAL、join 顺序、锁序）
// 都是踩出来的，不是设计出来的。改这里之前先看那份的注释。

#include "meta_server.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

#include "net_util.h"

namespace apple {
namespace {

std::string build_detections_json(const MetaFrame& f) {
    std::string s;
    s.reserve(160 + f.detections.size() * 96);

    char head[128];
    std::snprintf(head, sizeof(head),
                  "{\"seq\":%llu,\"ts_ms\":%lld,\"w\":%d,\"h\":%d,\"count\":%zu,\"dets\":[",
                  static_cast<unsigned long long>(f.seq),
                  static_cast<long long>(f.capture_ts_ms), f.image_width, f.image_height,
                  f.detections.size());
    s += head;

    bool first = true;
    for (const Detection& d : f.detections) {
        if (!first) s += ',';
        first = false;
        // 类别名走字符串拼接而不是 snprintf：名字是从模型配置来的，
        // 万一哪天变长了，snprintf 截断会**悄悄拼出一个语法错误的 JSON**，
        // 而客户端那边表现是"解析失败"，离真因很远。
        s += "{\"c\":" + std::to_string(d.class_id);
        s += ",\"n\":\"" + wire::json_escape(d.class_name) + "\"";

        char tail[128];
        std::snprintf(tail, sizeof(tail),
                      ",\"s\":%.4f,\"x1\":%.1f,\"y1\":%.1f,\"x2\":%.1f,\"y2\":%.1f}",
                      static_cast<double>(d.confidence), static_cast<double>(d.box_xyxy[0]),
                      static_cast<double>(d.box_xyxy[1]), static_cast<double>(d.box_xyxy[2]),
                      static_cast<double>(d.box_xyxy[3]));
        s += tail;
    }
    s += "]}";
    return s;
}

}  // namespace

// 一个客户端。发送线程是它自己的；槽（out + seq）由 publish 一侧覆盖。
//
// 注意 out/has/seq/served 受 m 保护，而 dec/last_rx_ms 只被 serve 线程碰 ——
// 后者不需要锁，但**别顺手挪到 publish 那条路上去**。
struct MetaServer::Client {
    int fd = -1;
    std::thread th;

    std::mutex m;
    std::condition_variable cv;
    std::vector<std::uint8_t> out;   // 待发的最新一包（整包，含头）
    bool has = false;                // out 里有没有还没被取走的包
    std::uint64_t seq = 0;           // publish 递增
    std::uint64_t served = 0;        // 发送线程已取走的序号

    std::atomic<bool> done{false};

    wire::Decoder dec;               // 只归 serve 线程
    std::uint64_t bad_seen = 0;      // 只归 serve 线程（同步进 stats_）
    std::int64_t last_rx_ms = now_ms();
    char peer[64] = {0};
};

MetaServer::MetaServer(Options opts) : opts_(std::move(opts)) {
    if (opts_.port < 1 || opts_.port > 65535) {
        throw std::runtime_error("MetaServer 端口要在 1-65535 之间，收到 " +
                                 std::to_string(opts_.port));
    }

    listen_fd_ = ::socket(AF_INET, SOCK_STREAM, 0);
    if (listen_fd_ < 0) {
        throw std::runtime_error(std::string("socket() 失败: ") + std::strerror(errno));
    }

    // SO_REUSEADDR：不然 Ctrl-C 之后立刻重启会撞上 TIME_WAIT，报
    // "Address already in use"。调试时反复重启，这个体验差别很大。
    int one = 1;
    ::setsockopt(listen_fd_, SOL_SOCKET, SO_REUSEADDR, &one, sizeof(one));

    sockaddr_in addr{};
    addr.sin_family = AF_INET;
    addr.sin_port = htons(static_cast<std::uint16_t>(opts_.port));
    if (::inet_pton(AF_INET, opts_.bind_addr.c_str(), &addr.sin_addr) != 1) {
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("--meta-bind 不是合法的 IPv4 地址: " + opts_.bind_addr);
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        const std::string why = std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("bind " + opts_.bind_addr + ":" +
                                 std::to_string(opts_.port) + " 失败: " + why +
                                 "（端口被占？换个 --meta-port）");
    }
    if (::listen(listen_fd_, 4) < 0) {
        const std::string why = std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("listen() 失败: " + why);
    }

    local_ip_ = detect_local_ip();
    accept_thread_ = std::thread([this] { accept_loop(); });
}

MetaServer::~MetaServer() {
    stop();
    if (accept_thread_.joinable()) accept_thread_.join();

    // ⚠️ **必须把客户端线程 join 掉**。Client 里有个 std::thread 成员，
    //    它析构时如果还 joinable，C++ 会直接 std::terminate ——
    //    整个程序无栈可查地死掉，报的是 "terminate called without an
    //    active exception"。而干净的退出路径（跑够帧数收工）正好会走到这儿。
    //
    //    先 swap 出来、**放掉 mu_ 再 join**：serve() 结尾也要拿 mu_ 记统计，
    //    握着锁等它就是在等一个等锁的线程 —— 死锁。
    std::vector<std::unique_ptr<Client>> remaining;
    {
        std::lock_guard<std::mutex> lk(mu_);
        remaining.swap(clients_);
    }
    for (auto& c : remaining) {
        c->done.store(true);
        c->cv.notify_all();
        if (c->th.joinable()) c->th.join();
    }
    if (listen_fd_ >= 0) {
        ::close(listen_fd_);
        listen_fd_ = -1;
    }
}

void MetaServer::stop() {
    stopped_.store(true);
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& c : clients_) {
        c->done.store(true);
        c->cv.notify_all();
        // shutdown 而不是 close：让阻塞在 send 里的线程立刻醒过来。
        // fd 由发送线程自己关（只有它知道什么时候不用了），所以要跟它抢一把
        // c->m —— 否则可能 shutdown 到一个已经被 close、而且号码已经被别的
        // 线程复用了的 fd 上，那后果就不只是"关错连接"了。
        // 锁序固定是 mu_ -> c->m，不会反过来。
        std::lock_guard<std::mutex> cl(c->m);
        if (c->fd >= 0) ::shutdown(c->fd, SHUT_RDWR);
    }
}

std::string MetaServer::url() const {
    const std::string host = local_ip_.empty() ? opts_.bind_addr : local_ip_;
    return "tcp://" + host + ":" + std::to_string(opts_.port);
}

std::string MetaServer::describe() const {
    return "检测结果 TCP " + url() + "（12 字节头 + CRC16 + JSON 载荷）";
}

MetaServer::Stats MetaServer::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    Stats s = stats_;
    s.clients_now = static_cast<int>(clients_.size());
    return s;
}

// ---------------------------------------------------------------------------
//  发送侧（推理线程）
// ---------------------------------------------------------------------------

void MetaServer::publish(const MetaFrame& frame) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        // 没人连就**连 JSON 都不拼**。拼一个 100 帧的载荷要几十微秒，
        // 板子上这几十微秒该留给推理 —— 和 MjpegServer 不编 JPEG 是同一个理由。
        if (clients_.empty()) return;
    }

    const std::vector<std::uint8_t> pkt =
        wire::encode(wire::MsgType::Detections, build_detections_json(frame));
    broadcast(pkt);

    std::lock_guard<std::mutex> lk(mu_);
    ++stats_.frames_published;
}

void MetaServer::broadcast(const std::vector<std::uint8_t>& pkt) {
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& c : clients_) {
        if (c->done.load()) continue;
        std::lock_guard<std::mutex> cl(c->m);
        // 上一包还没被这个客户端取走 → 这一包把它覆盖掉。
        // 覆盖是对的（永远送最新），但**要记一笔** —— 不然"客户端很卡"的时候
        // 会以为是板端推理慢或者网络差。
        if (c->has) ++stats_.frames_skipped;
        c->out = pkt;
        c->has = true;
        ++c->seq;
        c->cv.notify_one();
    }
}

std::string MetaServer::build_status_json() const {
    std::string s;
    {
        std::lock_guard<std::mutex> lk(mu_);
        s = "{\"clients\":" + std::to_string(clients_.size());
    }

    if (pipeline_ != nullptr) {
        const PipelineStats p = pipeline_->stats();
        char buf[512];
        std::snprintf(buf, sizeof(buf),
                      ",\"fps_cam\":%.1f,\"fps_inf\":%.1f,\"fps_stream\":%.1f"
                      ",\"infer_ms\":%.2f,\"post_ms\":%.2f,\"e2e_ms\":%.1f"
                      ",\"uptime_s\":%.1f,\"dets_total\":%llu,\"drop_a\":%llu,\"drop_b\":%llu",
                      p.fps_capture, p.fps_infer, p.fps_stream, p.infer_ms, p.postprocess_ms,
                      p.e2e_ms_mean, p.elapsed_s,
                      static_cast<unsigned long long>(p.total_detections),
                      static_cast<unsigned long long>(p.dropped_capture_to_infer),
                      static_cast<unsigned long long>(p.dropped_infer_to_stream));
        s += buf;
    }
    s += '}';
    return s;
}

// ---------------------------------------------------------------------------
//  接收侧（每个客户端自己的线程）
// ---------------------------------------------------------------------------

void MetaServer::handle_control(Client& c, const wire::Decoder::Message& msg) {
    switch (msg.type) {
        case wire::MsgType::Heartbeat: {
            {
                std::lock_guard<std::mutex> lk(mu_);
                ++stats_.heartbeats;
            }
            char buf[64];
            std::snprintf(buf, sizeof(buf), "{\"t\":%lld}", static_cast<long long>(now_ms()));
            const std::vector<std::uint8_t> pkt =
                wire::encode(wire::MsgType::HeartbeatAck, buf);
            // **直接发，不走单槽**。走单槽的话，这中间来一包检测结果就会把
            // ACK 覆盖掉，客户端那边表现是"发了心跳但永远等不到回应"，
            // 于是它会以为板端死了、不停重连 —— 而实际上板端活得好好的。
            // 直接发是安全的：这个 fd 只有本线程会写。
            send_all(c.fd, pkt.data(), pkt.size());
            break;
        }

        case wire::MsgType::SetThreshold: {
            double conf = 0.0, iou = 0.0;
            const bool has_conf = wire::json_get_number(msg.payload, "conf", conf);
            const bool has_iou = wire::json_get_number(msg.payload, "iou", iou);

            std::string err;
            if (pipeline_ == nullptr) {
                err = "板端没有接上流水线（--meta-port 配错？）";
            } else if (!has_conf && !has_iou) {
                err = "conf/iou 至少要给一个";
            } else if (has_conf && !(conf >= 0.0 && conf <= 1.0)) {
                err = "conf 要在 0..1 之间，收到 " + std::to_string(conf);
            } else if (has_iou && !(iou > 0.0 && iou <= 1.0)) {
                err = "iou 要在 0..1 之间（不含 0），收到 " + std::to_string(iou);
            }

            if (!err.empty()) {
                {
                    std::lock_guard<std::mutex> lk(mu_);
                    ++stats_.controls_rejected;
                }
                std::fprintf(stderr, "[WARN] 阈值下发被拒: %s\n", err.c_str());
                const std::vector<std::uint8_t> pkt = wire::encode(
                    wire::MsgType::Ack,
                    "{\"ok\":false,\"err\":\"" + wire::json_escape(err) + "\"}");
                send_all(c.fd, pkt.data(), pkt.size());
                break;
            }

            PostConfig pc = pipeline_->post_config();
            if (has_conf) pc.conf_threshold = static_cast<float>(conf);
            if (has_iou) pc.iou_threshold = static_cast<float>(iou);
            pipeline_->set_post_config(pc);

            // 回显**重新读出来**的值，不是我们刚写进去的那个：
            // 万一同时有第二个客户端也在改，回显就该是"实际生效的值"，
            // 而不是"我以为我设成了的值"。这两种在调试时差别很大。
            const PostConfig now = pipeline_->post_config();
            {
                std::lock_guard<std::mutex> lk(mu_);
                ++stats_.controls_applied;
            }
            char buf[128];
            std::snprintf(buf, sizeof(buf),
                          "{\"ok\":true,\"conf\":%.4f,\"iou\":%.4f}",
                          static_cast<double>(now.conf_threshold),
                          static_cast<double>(now.iou_threshold));
            const std::vector<std::uint8_t> pkt = wire::encode(wire::MsgType::Ack, buf);
            send_all(c.fd, pkt.data(), pkt.size());
            std::fprintf(stderr, "[INFO] 阈值下发生效: conf %.3f, iou %.3f\n",
                         static_cast<double>(now.conf_threshold),
                         static_cast<double>(now.iou_threshold));
            break;
        }

        default:
            // 不认识的类型**忽略，不要断连接**。这样以后 Qt 端加了新消息，
            // 老固件也不至于直接掉线 —— 协议升级时这个性质很值钱。
            break;
    }
}

bool MetaServer::pump_recv(Client& c) {
    for (;;) {
        pollfd p{};
        p.fd = c.fd;
        p.events = POLLIN;
        const int r = ::poll(&p, 1, 0);
        if (r == 0) return true;   // 没数据了，等下一轮
        if (r < 0) {
            if (errno == EINTR) continue;
            return false;
        }

        // 先看 POLLIN：对端 half-close 时 POLLIN 和 POLLHUP 会一起置位，
        // 而**缓冲区里可能还有最后一个控制包**。先判 HUP 就会把它丢掉。
        if (!(p.revents & POLLIN)) {
            if (p.revents & (POLLERR | POLLHUP | POLLNVAL)) return false;
            return true;
        }

        std::uint8_t buf[4096];
        const ssize_t n = ::recv(c.fd, buf, sizeof(buf), 0);
        if (n == 0) return false;   // 对端正常关闭
        if (n < 0) {
            if (errno == EINTR) continue;
            if (errno == EAGAIN || errno == EWOULDBLOCK) return true;
            return false;
        }

        c.last_rx_ms = now_ms();
        c.dec.feed(buf, static_cast<std::size_t>(n));

        wire::Decoder::Message m;
        while (c.dec.next(m)) {
            handle_control(c, m);
        }

        if (c.dec.bad_packets() != c.bad_seen) {
            const std::uint64_t delta = c.dec.bad_packets() - c.bad_seen;
            c.bad_seen = c.dec.bad_packets();
            std::lock_guard<std::mutex> lk(mu_);
            stats_.bad_packets += delta;
        }
    }
}

void MetaServer::serve(Client& c) {
    while (!c.done.load()) {
        // ---- 发：等槽里有新包，最多等 100 ms ----
        std::vector<std::uint8_t> pkt;
        bool have = false;
        {
            std::unique_lock<std::mutex> lk(c.m);
            c.cv.wait_for(lk, std::chrono::milliseconds(100),
                          [&] { return c.seq != c.served || c.done.load(); });
            if (c.done.load()) break;
            if (c.seq != c.served) {
                c.served = c.seq;
                pkt.swap(c.out);
                c.has = false;
                have = true;
            }
        }
        if (have) {
            if (!send_all(c.fd, pkt.data(), pkt.size())) break;
            std::lock_guard<std::mutex> lk(mu_);
            ++stats_.msgs_sent;
        }

        // ---- 收：非阻塞，有多少读多少 ----
        // 100 ms 的等待 + 立即读，意味着对方发来的控制命令最多延迟 100 ms
        // 才被处理。对"拖滑块改阈值"来说完全感知不到；
        // 而这个 100 ms 同时是**发送路径的上界等待**，两边兼顾。
        if (!pump_recv(c)) break;

        // ---- 心跳超时 ----
        if (opts_.client_idle_timeout_ms > 0 &&
            now_ms() - c.last_rx_ms > opts_.client_idle_timeout_ms) {
            std::fprintf(stderr, "[WARN] 元数据客户端 %s 静默 %lld ms，断开\n", c.peer,
                         static_cast<long long>(now_ms() - c.last_rx_ms));
            break;
        }
    }

    c.done.store(true);
    {
        // 关 fd 要和 stop() 里的 shutdown 串起来（见那边的说明）。
        // 这里**只拿 c.m**：先 mu_ 再 c.m 是全局锁序，反过来一定死锁。
        std::lock_guard<std::mutex> cl(c.m);
        if (c.fd >= 0) {
            ::close(c.fd);
            c.fd = -1;
        }
    }
    std::lock_guard<std::mutex> lk(mu_);
    ++stats_.clients_dropped;
    std::fprintf(stderr, "[INFO] 元数据客户端断开: %s\n", c.peer);
}

void MetaServer::accept_loop() {
    const std::int64_t status_dt = std::max(0, opts_.status_interval_ms);
    std::int64_t next_status = now_ms() + status_dt;

    while (!stopped_.load()) {
        // ---- 周期性状态包 ----
        // 放在循环开头而不是另起一个线程：accept 这里的 poll 本来就是
        // 200 ms 一轮，1 Hz 的状态发送挂在这上面绰绰有余，还省一个线程。
        if (status_dt > 0 && now_ms() >= next_status) {
            next_status = now_ms() + status_dt;
            bool anyone = false;
            {
                std::lock_guard<std::mutex> lk(mu_);
                anyone = !clients_.empty();
            }
            if (anyone) {
                broadcast(wire::encode(wire::MsgType::Status, build_status_json()));
            }
        }

        // 用 poll 而不是阻塞的 accept：不然 stop() 之后这个线程会一直挂在
        // accept 上，析构里的 join() 就永远不返回 —— 表现是"Ctrl-C 之后
        // 程序不退出，还得再按一次"。给个超时就没事了。
        pollfd p{};
        p.fd = listen_fd_;
        p.events = POLLIN;
        const int r = ::poll(&p, 1, 200);
        if (r <= 0) {
            if (r < 0 && errno == EINTR) continue;
            reap();
            continue;
        }

        sockaddr_in peer{};
        socklen_t plen = sizeof(peer);
        const int fd = ::accept(listen_fd_, reinterpret_cast<sockaddr*>(&peer), &plen);
        if (fd < 0) {
            if (errno == EINTR) continue;
            continue;
        }

        char ip[INET_ADDRSTRLEN] = {0};
        ::inet_ntop(AF_INET, &peer.sin_addr, ip, sizeof(ip));

        reap();   // 见 reap() 里的说明：**绝不能握着 mu_ 去 join**
        int over = 0;
        {
            std::lock_guard<std::mutex> lk(mu_);
            over = static_cast<int>(clients_.size());
        }
        if (over >= opts_.max_clients) {
            // 回一个明确的错误包再关 —— 只 close 的话，客户端只看到
            // "连接被重置"，完全不知道为什么。
            const std::vector<std::uint8_t> pkt = wire::encode(
                wire::MsgType::Ack,
                "{\"ok\":false,\"err\":\"板端元数据客户端已满\"}");
            send_all(fd, pkt.data(), pkt.size());
            ::close(fd);
            std::fprintf(stderr, "[WARN] 元数据客户端已满（%d），拒绝 %s\n",
                         opts_.max_clients, ip);
            continue;
        }

        // 元数据是小包，攒 Nagle 只会白白加几十毫秒的延迟。
        int one2 = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one2, sizeof(one2));

        // 发送超时：拔网线的客户端不能让它的发送线程永久卡在 send 上。
        timeval stv{};
        stv.tv_sec = opts_.send_timeout_ms / 1000;
        stv.tv_usec = (opts_.send_timeout_ms % 1000) * 1000;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

        auto c = std::make_unique<Client>();
        c->fd = fd;
        std::snprintf(c->peer, sizeof(c->peer), "%s:%d", ip, ntohs(peer.sin_port));
        Client* raw = c.get();
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++stats_.clients_total;
            clients_.push_back(std::move(c));
        }
        std::fprintf(stderr, "[INFO] 元数据客户端接入: %s\n", raw->peer);
        raw->th = std::thread([this, raw] { serve(*raw); });
    }
}

// 收掉已经结束的客户端线程。
//
// ⚠️ **join 必须在放掉 mu_ 之后做**。这是从 MjpegServer 抄骨架时发现的一个
//    真 bug（那份也有，已经一起改掉了）：
//
//      serve() 的最后一句是 `lock_guard lk(mu_); ++stats_.clients_dropped;`
//      —— 它要拿 mu_。而如果这里握着 mu_ 去 join 它，就是
//      "A 拿着锁等 B 结束，B 在等 A 手里的锁" —— 死锁。
//
//    触发窗口很窄（客户端恰好在这个循环执行期间结束），但 accept 循环每
//    200 ms 就走一次 reap，板子上一连跑几个小时、客户端反复开关，
//    是必然会撞上的。撞上之后的表现是"整个程序卡住，日志停住，Ctrl-C 也没用"。
//
//    所以：锁内只把结束的**摘出来**，锁外再 join。
void MetaServer::reap() {
    std::vector<std::unique_ptr<Client>> dead;
    {
        std::lock_guard<std::mutex> lk(mu_);
        for (auto it = clients_.begin(); it != clients_.end();) {
            if ((*it)->done.load()) {
                dead.push_back(std::move(*it));
                it = clients_.erase(it);
            } else {
                ++it;
            }
        }
    }
    for (auto& c : dead) {
        if (c->th.joinable()) c->th.join();
    }
}

}  // namespace apple
