// MJPEG-over-HTTP 服务端。见 include/mjpeg_server.h 里的整体说明。
//
// 线程模型（和一个客户端一条线程，但**每个客户端只有 1 个帧槽**）：
//
//   流水线取流线程                    每个客户端的发送线程
//   ────────────────                  ──────────────────
//   write(img)
//     ├ 没客户端? → 直接返回（不编 JPEG）
//     └ 编一次 JPEG（所有客户端共用）
//        └ 覆盖每个客户端的槽 ────►    wait 槽有变化 → 取走 → send()
//
// 为什么每客户端**只有一个槽**而不是队列：和采集→推理那一跳是同一个道理。
// 队列在客户端跟不上时会无界增长，而且越积越旧 —— 表现是"画面越来越延迟"，
// 最后要么 OOM 要么延迟到没法看。单槽覆盖的话，跟不上的客户端只会**跳过**
// 中间那些帧，永远显示最新的一帧，延迟被钉死在一个发送周期内。
// 被覆盖掉的帧记在 frames_skipped 里，那是"正常丢帧"，不是错误。

#include "mjpeg_server.h"

#include "net_util.h"   // send_all / detect_local_ip（和 MetaServer 共用）

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <ctime>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <stdexcept>
#include <sys/socket.h>
#include <unistd.h>

namespace apple {
namespace {

constexpr const char* kBoundary = "appleframe";

JpegCodec make_codec(const MjpegServer::Options& o) {
    JpegCodec::Options j;
    j.quality = o.quality;
    return JpegCodec(j);
}

// 首页。浏览器打开 http://<板子IP>:8080/ 就靠它把人引到流上 ——
// 否则用户看到的是一堆 JPEG 二进制，会以为坏了。
constexpr const char* kIndexHtml =
    "<!doctype html><html><head><meta charset=\"utf-8\">"
    "<title>apple_board</title></head>"
    "<body style=\"margin:0;background:#111;color:#ddd;font:14px sans-serif\">"
    "<p style=\"padding:8px\">apple_board MJPEG（<span id=\"s\">连接中…</span>）</p>"
    "<img src=\"/live\" style=\"width:100%;height:auto\">"
    "<script>const i=document.querySelector('img');"
    "i.onload=()=>document.getElementById('s').textContent="
    "i.naturalWidth+'x'+i.naturalHeight;"
    "i.onerror=()=>document.getElementById('s').textContent='断开';</script>"
    "</body></html>";

// send_all() / detect_local_ip() 原本住在这个匿名命名空间里，
// 现在搬去了 net_util.cpp —— 元数据服务（MetaServer）要用同一份。
// 那里面带着"为什么必须 MSG_NOSIGNAL"的完整说明。

}  // namespace

// 一个客户端。发送线程是它自己的，槽（jpeg + seq）由 publish 一侧覆盖。
struct MjpegServer::Client {
    int fd = -1;
    std::thread th;

    std::mutex m;
    std::condition_variable cv;
    std::vector<std::uint8_t> jpeg;   // 最新一帧的 JPEG 字节
    bool has = false;                 // jpeg 里有没有还没被取走的帧
    std::uint64_t seq = 0;            // publish 递增
    std::uint64_t served = 0;         // 发送线程已取走的序号
    std::atomic<bool> done{false};
};

MjpegServer::MjpegServer(Options opts) : opts_(opts), codec_(make_codec(opts)) {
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
        throw std::runtime_error("--mjpeg-bind 不是合法的 IPv4 地址: " + opts_.bind_addr);
    }
    if (::bind(listen_fd_, reinterpret_cast<sockaddr*>(&addr), sizeof(addr)) < 0) {
        const std::string why = std::strerror(errno);
        ::close(listen_fd_);
        listen_fd_ = -1;
        throw std::runtime_error("bind " + opts_.bind_addr + ":" +
                                 std::to_string(opts_.port) + " 失败: " + why +
                                 "（端口被占？换个 --mjpeg-port）");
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

MjpegServer::~MjpegServer() {
    stop();
    if (accept_thread_.joinable()) accept_thread_.join();

    // ⚠️ **必须把客户端线程 join 掉**。Client 里有个 std::thread 成员，
    //    它析构时如果还 joinable，C++ 会直接 std::terminate ——
    //    整个程序无栈可查地死掉，报的是 "terminate called without an
    //    active exception"。而干净的退出路径（跑够帧数收工）正好会走到这儿，
    //    所以这个坑一定会踩到，不是"万一"。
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

void MjpegServer::stop() {
    stopped_.store(true);
    std::lock_guard<std::mutex> lk(mu_);
    for (auto& c : clients_) {
        c->done.store(true);
        c->cv.notify_all();
        // shutdown 而不是 close：让阻塞在 send 里的线程立刻醒过来。
        // fd 由发送线程自己关（只有它知道什么时候不用了），所以这里
        // 要和它抢一把 c->m —— 否则可能 shutdown 到一个已经被 close、
        // 而且号码已经被别的线程复用了的 fd 上，那后果就不只是"关错连接"了。
        // 锁序固定是 mu_ -> c->m（write() 也是这个顺序），不会反过来。
        std::lock_guard<std::mutex> cl(c->m);
        if (c->fd >= 0) ::shutdown(c->fd, SHUT_RDWR);
    }
}

std::string MjpegServer::url() const {
    const std::string host = local_ip_.empty() ? opts_.bind_addr : local_ip_;
    return "http://" + host + ":" + std::to_string(opts_.port) + "/";
}

std::string MjpegServer::describe() const {
    std::lock_guard<std::mutex> lk(mu_);
    return "MJPEG-over-HTTP " + url() + "（流在 /live，浏览器直接开）";
}

MjpegServer::Stats MjpegServer::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    Stats s = stats_;
    s.clients_now = static_cast<int>(clients_.size());
    return s;
}

bool MjpegServer::write(const Image& img) {
    if (img.empty()) return true;

    // 先看有没有人看。没人看就**连 JPEG 都不编** —— 1080p 一帧要几毫秒，
    // 板子上这几毫秒该留给推理。
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (clients_.empty()) return true;
    }

    std::vector<std::uint8_t> jpeg;
    if (!codec_.encode(img.view(), jpeg)) {
        // 编码失败不该让整条流水线停掉：跳过这一帧就行。
        // （MJPEG 编不出来的情况基本只有内存不够。）
        return true;
    }

    std::lock_guard<std::mutex> lk(mu_);
    ++stats_.frames_encoded;
    for (auto& c : clients_) {
        if (c->done.load()) continue;
        std::lock_guard<std::mutex> cl(c->m);
        // 上一帧还没被这个客户端取走 → 这一帧把它覆盖掉。
        // 覆盖是对的（永远送最新），但**要记一笔** —— 不然"流很卡"
        // 的时候会以为是摄像头或推理的问题。
        if (c->has) ++stats_.frames_skipped;
        c->jpeg = jpeg;
        c->has = true;
        ++c->seq;
        c->cv.notify_one();
    }
    return true;
}

void MjpegServer::accept_loop() {
    while (!stopped_.load()) {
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
            const char* busy = "HTTP/1.1 503 Service Unavailable\r\n"
                               "Content-Length: 0\r\nConnection: close\r\n\r\n";
            send_all(fd, busy, std::strlen(busy));
            ::close(fd);
            std::fprintf(stderr, "[WARN] MJPEG 客户端已满（%d），拒绝 %s\n", opts_.max_clients, ip);
            continue;
        }

        // 不看请求内容（谁连上来都给它流），但**要读一下**：
        // 请求行留在接收缓冲里不会出错，可我们得把 HTTP 请求头吃掉，
        // 否则某些客户端（ffmpeg）会等我们回应我们的请求才继续。
        // 设个短超时，别为一个不说话的对端卡住。
        {
            timeval tv{};
            tv.tv_sec = 0;
            tv.tv_usec = 300 * 1000;
            ::setsockopt(fd, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv));
            char req[512] = {0};
            const ssize_t got = ::recv(fd, req, sizeof(req) - 1, 0);
            // 浏览器要的是首页的话，给 HTML 然后关掉。
            // （只有明确的 /live 才给流 —— 否则连首页都会变成一段不会结束的 JPEG。）
            if (got > 0 && std::strstr(req, "/live") == nullptr) {
                char hdr[256];
                const int hn = std::snprintf(hdr, sizeof(hdr),
                                             "HTTP/1.1 200 OK\r\n"
                                             "Content-Type: text/html; charset=utf-8\r\n"
                                             "Content-Length: %zu\r\n"
                                             "Cache-Control: no-store\r\n\r\n",
                                             std::strlen(kIndexHtml));
                send_all(fd, hdr, static_cast<std::size_t>(hn));
                send_all(fd, kIndexHtml, std::strlen(kIndexHtml));
                ::close(fd);
                continue;
            }
        }

        int one2 = 1;
        ::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one2, sizeof(one2));
        timeval stv{};
        stv.tv_sec = opts_.send_timeout_ms / 1000;
        stv.tv_usec = (opts_.send_timeout_ms % 1000) * 1000;
        ::setsockopt(fd, SOL_SOCKET, SO_SNDTIMEO, &stv, sizeof(stv));

        auto c = std::make_unique<Client>();
        c->fd = fd;
        Client* raw = c.get();
        {
            std::lock_guard<std::mutex> lk(mu_);
            ++stats_.clients_total;
            clients_.push_back(std::move(c));
        }
        std::fprintf(stderr, "[INFO] MJPEG 客户端接入: %s:%d\n", ip, ntohs(peer.sin_port));
        raw->th = std::thread([this, raw] { serve(*raw); });
    }
}

void MjpegServer::serve(Client& c) {
    // 头部一次发完。之后就是无限多段，没有 Content-Length —— 这正是
    // multipart/x-mixed-replace 的用法：连接一直开着，每段自己带长度。
    char hdr[320];
    const int hn = std::snprintf(hdr, sizeof(hdr),
                                 "HTTP/1.1 200 OK\r\n"
                                 "Cache-Control: no-store, no-cache, must-revalidate\r\n"
                                 "Pragma: no-cache\r\n"
                                 "Content-Type: multipart/x-mixed-replace; boundary=%s\r\n"
                                 "\r\n",
                                 kBoundary);
    if (!send_all(c.fd, hdr, static_cast<std::size_t>(hn))) {
        c.done.store(true);
    }

    while (!c.done.load()) {
        std::vector<std::uint8_t> frame;
        {
            std::unique_lock<std::mutex> lk(c.m);
            c.cv.wait_for(lk, std::chrono::milliseconds(200), [&] {
                return c.seq != c.served || c.done.load();
            });
            if (c.done.load()) break;
            if (c.seq == c.served) continue;   // 只是等超时了，还没有新帧
            c.served = c.seq;
            frame.swap(c.jpeg);
            c.has = false;
        }

        char part[128];
        const int pn = std::snprintf(part, sizeof(part),
                                     "\r\n--%s\r\nContent-Type: image/jpeg\r\n"
                                     "Content-Length: %zu\r\n\r\n",
                                     kBoundary, frame.size());
        if (!send_all(c.fd, part, static_cast<std::size_t>(pn)) ||
            !send_all(c.fd, frame.data(), frame.size())) {
            break;   // 掉线 / 太慢超时
        }
        std::lock_guard<std::mutex> lk(mu_);
        ++stats_.frames_sent;
    }

    c.done.store(true);
    {
        // 关 fd 要和 stop() 里的 shutdown 串起来（见那边的说明）。
        // 注意这里**只拿 c.m**：先拿 mu_ 再拿 c.m 是全局的锁序，
        // 反过来一定死锁。
        std::lock_guard<std::mutex> cl(c.m);
        if (c.fd >= 0) {
            ::close(c.fd);
            c.fd = -1;
        }
    }
    std::lock_guard<std::mutex> lk(mu_);
    ++stats_.clients_dropped;
}

// 收掉已经结束的客户端线程。
//
// ⚠️ **join 必须在放掉 mu_ 之后做**（这里原来不是，是个真 bug）：
//
//      serve() 的最后一句是 `lock_guard lk(mu_); ++stats_.clients_dropped;`
//      —— 它要拿 mu_。而原来这里是握着 mu_ 去 join 它，就是
//      "A 拿着锁等 B 结束，B 在等 A 手里的锁" —— 死锁。
//
//    触发窗口很窄（客户端恰好在这个循环执行期间结束），但 accept 循环每
//    200 ms 就走一次 reap，板子上一连跑几个小时、浏览器反复刷新，
//    是必然会撞上的。撞上之后的表现是"画面卡住、日志停住、Ctrl-C 也没用"——
//    而这类"看起来像卡死但其实是死锁"的现象最难查。
//
//    所以：锁内只把结束的**摘出来**，锁外再 join。
//    （写 MetaServer 时照着这份抄，抄到这个模式才回头发现的。见那边的同名函数。）
void MjpegServer::reap() {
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
