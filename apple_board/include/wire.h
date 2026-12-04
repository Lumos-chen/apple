#pragma once

// 二进制协议：定长帧头 + CRC16 + 变长 JSON 载荷。
//
// 这个文件**不碰任何 socket**，全是纯函数 —— 拆包/组包是最容易出错、
// 又最难在联调时定位的那一层（错了的表现是"偶尔少一帧"或者
// "跑十分钟才崩一次"）。做成纯函数就能用单元测试往死里打：
// 逐字节喂、乱插垃圾、改坏一个 bit，都不用起服务端。
//
// 帧格式（网络字节序）：
//
//   偏移   0     2      3       4              8       10       12
//         'A'   'P'    ver=1   payload_len    crc16   rsvd    payload...
//         'A'   'P'
//
//   payload_len : 4 字节大端，**只数载荷**，不含 12 字节头
//   crc16       : 覆盖「整个头（crc 字段本身按 0 参与）+ 载荷」
//   rsvd        : 保留，必须发 0（收的时候不检查，留给以后加标志位）
//
// 为什么要 CRC 而不只靠 TCP：TCP 只保证"要么全对要么断开"，不保证
// 传到用户态的数据没错（内存、驱动、网卡都有可能翻转一个 bit）。
// 而这里的载荷是 JSON，错一个字节可能变成一个**合法但错误**的坐标 ——
// 框画歪了没人会怀疑是网络。所以校验必须做，而且要在解析之前做。
//
// 为什么要长度前缀：TCP 是字节流，一次 recv 可能拿到半包、也可能拿到
// 三包半。**不能假设"一次 recv = 一包"** —— 这是新手写 socket 最常见的
// 错，在本地环回上还测不出来（环回几乎总是一次一包），一上真网络就散架。

#include <cstddef>
#include <cstdint>
#include <string>
#include <vector>

namespace apple {
namespace wire {

constexpr std::uint8_t kMagic0 = 'A';
constexpr std::uint8_t kMagic1 = 'P';
constexpr std::uint8_t kVersion = 1;
constexpr std::size_t kHeaderSize = 12;

// 单包载荷上限。存在的意义是**防一个坏长度字段把内存吃光**：
// 长度字段是攻击者/故障可控的，收到 0xFFFFFFFF 就去 reserve 的话，
// 一个字节的垃圾就能让进程 OOM。超过上限的包按坏包丢掉、逐字节重同步。
constexpr std::uint32_t kMaxPayload = 1U << 20;   // 1 MiB，检测结果几十字节，绰绰有余

// 消息类型。
//
// 板 -> Qt 的用 0x01/0x02/0x06，Qt -> 板 的用 0x03/0x05，
// 0x04 是板对 0x03 的确认。分方向只是为了好读日志，协议本身不强制。
enum class MsgType : std::uint8_t {
    Detections   = 0x01,   // 板 -> Qt：一帧的检测结果
    Status       = 0x02,   // 板 -> Qt：设备状态（周期性）
    SetThreshold = 0x03,   // Qt -> 板：下发 conf / iou
    Ack          = 0x04,   // 板 -> Qt：确认 0x03，回显生效后的值
    Heartbeat    = 0x05,   // Qt -> 板：我还活着
    HeartbeatAck = 0x06,   // 板 -> Qt：收到心跳
};

const char* msg_type_name(MsgType t);

// ---------------------------------------------------------------------------
//  CRC16-CCITT (poly 0x1021, init 0xFFFF, 不反转/不异或)
// ---------------------------------------------------------------------------
//
// 选 CCITT 而不是 Modbus/ARC：它是这个参数组里最常见的一个，
// 拿任何在线计算器都能对（单元测试里就钉了一组已知向量）。
// 多项式本身对 12+几十字节的短包来说差别不大。
std::uint16_t crc16_update(std::uint16_t crc, std::uint8_t byte);
std::uint16_t crc16(const std::uint8_t* data, std::size_t n);

// 整个包的 CRC：**头里的 crc 字段按 0 参与计算**。
// 这样发送端可以先把 crc 填 0、算完再回填，接收端把收到的 crc 置 0
// 再算一遍就能比对 —— 不用把 crc 字段排除在外，少一处特例。
std::uint16_t crc16_packet(const std::uint8_t* packet, std::size_t total);

// ---------------------------------------------------------------------------
//  组包
// ---------------------------------------------------------------------------

// 拼一个完整的包。载荷超长会抛 std::invalid_argument
// （宁可编不出包，也不要悄悄发一个半截的出去）。
std::vector<std::uint8_t> encode(MsgType type, const std::string& payload);

// ---------------------------------------------------------------------------
//  拆包
// ---------------------------------------------------------------------------
//
// 累积缓冲 + 状态机。用法：socket 上一收到字节就 feed()，然后反复 next()
// 直到返回 false。
//
//    wire::Decoder d;
//    d.feed(buf, n);
//    wire::Message m;
//    while (d.next(m)) { ...处理... }
//
// **坏包的处理方式是"逐字节前进一位再重新找魔数"**，不是"丢掉整个缓冲区"。
// 理由：缓冲区里坏包后面很可能就跟着一个完好的包（比如对端重启，
// 旧连接的最后半包卡在中间）。整块丢掉会把好包一起扔掉，
// 表现就是"重连之后要等好几秒才有数据"。
class Decoder {
public:
    struct Message {
        MsgType type{};
        std::string payload;
    };

    void feed(const std::uint8_t* data, std::size_t n);
    void feed(const std::vector<std::uint8_t>& v) { feed(v.data(), v.size()); }

    // 取出下一个完整且校验通过的包。没有就返回 false（不是错误，
    // 只是"还没收全"）。取完之后缓冲区里那一段就被消费掉了。
    bool next(Message& out);

    std::size_t buffered() const { return buf_.size() - pos_; }

    // **被跳过的字节数**，不是"坏包个数"。
    //
    // 重同步是逐字节往前找的，所以一个坏包会产生多次计数、一段 N 字节的
    // 垃圾会产生 N 次。名字（和它对应的那个统计字段）是从 MjpegServer
    // 沿用下来的说法，值本身的含义是"丢了多少字节的垃圾"。
    // 判"链路健康"要看它是不是**持续增长**：偶发几个是正常的（对端重启时
    // 旧连接的残包），一直在涨才是真的有问题。
    std::uint64_t bad_packets() const { return bad_; }

    void clear();

private:
    // 把已经消费掉的前缀挪掉，免得长跑之后缓冲区一直涨。
    void compact();

    std::vector<std::uint8_t> buf_;
    std::size_t pos_ = 0;       // 下一个待解析字节在 buf_ 里的下标
    std::uint64_t bad_ = 0;     // 魔数不对 / 版本不对 / 长度超限 / CRC 错
                                // 每跳过一个字节 +1，见 bad_packets() 的说明
};

// ---------------------------------------------------------------------------
//  极简 JSON
// ---------------------------------------------------------------------------
//
// 只做两件事：**取一个顶层键的数值**、**拼字符串时转义**。
// 不引 nlohmann 之类：本工程为了交叉编译把依赖压得很紧
// （见 README「主动避开 OpenCV / RGA / FFmpeg」），
// 而板端真正需要解的就 `{"conf":0.3,"iou":0.45}` 这一种。
//
// 局限（写清楚，免得以后有人拿它当通用解析器用）：
//   - 不做嵌套查找，只在**任意深度**上找第一个键名匹配的（对我们够用，
//     而且反而更宽容）；
//   - 不支持字符串值里的转义引号（数值解析用不到）；
//   - 数值支持 正负号/小数/指数，其他形式（true/null/字符串）返回 false。

// 找 "key" 后面跟着的数值。找到返回 true 并写入 out。
bool json_get_number(const std::string& json, const char* key, double& out);
bool json_get_int(const std::string& json, const char* key, long long& out);

// 拼 JSON 字符串值时用（转义 " 和 \ 以及控制字符）。
std::string json_escape(const std::string& s);

}  // namespace wire
}  // namespace apple
