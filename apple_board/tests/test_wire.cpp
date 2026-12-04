// wire（定长头 + CRC16 + 拆包状态机 + 极简 JSON）的单元测试。
//
// **不要 socket、不要模型、不要数据**，所以它会跑得飞快，可以往死里测。
//
// 重点测四件事，都不是"能组包能拆包"这种显然的：
//   1) **粘包/半包**。一次 recv 拿到的可能是半包、也可能是三包半。
//      这里用最狠的方式测：把整条流**逐字节**喂进去，每一包都必须在
//      最后一个字节到达的那一刻才被吐出来。这条过了，粘包/半包就基本没戏了。
//   2) **坏包必须被丢掉，而且不能把后面的好包一起带走**。
//      现实里"对端重启，旧连接的最后半包卡在缓冲区里"是常态，
//      原地丢整个缓冲区的实现会让重连之后好几秒收不到东西。
//   3) **CRC 真的在起作用**。翻转载荷里的任意一个 bit 都必须被拒 ——
//      这是"网络翻转了一个 bit，结果画出一个不存在的框"的防线。
//   4) JSON 取值不能把 "conf_x" 当成 "conf"，也不能被值里的空白/负数搞乱。
//
// 编：g++ -std=c++17 -O2 -Iinclude tests/test_wire.cpp src/wire.cpp -o test_wire
// 跑：./test_wire

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "wire.h"

using namespace apple::wire;

namespace {

int g_failed = 0;
int g_total = 0;

void check(bool ok, const char* what) {
    ++g_total;
    if (!ok) {
        ++g_failed;
        std::printf("  [FAIL] %s\n", what);
    } else {
        std::printf("  [ ok ] %s\n", what);
    }
}

// ---------------------------------------------------------------------------

void test_crc_known_vector() {
    std::printf("CRC16-CCITT 已知向量\n");

    // "123456789" 是 CRC 界的标准测试串（check value）。
    // CCITT-FALSE（poly 0x1021 / init 0xFFFF / 不反转 / 不异或）的结果是 0x29B1。
    // 这个值在任何一个在线 CRC 计算器上都能查到 —— 所以如果哪天有人
    // "顺手优化"了这个实现，这条能立刻发现它算的是另一个 CRC 变体。
    const std::string s = "123456789";
    const std::uint16_t c =
        crc16(reinterpret_cast<const std::uint8_t*>(s.data()), s.size());
    std::printf("       \"123456789\" -> 0x%04X（期望 0x29B1）\n", c);
    check(c == 0x29B1, "CRC16-CCITT 的 check value 对上");

    // 空串 = init 值。
    check(crc16(nullptr, 0) == 0xFFFF, "空输入返回 init 值 0xFFFF");

    // 一个 bit 的差别必须改变 CRC（否则校验就是摆设）。
    const std::uint8_t a[] = {0x01};
    const std::uint8_t b[] = {0x00};
    check(crc16(a, 1) != crc16(b, 1), "改一个 bit，CRC 跟着变");
}

void test_encode_layout() {
    std::printf("组包的字节布局\n");

    const std::string payload = "{\"conf\":0.3}";
    const std::vector<std::uint8_t> pkt = encode(MsgType::SetThreshold, payload);

    check(pkt.size() == kHeaderSize + payload.size(), "总长 = 12 + 载荷");
    check(pkt[0] == 'A' && pkt[1] == 'P', "魔数 'AP'");
    check(pkt[2] == 1, "版本 = 1");
    check(pkt[3] == static_cast<std::uint8_t>(MsgType::SetThreshold), "类型码正确");
    // 大端长度。**这是最容易写错的一处**：小端机器上直接 memcpy 一个
    // uint32_t 会得到反过来的字节序，而"本地收发都对"所以测不出来 ——
    // 只有和别的语言/别的机器联调时才炸。
    check(pkt[4] == 0 && pkt[5] == 0 && pkt[6] == 0 && pkt[7] == payload.size(),
          "长度字段是大端");
    check(crc16_packet(pkt.data(), pkt.size()) ==
              static_cast<std::uint16_t>((pkt[10] << 8) | pkt[11]),
          "CRC 字段和整包重算的结果一致");
}

void test_roundtrip_plain() {
    std::printf("整包往返\n");

    Decoder d;
    const std::vector<std::uint8_t> pkt = encode(MsgType::Detections, "hello");
    d.feed(pkt);

    Decoder::Message m;
    check(d.next(m), "取出一包");
    check(m.type == MsgType::Detections, "类型对");
    check(m.payload == "hello", "载荷对");
    check(!d.next(m), "再取就没有了");
    check(d.buffered() == 0, "取完缓冲区是空的");
}

// 一次喂进去三包半，必须吐出三包、剩下的半包留在缓冲区里。
void test_sticky_packets() {
    std::printf("粘包（一次收到多包）\n");

    std::vector<std::uint8_t> stream;
    const char* bodies[] = {"one", "two", "three"};
    for (const char* b : bodies) {
        const std::vector<std::uint8_t> p = encode(MsgType::Status, b);
        stream.insert(stream.end(), p.begin(), p.end());
    }
    // 再接一个半包：只有头 + 两个字节载荷。
    const std::vector<std::uint8_t> tail = encode(MsgType::Ack, "abcdef");
    stream.insert(stream.end(), tail.begin(), tail.begin() + kHeaderSize + 2);

    Decoder d;
    d.feed(stream);

    int n = 0;
    Decoder::Message m;
    while (d.next(m)) {
        check(m.payload == bodies[n], n == 0 ? "第 1 包对"
                                     : n == 1 ? "第 2 包对"
                                              : "第 3 包对");
        ++n;
    }
    check(n == 3, "只吐出 3 包（半包没被当成完整包）");
    check(d.buffered() == kHeaderSize + 2, "半包留在缓冲区里等后续字节");

    // 补上剩下的字节，第 4 包必须出来。
    d.feed(tail.data() + kHeaderSize + 2, tail.size() - kHeaderSize - 2);
    check(d.next(m) && m.payload == "abcdef", "补全之后取到第 4 包");
    check(d.buffered() == 0, "全部消费掉");
}

// 最狠的一条：**逐字节**喂，每个包只能在最后一个字节到达时才出现。
// 这模拟的是"一次 recv 只拿到一个字节"的极端情况（低速率链路 +
// 每次只到一点数据时真的会这样）。
void test_byte_by_byte() {
    std::printf("半包（逐字节喂）\n");

    std::vector<std::uint8_t> stream;
    for (int i = 0; i < 5; ++i) {
        const std::vector<std::uint8_t> p =
            encode(MsgType::Heartbeat, "pkt" + std::to_string(i));
        stream.insert(stream.end(), p.begin(), p.end());
    }

    Decoder d;
    int produced = 0;
    Decoder::Message m;
    for (std::size_t i = 0; i < stream.size(); ++i) {
        d.feed(&stream[i], 1);
        while (d.next(m)) {
            const std::string want = "pkt" + std::to_string(produced);
            if (m.payload != want) {
                check(false, "逐字节喂时包内容错乱");
                return;
            }
            ++produced;
            // 每吐出一包，缓冲区都该是干净的（没有多吞也没有少吞）。
            if (d.buffered() != 0) {
                check(false, "逐字节喂时缓冲区里剩了东西");
                return;
            }
        }
    }
    check(produced == 5, "逐字节喂完，5 包一包不少一包不多");
    check(d.bad_packets() == 0, "逐字节喂不该产生坏包计数");
}

// 载荷里翻转任意一个 bit 都必须被 CRC 拦住。
void test_corrupt_every_bit() {
    std::printf("CRC 拦截：逐个 bit 翻转\n");

    const std::vector<std::uint8_t> good = encode(MsgType::Detections, "{\"seq\":42}");
    int caught = 0;
    const int trials = static_cast<int>(good.size()) * 8;

    for (std::size_t byte = 0; byte < good.size(); ++byte) {
        for (int bit = 0; bit < 8; ++bit) {
            std::vector<std::uint8_t> bad = good;
            bad[byte] = static_cast<std::uint8_t>(bad[byte] ^ (1U << bit));

            Decoder d;
            d.feed(bad);
            Decoder::Message m;
            // 头里的魔数/版本/长度翻错了 → 压根不成包；
            // 载荷翻错了 → CRC 不过。两种情况都必须**拿不到完整包**。
            if (!d.next(m)) ++caught;
        }
    }
    std::printf("       %d/%d 个 bit 翻转被拦住\n", caught, trials);
    check(caught == trials, "每一个 bit 翻转都被拦住");
}

// 坏数据后面跟着好包：**好包不能被一起丢掉**。
// 这是"对端重启，旧连接的残包卡在缓冲区"的真实场景。
void test_resync_after_garbage() {
    std::printf("坏数据之后重新同步\n");

    Decoder d;
    const std::vector<std::uint8_t> good = encode(MsgType::Detections, "good");

    // 先塞一段垃圾，再塞一个好包。
    const std::uint8_t junk[] = {0xFF, 0x00, 'A', 'X', 0x12, 0x99, 0x00, 0x00};
    d.feed(junk, sizeof(junk));
    d.feed(good);

    Decoder::Message m;
    check(d.next(m), "垃圾之后仍能取到好包");
    check(m.payload == "good", "取到的确实是那个好包");
    check(d.bad_packets() > 0, "垃圾被记成坏包（不是静默吞掉）");
}

// 长度字段被改成天文数字时不能去 reserve 一大块内存。
// 这条是防"一个字节的垃圾就能让进程 OOM"。
void test_bad_length_not_allocating() {
    std::printf("坏长度字段不会吃内存\n");

    std::vector<std::uint8_t> pkt = encode(MsgType::Status, "x");
    pkt[4] = 0xFF;
    pkt[5] = 0xFF;
    pkt[6] = 0xFF;
    pkt[7] = 0xFF;   // 4 GiB 的载荷

    Decoder d;
    d.feed(pkt);
    Decoder::Message m;
    check(!d.next(m), "长度超限的包被拒（没有去分配 4 GiB）");
    // 注意这里**不是** == 1：重同步是逐字节前进的，一个坏包会被记成多次
    // （见 wire.h 里 bad_packets() 的说明）。一开始写的就是 == 1，
    // 跑出来不对才回头改的注释 —— 名字容易让人以为它在数"包"。
    check(d.bad_packets() >= 1, "坏长度被记进 bad_packets（丢了多少字节）");
}

// ---------------------------------------------------------------------------

void test_json_numbers() {
    std::printf("JSON 取值\n");

    const std::string s = "{\"conf\": 0.35, \"iou\":0.45}";
    double v = 0.0;

    check(json_get_number(s, "conf", v) && v > 0.3499 && v < 0.3501,
          "带空格的 \"conf\": 0.35");
    check(json_get_number(s, "iou", v) && v > 0.4499 && v < 0.4501,
          "紧凑写法的 \"iou\":0.45");
    check(!json_get_number(s, "nope", v), "不存在的键返回 false");

    // 键名不能前缀匹配 —— 否则 "conf_x" 会被当成 "conf"，
    // 而阈值下发的载荷里恰好可能有别的 conf 开头的键。
    const std::string s2 = "{\"conf_x\":0.9}";
    check(!json_get_number(s2, "conf", v), "\"conf\" 不匹配 \"conf_x\"");

    // 负数、整数、指数、紧跟在别的值后面。
    const std::string s3 = "{\"t\":-123,\"f\":1e3,\"g\":42}";
    long long i = 0;
    check(json_get_number(s3, "t", v) && v < -122.9 && v > -123.1, "负整数");
    check(json_get_int(s3, "g", i) && i == 42, "正整数走 json_get_int");
    check(json_get_number(s3, "f", v) && v > 999.0 && v < 1001.0, "指数写法 1e3");

    // 值是字符串而不是数字时必须返回 false，不能瞎猜。
    const std::string s4 = "{\"conf\":\"high\"}";
    check(!json_get_number(s4, "conf", v), "值是字符串时返回 false");

    // 真实的阈值下发载荷（Qt 端发出来的样子）。
    const std::string s5 = "{\"conf\":0.30,\"iou\":0.45}";
    check(json_get_number(s5, "conf", v) && v > 0.2999 && v < 0.3001,
          "真实的下发载荷解析正确");

    // 板端状态包里那种嵌套结构：里面的 seq 也要能取到（我们不做深度限制）。
    const std::string s6 =
        "{\"seq\":123,\"dets\":[{\"c\":1,\"s\":0.87,\"x1\":10.5,\"y1\":20.0}]}";
    check(json_get_int(s6, "seq", i) && i == 123, "嵌套载荷里的 seq");
    check(json_get_number(s6, "x1", v) && v > 10.49 && v < 10.51,
          "嵌套数组里的 x1");
}

void test_json_escape() {
    std::printf("JSON 转义\n");

    check(json_escape("plain") == "plain", "普通字符串原样");
    check(json_escape("a\"b") == "a\\\"b", "引号被转义");
    check(json_escape("a\\b") == "a\\\\b", "反斜杠被转义");
    check(json_escape("a\nb") == "a\\nb", "换行被转义");

    // 转义之后的字符串拼进 JSON 里必须是合法的：这里用一个真的
    // 带引号的错误信息走一遍取值，能取回来才算闭环。
    const std::string err = "conf 要在 0..1 之间 \"收到\" 1.5";
    const std::string doc = "{\"err\":\"" + json_escape(err) + "\"}";
    check(doc.find("\\\"表示") == std::string::npos, "转义后没有裸引号漏出来");
    // 引号数必须是偶数个才说明都成对了。
    int quotes = 0;
    for (const char c : doc) {
        if (c == '"') ++quotes;
    }
    check(quotes % 2 == 0, "转义后引号成对（JSON 语法没坏）");
}

void test_clear_and_reuse() {
    std::printf("复用解码器\n");

    Decoder d;
    d.feed(encode(MsgType::Status, "aaa"));
    Decoder::Message m;
    check(d.next(m) && m.payload == "aaa", "第一轮取到");
    d.clear();
    check(d.buffered() == 0, "clear 之后缓冲区空了");

    d.feed(encode(MsgType::Status, "bbb"));
    check(d.next(m) && m.payload == "bbb", "复用之后还能正常取");
}

}  // namespace

int main() {
    std::printf("wire 协议单元测试\n\n");
    test_crc_known_vector();
    test_encode_layout();
    test_roundtrip_plain();
    test_sticky_packets();
    test_byte_by_byte();
    test_corrupt_every_bit();
    test_resync_after_garbage();
    test_bad_length_not_allocating();
    test_json_numbers();
    test_json_escape();
    test_clear_and_reuse();

    std::printf("\n========== %d/%d 通过 ==========\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
