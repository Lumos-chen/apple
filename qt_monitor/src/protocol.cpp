// 协议实现。设计取舍见 protocol.h 顶部。
//
// 这一份是照着 apple_board/src/wire.cpp 的行为写的，不是"看着差不多"——
// 逐字节的等价性靠 tests/test_protocol.cpp 里那几组已知向量保证。

#include "protocol.h"

#include <cstring>

namespace proto {

const char* typeName(MsgType t) {
    switch (t) {
        case MsgType::Detections:   return "DETECTIONS";
        case MsgType::Status:       return "STATUS";
        case MsgType::SetThreshold: return "SET_THRESHOLD";
        case MsgType::Ack:          return "ACK";
        case MsgType::Heartbeat:    return "HEARTBEAT";
        case MsgType::HeartbeatAck: return "HEARTBEAT_ACK";
    }
    return "UNKNOWN";
}

namespace {

inline quint16 update(quint16 crc, quint8 byte) {
    crc ^= static_cast<quint16>(byte) << 8;
    for (int i = 0; i < 8; ++i) {
        crc = (crc & 0x8000u) ? static_cast<quint16>((crc << 1) ^ 0x1021u)
                              : static_cast<quint16>(crc << 1);
    }
    return crc;
}

}  // namespace

quint16 crc16(const quint8* data, int n) {
    quint16 crc = 0xFFFFu;
    for (int i = 0; i < n; ++i) {
        crc = update(crc, data[i]);
    }
    return crc;
}

quint16 crcPacket(const quint8* packet, int total) {
    quint16 crc = 0xFFFFu;
    for (int i = 0; i < total; ++i) {
        // crc 字段自己按 0 参与 —— 注意是**喂 0**，不是跳过。
        const quint8 b = (i == 10 || i == 11) ? 0 : packet[i];
        crc = update(crc, b);
    }
    return crc;
}

QByteArray encode(MsgType type, const QByteArray& payload) {
    if (static_cast<quint32>(payload.size()) > kMaxPayload) {
        // 板端那里是抛异常；这边返回空包，让调用方看见"没发出去"，
        // 而不是在 UI 线程里抛出去把程序带走。
        return QByteArray();
    }

    QByteArray pkt(kHeaderSize + payload.size(), '\0');
    pkt[0] = static_cast<char>(kMagic0);
    pkt[1] = static_cast<char>(kMagic1);
    pkt[2] = static_cast<char>(kVersion);
    pkt[3] = static_cast<char>(type);

    const quint32 len = static_cast<quint32>(payload.size());
    pkt[4] = static_cast<char>((len >> 24) & 0xFFu);
    pkt[5] = static_cast<char>((len >> 16) & 0xFFu);
    pkt[6] = static_cast<char>((len >> 8) & 0xFFu);
    pkt[7] = static_cast<char>(len & 0xFFu);
    // pkt[8..9] 保留；pkt[10..11] 先留 0，最后回填 CRC。

    if (!payload.isEmpty()) {
        memcpy(pkt.data() + kHeaderSize, payload.constData(),
               static_cast<size_t>(payload.size()));
    }

    const quint16 c = crcPacket(reinterpret_cast<const quint8*>(pkt.constData()),
                                pkt.size());
    pkt[10] = static_cast<char>((c >> 8) & 0xFFu);
    pkt[11] = static_cast<char>(c & 0xFFu);
    return pkt;
}

// ---------------------------------------------------------------------------
//  拆包
// ---------------------------------------------------------------------------

void Parser::clear() {
    buf_.clear();
    pos_ = 0;
}

void Parser::compact() {
    if (pos_ == 0) return;
    // 全消费完了直接清空，别让 buf_ 一直长（clear 比 remove 省一次拷贝）。
    if (pos_ >= buf_.size()) {
        buf_.clear();
        pos_ = 0;
        return;
    }
    buf_.remove(0, pos_);
    pos_ = 0;
}

void Parser::feed(const QByteArray& data) {
    buf_.append(data);
}

bool Parser::next(Message& out) {
    const quint8* p = reinterpret_cast<const quint8*>(buf_.constData());

    while (true) {
        const int avail = buf_.size() - pos_;
        if (avail < kHeaderSize) {
            compact();
            return false;
        }

        const int at = pos_;
        if (p[at] != kMagic0 || p[at + 1] != kMagic1 || p[at + 2] != kVersion) {
            // 重同步逐字节前进 —— 见 protocol.h 的说明。
            ++pos_;
            ++bad_;
            continue;
        }

        const quint32 len = (static_cast<quint32>(p[at + 4]) << 24) |
                            (static_cast<quint32>(p[at + 5]) << 16) |
                            (static_cast<quint32>(p[at + 6]) << 8) |
                            static_cast<quint32>(p[at + 7]);
        if (len > kMaxPayload) {
            ++pos_;
            ++bad_;
            continue;
        }

        const int total = kHeaderSize + static_cast<int>(len);
        if (avail < total) {
            // 半个包 —— 留着等下一次 feed。**不消费**。
            compact();
            return false;
        }

        const quint16 want = static_cast<quint16>(
            (static_cast<quint16>(p[at + 10]) << 8) | p[at + 11]);
        if (crcPacket(p + at, total) != want) {
            ++pos_;
            ++bad_;
            continue;
        }

        out.type = static_cast<MsgType>(p[at + 3]);
        out.payload = QByteArray(reinterpret_cast<const char*>(p + at + kHeaderSize),
                                 static_cast<int>(len));
        pos_ += total;
        compact();
        return true;
    }
}

}  // namespace proto
