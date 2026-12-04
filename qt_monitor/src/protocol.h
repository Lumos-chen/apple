#pragma once

// 板端 `apple_board/include/wire.h` 的 PC 侧孪生。
//
// **两边必须逐字节一致**：改了这里就要回去改 wire.h 和
// `apple_board/tests/test_wire.cpp` 里的已知向量，否则现象是"连得上、
// 一包都解不出来"，而这个错在两边各自的单元测试里都看不出来
// （各自自洽）—— 只有真连一次才会暴露。所以这里的 CRC 常量、
// 头布局、字段偏移都是从 wire.h 抄过来并且用同一个已知向量验过的。
//
// 为什么不用 QDataStream 或现成的序列化库：
//   板端只有 POSIX socket、不引第三方库（sysroot 压到 14 个文件），
//   协议是手写的。客户端跟它对齐就行；换成 QDataStream 反而多出
//   "两边版本/字节序约定不一致"的新风险，而且 JSON 载荷 `nc` 上去
//   肉眼就能读，调试价值很高。

#include <QByteArray>
#include <QtGlobal>

namespace proto {

constexpr quint8  kMagic0     = 'A';
constexpr quint8  kMagic1     = 'P';
constexpr quint8  kVersion    = 1;
constexpr int     kHeaderSize = 12;
// 长度字段的上限。**这是防 OOM 的**：一个被打乱的长度字段（比如 0x7FFFFFFF）
// 会让解码器直接去 reserve 2 GB。不是协议的一部分。
constexpr quint32 kMaxPayload = 1u << 20;

enum class MsgType : quint8 {
    Detections   = 0x01,   // 板 → Qt
    Status       = 0x02,   // 板 → Qt
    SetThreshold = 0x03,   // Qt → 板
    Ack          = 0x04,   // 板 → Qt（回显**实际生效**的值）
    Heartbeat    = 0x05,   // Qt → 板
    HeartbeatAck = 0x06,   // 板 → Qt
};

const char* typeName(MsgType t);

// CRC16-CCITT：poly 0x1021，init 0xFFFF，不反转、不异或。
quint16 crc16(const quint8* data, int n);

// 整包 CRC：**把 crc 字段自己按两个 0x00 算进去**。
//
// ⚠️ 这是整个协议最容易写错的地方。CRC16 是个移位寄存器，
//    **"喂一个 0x00" 和 "跳过这个字节" 不是一回事**：
//    发送侧按 27 字节算（中间夹两个 0），如果写成 25 字节
//    （把 crc 字段整个跳过），算出来的值对不上。
//    板端联调时就是这么错着跑完第一轮的，表现是服务端说
//    "丢掉垃圾字节 165 个"。详见 tests/meta_probe.py 的注释。
quint16 crcPacket(const quint8* packet, int total);

QByteArray encode(MsgType type, const QByteArray& payload);

// 累积缓冲 + 状态机：喂进去任意切分的字节流（一次 recv 可能是半包，
// 也可能是三个半包），取出完整的包。
//
// 重同步是**逐字节**前进，不是"把整个缓冲丢掉"：这样"垃圾后面紧跟一个
// 好包"也能找回来。代价是 badBytes() 数的是**被跳过的字节数，
// 不是坏包个数** —— 一个坏包会记很多次，别拿它当包数看。
class Parser {
public:
    struct Message {
        MsgType type{};
        QByteArray payload;
    };

    void feed(const QByteArray& data);

    // 取下一个完整且 CRC 正确的包。没有了返回 false。
    bool next(Message& out);

    qint64 badBytes() const { return bad_; }
    int buffered() const { return buf_.size() - pos_; }
    void clear();

private:
    void compact();

    QByteArray buf_;
    int pos_ = 0;
    qint64 bad_ = 0;
};

}  // namespace proto
