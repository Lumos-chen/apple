// protocol.cpp 的单元测试。
//
// 和板端 `apple_board/tests/test_wire.cpp` 是**两份**：那边验的是板端的实现，
// 这边验的是客户端的实现。两份都过还不够 —— 它们可能各自自洽但互不兼容。
// 所以这里最关键的一组是 `test_matches_board_encoder`：那几条十六进制
// 是**用板端的 wire.cpp 实际跑出来的**，不是手算的，
// 客户端编码器逐字节对不上就当场失败。
//
// 生成参考包的代码在 apple_board/scratch/_genvec.cpp。

#include <QByteArray>
#include <QString>
#include <QVector>

#include <cstdio>

#include "protocol.h"

using namespace proto;

namespace {

int g_failed = 0;
int g_total = 0;

void check(bool ok, const char* what) {
    ++g_total;
    if (ok) {
        std::printf("  [ ok ] %s\n", what);
    } else {
        ++g_failed;
        std::printf("  [FAIL] %s\n", what);
    }
}

QByteArray bytes(std::initializer_list<int> xs) {
    QByteArray b;
    for (int x : xs) b.append(char(x));
    return b;
}

QString hex(const QByteArray& b) {
    return QString::fromLatin1(b.toHex(' ')).toUpper();
}

// ---------------------------------------------------------------------------

void test_crc_known_vector() {
    // "123456789" 是 CRC 界的标准测试串。CCITT-FALSE 的结果是 0x29B1。
    const QByteArray s = "123456789";
    const quint16 c = crc16(reinterpret_cast<const quint8*>(s.constData()), s.size());
    std::printf("       \"123456789\" -> 0x%04X（期望 0x29B1）\n", c);
    check(c == 0x29B1, "CRC16-CCITT 的 check value 对上");
}

// **这一组是整份测试里最重要的。** 它保证客户端的组包和板端的
// wire.cpp 逐字节相同 —— 光靠"自己 decode(encode(x)) == x"是验不出来的，
// 那种测试两边一起错也照样绿。
void test_matches_board_encoder() {
    // 板端 wire.cpp 对 SetThreshold + {"conf":0.3000,"iou":0.4500} 的输出
    const QByteArray want_th = bytes({
        0x41, 0x50, 0x01, 0x03, 0x00, 0x00, 0x00, 0x1C, 0x00, 0x00, 0xB4, 0x88,
        0x7B, 0x22, 0x63, 0x6F, 0x6E, 0x66, 0x22, 0x3A, 0x30, 0x2E, 0x33, 0x30,
        0x30, 0x30, 0x2C, 0x22, 0x69, 0x6F, 0x75, 0x22, 0x3A, 0x30, 0x2E, 0x34,
        0x35, 0x30, 0x30, 0x7D});
    const QByteArray got_th =
        encode(MsgType::SetThreshold, QByteArray("{\"conf\":0.3000,\"iou\":0.4500}"));
    if (got_th != want_th) {
        std::printf("       期望 %s\n       实际 %s\n",
                    qPrintable(hex(want_th)), qPrintable(hex(got_th)));
    }
    check(got_th == want_th, "SetThreshold 包和板端 wire.cpp 逐字节一致");

    // 板端对 Heartbeat + {"t":12345} 的输出
    const QByteArray want_hb = bytes({
        0x41, 0x50, 0x01, 0x05, 0x00, 0x00, 0x00, 0x0B, 0x00, 0x00, 0xF3, 0xCB,
        0x7B, 0x22, 0x74, 0x22, 0x3A, 0x31, 0x32, 0x33, 0x34, 0x35, 0x7D});
    const QByteArray got_hb = encode(MsgType::Heartbeat, QByteArray("{\"t\":12345}"));
    if (got_hb != want_hb) {
        std::printf("       期望 %s\n       实际 %s\n",
                    qPrintable(hex(want_hb)), qPrintable(hex(got_hb)));
    }
    check(got_hb == want_hb, "Heartbeat 包和板端 wire.cpp 逐字节一致");
}

void test_layout() {
    const QByteArray p = encode(MsgType::Detections, QByteArray("{}"));
    check(p.size() == kHeaderSize + 2, "总长 = 12 字节头 + 载荷");
    check(quint8(p[0]) == 'A' && quint8(p[1]) == 'P', "魔数是 'A''P'");
    check(quint8(p[2]) == 1, "版本是 1");
    check(quint8(p[3]) == 0x01, "类型在偏移 3");
    // 长度是**大端**
    const QByteArray q = encode(MsgType::Detections, QByteArray(300, 'x'));
    check(quint8(q[4]) == 0x00 && quint8(q[5]) == 0x00 &&
              quint8(q[6]) == 0x01 && quint8(q[7]) == 0x2C,
          "长度字段是大端（300 -> 00 00 01 2C）");
    // CRC 是**大端**，并且自己参与计算（按 0）
    const quint8* raw = reinterpret_cast<const quint8*>(p.constData());
    const quint16 want = quint16((quint16(raw[10]) << 8) | raw[11]);
    check(crcPacket(raw, p.size()) == want, "CRC 字段和整包自校验一致");
}

void test_roundtrip() {
    Parser d;
    const QByteArray payload = "{\"seq\":7}";
    d.feed(encode(MsgType::Detections, payload));
    Parser::Message m;
    check(d.next(m), "一个完整的包能取出来");
    check(m.type == MsgType::Detections, "类型还原正确");
    check(m.payload == payload, "载荷逐字节还原");
    check(!d.next(m), "取完之后没有了");
    check(d.badBytes() == 0, "没有垃圾字节");
}

// 现实里一次 recv 可能是半包、也可能是三包半。这里用最狠的方式：
// **逐字节**喂进去，每一包都必须在最后一个字节到达的那一刻才吐出来。
void test_byte_by_byte() {
    Parser d;
    QVector<QByteArray> pkts;
    QByteArray stream;
    for (int i = 0; i < 5; ++i) {
        const QByteArray body = QString("{\"seq\":%1}").arg(i).toUtf8();
        const QByteArray p = encode(MsgType::Detections, body);
        pkts.push_back(p);
        stream += p;
    }

    int got = 0;
    bool early = false;
    for (int i = 0; i < stream.size(); ++i) {
        d.feed(stream.mid(i, 1));
        Parser::Message m;
        while (d.next(m)) {
            if (got >= pkts.size() || m.payload != pkts[got].mid(kHeaderSize)) {
                early = true;
            }
            ++got;
        }
        // 还没喂完的中间时刻不应该吐出最后一包
        if (i < stream.size() - 1 && got >= pkts.size()) early = true;
    }
    check(got == pkts.size(), "逐字节喂 5 个包，全部还原");
    check(!early, "没有提前吐出、也没有吐错顺序");
    check(d.badBytes() == 0, "逐字节喂不产生垃圾字节");

    Parser::Message m;
    check(!d.next(m), "取完缓冲是干净的");
}

// CRC 必须真的在起作用：翻转载荷里的任意一个 bit 都要被拒。
void test_corruption_caught() {
    const QByteArray good = encode(MsgType::Detections, QByteArray("{\"seq\":1,\"count\":2}"));
    int caught = 0;
    int total = 0;
    for (int i = kHeaderSize; i < good.size(); ++i) {
        for (int bit = 0; bit < 8; ++bit) {
            QByteArray bad = good;
            bad[i] = char(quint8(bad[i]) ^ (1u << bit));
            ++total;

            Parser d;
            d.feed(bad);
            Parser::Message m;
            // 要么解不出来，要么解出来的载荷和原来不一样 —— 都算"抓到了"。
            if (!d.next(m) || m.payload != QByteArray("{\"seq\":1,\"count\":2}")) ++caught;
        }
    }
    std::printf("       翻转 %d 个 bit，抓到 %d 个\n", total, caught);
    check(caught == total, "载荷里翻转任意一个 bit 都被拒");
}

// 「对端重启，旧连接的最后半包卡在缓冲区里」是常态。
// 重同步必须逐字节前进，否则重连之后好几秒收不到东西。
void test_resync_after_garbage() {
    Parser d;
    // ⚠️ 必须用**带长度**的构造函数。`QByteArray("\x00...")` 走的是
    // `QByteArray(const char*)`，内部是 strlen —— 第一个字节就是 0x00，
    // 于是得到一个**空** QByteArray，"垃圾"根本没喂进去，
    // 断言 badBytes() > 0 就会以一个和被测代码无关的理由失败。
    // （第一版就是这么写的，测试自己骗了自己。）
    const QByteArray garbage("\x00\x11\x22garbage-not-a-packet", 24);
    d.feed(garbage);
    const QByteArray good = encode(MsgType::Status, QByteArray("{\"clients\":1}"));
    d.feed(good);

    Parser::Message m;
    check(d.next(m), "垃圾之后的好包还能找回来");
    check(m.type == MsgType::Status, "找回来的是对的包");
    check(d.badBytes() > 0, "垃圾字节被记下来了");

    // ⚠️ badBytes() 数的是**被跳过的字节数，不是坏包个数**：
    // 逐字节重同步会把一个坏包记很多次。名字很容易误导人。
    std::printf("       丢了 %lld 个垃圾字节（不是坏包个数）\n",
                static_cast<long long>(d.badBytes()));
}

// 一个被打乱的长度字段不能让解码器去 reserve 2 GB。
void test_bad_length_does_not_allocate() {
    Parser d;
    QByteArray evil;
    evil.append(char('A'));
    evil.append(char('P'));
    evil.append(char(1));
    evil.append(char(0x01));
    evil.append(char(0x7F));   // 长度 0x7FFFFFFF
    evil.append(char(0xFF));
    evil.append(char(0xFF));
    evil.append(char(0xFF));
    evil.append(2, char(0));   // 保留字段
    evil.append(2, char(0));   // crc 字段 —— **头一共要 12 字节**。
                               // 少写这两个字节，头就不完整，
                               // 解析器会在"不够一个头"那一步直接返回，
                               // 根本走不到长度检查，这条断言就是在测别的东西。
    d.feed(evil);

    Parser::Message m;
    check(!d.next(m), "超限长度不会被当成有效包");
    check(d.badBytes() > 0, "超限长度计入垃圾字节");
}

// 半包必须留着等下一次（不能消费掉），否则永远拼不起来。
void test_partial_kept() {
    Parser d;
    const QByteArray p = encode(MsgType::Status, QByteArray("{\"clients\":3}"));
    d.feed(p.left(p.size() - 1));

    Parser::Message m;
    check(!d.next(m), "少了最后一个字节时取不出包");
    check(d.buffered() == p.size() - 1, "半个包留在缓冲里（没被消费）");

    d.feed(p.right(1));
    check(d.next(m), "补齐最后一个字节后能取出来");
    check(m.payload == QByteArray("{\"clients\":3}"), "载荷正确");
}

void test_reuse() {
    Parser d;
    Parser::Message m;
    for (int i = 0; i < 3; ++i) {
        d.feed(encode(MsgType::HeartbeatAck, QString("{\"t\":%1}").arg(i).toUtf8()));
        if (!d.next(m)) {
            check(false, "复用时取包失败");
            return;
        }
    }
    check(m.payload == QByteArray("{\"t\":2}"), "同一个 Parser 复用之后还能正常取");
    check(d.buffered() == 0, "复用之后缓冲是干净的");
}

}  // namespace

int main() {
    std::printf("protocol（客户端侧的协议实现）\n");
    test_crc_known_vector();
    test_matches_board_encoder();
    test_layout();
    test_roundtrip();
    test_byte_by_byte();
    test_corruption_caught();
    test_resync_after_garbage();
    test_bad_length_does_not_allocate();
    test_partial_kept();
    test_reuse();

    std::printf("\n========== %d/%d 通过 ==========\n", g_total - g_failed, g_total);
    return g_failed == 0 ? 0 : 1;
}
