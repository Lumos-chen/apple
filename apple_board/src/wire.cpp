// 协议实现。设计取舍见 include/wire.h 顶部的说明。

#include "wire.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace apple {
namespace wire {
namespace {

inline bool is_space(char c) {
    return c == ' ' || c == '\t' || c == '\n' || c == '\r';
}

}  // namespace

const char* msg_type_name(MsgType t) {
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

// ---------------------------------------------------------------------------
//  CRC16-CCITT
// ---------------------------------------------------------------------------

std::uint16_t crc16_update(std::uint16_t crc, std::uint8_t byte) {
    crc ^= static_cast<std::uint16_t>(byte) << 8;
    for (int i = 0; i < 8; ++i) {
        crc = (crc & 0x8000U) ? static_cast<std::uint16_t>((crc << 1) ^ 0x1021U)
                              : static_cast<std::uint16_t>(crc << 1);
    }
    return crc;
}

std::uint16_t crc16(const std::uint8_t* data, std::size_t n) {
    std::uint16_t crc = 0xFFFFU;
    for (std::size_t i = 0; i < n; ++i) {
        crc = crc16_update(crc, data[i]);
    }
    return crc;
}

std::uint16_t crc16_packet(const std::uint8_t* packet, std::size_t total) {
    std::uint16_t crc = 0xFFFFU;
    for (std::size_t i = 0; i < total; ++i) {
        // crc 字段自己按 0 参与 —— 见 wire.h 的说明。
        const std::uint8_t b =
            (i == 10 || i == 11) ? 0 : packet[i];
        crc = crc16_update(crc, b);
    }
    return crc;
}

// ---------------------------------------------------------------------------
//  组包
// ---------------------------------------------------------------------------

std::vector<std::uint8_t> encode(MsgType type, const std::string& payload) {
    if (payload.size() > kMaxPayload) {
        throw std::invalid_argument(
            "wire::encode 载荷 " + std::to_string(payload.size()) +
            " 字节，超过上限 " + std::to_string(kMaxPayload));
    }

    std::vector<std::uint8_t> pkt(kHeaderSize + payload.size(), 0);
    pkt[0] = kMagic0;
    pkt[1] = kMagic1;
    pkt[2] = kVersion;
    pkt[3] = static_cast<std::uint8_t>(type);

    const std::uint32_t len = static_cast<std::uint32_t>(payload.size());
    pkt[4] = static_cast<std::uint8_t>((len >> 24) & 0xFFU);
    pkt[5] = static_cast<std::uint8_t>((len >> 16) & 0xFFU);
    pkt[6] = static_cast<std::uint8_t>((len >> 8) & 0xFFU);
    pkt[7] = static_cast<std::uint8_t>(len & 0xFFU);
    // pkt[8..9] 不用；pkt[10..11] 先留 0，最后回填 CRC。

    if (!payload.empty()) {
        std::memcpy(pkt.data() + kHeaderSize, payload.data(), payload.size());
    }

    const std::uint16_t c = crc16_packet(pkt.data(), pkt.size());
    pkt[10] = static_cast<std::uint8_t>((c >> 8) & 0xFFU);
    pkt[11] = static_cast<std::uint8_t>(c & 0xFFU);
    return pkt;
}

// ---------------------------------------------------------------------------
//  拆包
// ---------------------------------------------------------------------------

void Decoder::clear() {
    buf_.clear();
    pos_ = 0;
}

void Decoder::compact() {
    if (pos_ == 0) return;
    if (pos_ >= buf_.size()) {
        buf_.clear();
        pos_ = 0;
        return;
    }
    buf_.erase(buf_.begin(), buf_.begin() + static_cast<std::ptrdiff_t>(pos_));
    pos_ = 0;
}

void Decoder::feed(const std::uint8_t* data, std::size_t n) {
    if (data == nullptr || n == 0) return;
    compact();   // 先挪，减少这次 insert 之后的搬移量
    buf_.insert(buf_.end(), data, data + n);
}

bool Decoder::next(Message& out) {
    for (;;) {
        const std::size_t avail = buf_.size() - pos_;
        if (avail < kHeaderSize) {
            compact();
            return false;   // 连头都不够，等更多数据
        }

        const std::uint8_t* p = buf_.data() + pos_;

        // 魔数/版本不对：**只前进一个字节**，然后重新找。
        // 不是"丢掉整个缓冲区"—— 坏数据后面很可能紧跟一个完好的包。
        if (p[0] != kMagic0 || p[1] != kMagic1 || p[2] != kVersion) {
            ++pos_;
            ++bad_;
            continue;
        }

        const std::uint32_t len = (static_cast<std::uint32_t>(p[4]) << 24) |
                                  (static_cast<std::uint32_t>(p[5]) << 16) |
                                  (static_cast<std::uint32_t>(p[6]) << 8) |
                                  static_cast<std::uint32_t>(p[7]);
        if (len > kMaxPayload) {
            // 长度字段本身就不可信（坏包），当垃圾前进一位。
            ++pos_;
            ++bad_;
            continue;
        }

        const std::size_t total = kHeaderSize + static_cast<std::size_t>(len);
        if (avail < total) {
            compact();
            return false;   // 半包，等更多数据
        }

        const std::uint16_t want =
            static_cast<std::uint16_t>((static_cast<std::uint16_t>(p[10]) << 8) |
                                       static_cast<std::uint16_t>(p[11]));
        if (crc16_packet(p, total) != want) {
            ++pos_;
            ++bad_;
            continue;
        }

        out.type = static_cast<MsgType>(p[3]);
        out.payload.assign(reinterpret_cast<const char*>(p) + kHeaderSize, len);

        pos_ += total;
        compact();   // 消费完了就把这段挪掉，长跑时缓冲区不会一直涨
        return true;
    }
}

// ---------------------------------------------------------------------------
//  极简 JSON
// ---------------------------------------------------------------------------

bool json_get_number(const std::string& json, const char* key, double& out) {
    if (key == nullptr || *key == '\0') return false;

    // 带引号一起找：这样 "conf" 不会匹配到 "conf_x"，
    // 也不会匹配到键名中间含 conf 的别的键。
    const std::string needle = std::string("\"") + key + "\"";
    std::size_t from = 0;
    for (;;) {
        const std::size_t at = json.find(needle, from);
        if (at == std::string::npos) return false;

        std::size_t i = at + needle.size();
        while (i < json.size() && is_space(json[i])) ++i;
        if (i >= json.size() || json[i] != ':') {
            // 这一处不是"键:值"（可能是某个字符串值里恰好出现了同样的文字）。
            from = at + 1;
            continue;
        }
        ++i;
        while (i < json.size() && is_space(json[i])) ++i;

        const char* begin = json.c_str() + i;
        char* end = nullptr;
        const double v = std::strtod(begin, &end);
        if (end == begin) {
            // 值不是数字（字符串 / true / null / 又是一个对象）——
            // 接着找下一个同名键，而不是直接判失败。
            from = at + 1;
            continue;
        }
        out = v;
        return true;
    }
}

bool json_get_int(const std::string& json, const char* key, long long& out) {
    double v = 0.0;
    if (!json_get_number(json, key, v)) return false;
    // 超过 2^53 的 double 已经不能精确表示整数了，那种值当没解析出来 ——
    // 与其给一个悄悄丢掉低位的数，不如让调用方看到"没拿到"。
    if (!(v >= -9007199254740992.0 && v <= 9007199254740992.0)) return false;
    out = static_cast<long long>(v);
    return true;
}

std::string json_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (const char ch : s) {
        const unsigned char c = static_cast<unsigned char>(ch);
        switch (ch) {
            case '"':  o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n";  break;
            case '\r': o += "\\r";  break;
            case '\t': o += "\\t";  break;
            default:
                if (c < 0x20) {
                    char buf[8];
                    std::snprintf(buf, sizeof(buf), "\\u%04x", c);
                    o += buf;
                } else {
                    o.push_back(ch);
                }
        }
    }
    return o;
}

}  // namespace wire
}  // namespace apple
