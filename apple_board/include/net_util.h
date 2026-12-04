#pragma once

// 两个网络服务（MJPEG-over-HTTP 和元数据 TCP）共用的东西。
//
// 为什么提出来而不是各写一份：下面每个函数都对应一个**踩过的坑**，
// 注释就挂在实现旁边。抄第二份的时候注释一定会丢，而坑不会 ——
// 丢了注释的那份迟早会被人"顺手简化"掉 MSG_NOSIGNAL。

#include <cstddef>
#include <cstdint>
#include <string>

namespace apple {

// 带 MSG_NOSIGNAL 的整段发送。跑完 = 全部发出去，false = 这个对端不行了。
//
// 为什么必须走这个而不是裸 ::send：客户端中途关掉时内核会给进程发 SIGPIPE，
// **默认动作是直接杀进程**。表现是"板子上的程序莫名其妙就没了，没有报错"。
bool send_all(int fd, const void* data, std::size_t n);

// 尽力而为地猜本机对外 IP：建一个 UDP socket 连到公网地址，**不发任何包**，
// 只是让内核按路由表选一个源地址，再 getsockname 读出来。
// 失败返回空串 —— 这只是为了打印一句能让人直接照抄的地址，猜不到不该影响功能。
std::string detect_local_ip();

// 单调毫秒。**超时判断一律用它，不要用 wall clock**：
// 板子没有 RTC 电池、又常年挂在没有外网的热点上，一旦校时跳一下，
// wall clock 的差值就能凭空多出或少了几个小时 —— 表现是心跳"随机掉线"。
std::int64_t now_ms();

}  // namespace apple
