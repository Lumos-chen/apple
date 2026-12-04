// 见 include/net_util.h。这里的每个函数原本都在 mjpeg_server.cpp 里，
// 写元数据服务时第二次需要它们 —— 那就该提出来了。

#include "net_util.h"

#include <arpa/inet.h>
#include <cerrno>
#include <chrono>
#include <cstring>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

namespace apple {

bool send_all(int fd, const void* data, std::size_t n) {
    const char* p = static_cast<const char*>(data);
    std::size_t sent = 0;
    while (sent < n) {
        const ssize_t k = ::send(fd, p + sent, n - sent, MSG_NOSIGNAL);
        if (k > 0) {
            sent += static_cast<std::size_t>(k);
            continue;
        }
        if (k < 0 && errno == EINTR) continue;
        // EAGAIN/EWOULDBLOCK（设了发送超时之后，超时走这条）和别的错误
        // 都当成"这个客户端不行了"。慢客户端不该拖住流水线。
        return false;
    }
    return true;
}

std::string detect_local_ip() {
    const int fd = ::socket(AF_INET, SOCK_DGRAM, 0);
    if (fd < 0) return {};

    sockaddr_in dst{};
    dst.sin_family = AF_INET;
    dst.sin_port = htons(53);
    ::inet_pton(AF_INET, "8.8.8.8", &dst.sin_addr);

    std::string ip;
    if (::connect(fd, reinterpret_cast<sockaddr*>(&dst), sizeof(dst)) == 0) {
        sockaddr_in me{};
        socklen_t len = sizeof(me);
        if (::getsockname(fd, reinterpret_cast<sockaddr*>(&me), &len) == 0) {
            char buf[INET_ADDRSTRLEN] = {0};
            if (::inet_ntop(AF_INET, &me.sin_addr, buf, sizeof(buf)) != nullptr) {
                ip = buf;
            }
        }
    }
    ::close(fd);
    return ip;
}

std::int64_t now_ms() {
    return std::chrono::duration_cast<std::chrono::milliseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace apple
