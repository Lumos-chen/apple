#!/usr/bin/env python3
"""元数据通道的联调探针：真的连上去收包、真的下发阈值。

为什么不能只用单元测试（test_wire）代替：
  test_wire 验的是"给我一串字节，拆包对不对"。它验证不了
  **一次 recv 真的会拿到半包**（环回上几乎总是一次一包，写错了也测不出来）、
  **服务端真的按帧在发**、**阈值下发真的改到了流水线**（这中间跨了
  TCP 线程 -> 锁 -> 推理线程三层，任何一层断了都是"看着收得到包、
  但改了没反应"）。

为什么用标准库手写拆包而不是像 Qt 端那样用现成的 JSON 库：
  这里要**独立实现一遍** CRC 和拆包。如果直接复用被测方的代码，
  实现错了会两边一起错、测试照样绿 —— 那就白测了。
  这份的 CRC 是照着 CCITT-FALSE 的定义另写的一遍。

用法:
    meta_probe.py <host> <port> [秒数]

退出码 0 = 全部通过，1 = 有失败。
"""

import json
import socket
import struct
import sys
import time

MAGIC = b"AP"
HDR = 12
MAX_PAYLOAD = 1 << 20

T_DETECTIONS = 0x01
T_STATUS = 0x02
T_SET_THRESHOLD = 0x03
T_ACK = 0x04
T_HEARTBEAT = 0x05
T_HEARTBEAT_ACK = 0x06

TYPE_NAMES = {
    T_DETECTIONS: "DETECTIONS",
    T_STATUS: "STATUS",
    T_SET_THRESHOLD: "SET_THRESHOLD",
    T_ACK: "ACK",
    T_HEARTBEAT: "HEARTBEAT",
    T_HEARTBEAT_ACK: "HEARTBEAT_ACK",
}

_fails = 0
_total = 0


def check(ok, what, extra=""):
    global _fails, _total
    _total += 1
    if ok:
        print(f"  [ ok ] {what}")
    else:
        _fails += 1
        print(f"  [FAIL] {what}" + (f"  <- {extra}" if extra else ""))
    return ok


def crc16(data):
    """CRC16-CCITT (poly 0x1021, init 0xFFFF, 不反转/不异或)。

    **故意照定义另写一遍**，不复用服务端的实现 —— 见文件头的说明。
    """
    crc = 0xFFFF
    for b in data:
        crc ^= b << 8
        for _ in range(8):
            if crc & 0x8000:
                crc = ((crc << 1) ^ 0x1021) & 0xFFFF
            else:
                crc = (crc << 1) & 0xFFFF
    return crc


def packet_crc_ok(pkt):
    want = (pkt[10] << 8) | pkt[11]
    masked = bytearray(pkt)
    masked[10] = 0
    masked[11] = 0
    return crc16(masked) == want


def encode(msg_type, payload: str):
    """magic(2) + ver(1) + type(1) + len(4) + rsvd(2) + crc(2) = 12 字节头。

    ⚠️ CRC **必须连着那 2 个 CRC 字节一起算（当它们是 0）**，不能先算完
       10 字节再补上去。CRC16 是个移位寄存器：**喂一个 0x00 和不喂是
       两件不同的事**。写成 `crc16(head + body)`（25 字节）算出来的值和
       服务端算的（27 字节，中间夹两个 0）不一样。

       这个错很难自己发现，因为**收的方向照样是对的**（接收侧是
       "原位把 crc 字段置 0 再算"，本来就带着那两个字节）。
       所以只有"客户端发、服务端收"这半边才会暴露 —— 而探针自己发的包
       自己从不校验，第一版就是这么错着跑完的（表现是服务端那条
       "丢掉垃圾字节 165 个"）。是联调测试抓出来的，不是单元测试。
    """
    body = payload.encode("utf-8")
    head = MAGIC + bytes([1, msg_type]) + struct.pack(">I", len(body)) + b"\x00\x00"
    assert len(head) == HDR - 2, f"头长 {len(head)}，期望 {HDR - 2}"
    crc = crc16(head + b"\x00\x00" + body)
    return head + struct.pack(">H", crc) + body


class Parser:
    """累积缓冲 + 状态机。和服务端那份是**两份独立实现**。"""

    def __init__(self):
        self.buf = bytearray()
        self.bad = 0

    def feed(self, data):
        self.buf += data

    def next_packet(self):
        while True:
            if len(self.buf) < HDR:
                return None
            if self.buf[0:2] != MAGIC or self.buf[2] != 1:
                del self.buf[0]
                self.bad += 1
                continue
            (length,) = struct.unpack(">I", bytes(self.buf[4:8]))
            if length > MAX_PAYLOAD:
                del self.buf[0]
                self.bad += 1
                continue
            total = HDR + length
            if len(self.buf) < total:
                return None
            pkt = bytes(self.buf[:total])
            if not packet_crc_ok(pkt):
                del self.buf[0]
                self.bad += 1
                continue
            del self.buf[:total]
            return pkt[3], pkt[HDR:].decode("utf-8", "replace")


def main():
    if len(sys.argv) < 3:
        print(__doc__)
        return 2
    host = sys.argv[1]
    port = int(sys.argv[2])
    seconds = float(sys.argv[3]) if len(sys.argv) > 3 else 8.0

    print(f"元数据通道探针 -> {host}:{port}（跑 {seconds:.0f} 秒）")

    # ---- 连接（重试，别和"服务还没起来"较劲）----
    sock = None
    deadline = time.time() + 20.0
    while time.time() < deadline:
        try:
            sock = socket.create_connection((host, port), timeout=3.0)
            break
        except OSError:
            time.sleep(0.4)
    if sock is None:
        check(False, "能连上元数据端口", f"{host}:{port} 连不上")
        return 1
    check(True, "连上元数据端口")
    sock.setblocking(False)

    parser = Parser()
    dets = []          # (到达时刻, count, seq)
    acks = []          # (到达时刻, dict)
    hbacks = 0
    status = 0
    bad_crc = 0
    seqs = []
    raw_packets = 0

    t0 = time.time()
    t_high_sent = None      # 发"高阈值"的时刻
    t_low_sent = None       # 发"低阈值"的时刻
    next_hb = t0 + 1.0

    try:
        while time.time() - t0 < seconds:
            now = time.time()

            # 心跳：每 2 秒一次，和真实 Qt 客户端一样
            if now >= next_hb:
                next_hb = now + 2.0
                sock.sendall(encode(T_HEARTBEAT, '{"t":%d}' % int(now * 1000)))

            # 第一段：把阈值抬到几乎必然为空
            if t_high_sent is None and now - t0 > 1.5:
                sock.sendall(encode(T_SET_THRESHOLD, '{"conf":0.9999}'))
                t_high_sent = now
            # 第二段：恢复
            if t_high_sent is not None and t_low_sent is None and now - t0 > 4.0:
                sock.sendall(encode(T_SET_THRESHOLD, '{"conf":0.25}'))
                t_low_sent = now

            try:
                data = sock.recv(65536)
                if not data:
                    check(False, "服务端还活着", "连接被对端关闭了")
                    break
                parser.feed(data)
            except BlockingIOError:
                time.sleep(0.005)
                continue
            except OSError as e:
                check(False, "读 socket 没出错", str(e))
                break

            while True:
                got = parser.next_packet()
                if got is None:
                    break
                ptype, payload = got
                raw_packets += 1
                t = time.time()
                try:
                    doc = json.loads(payload)
                except ValueError as e:
                    check(False, f"载荷是合法 JSON（类型 {TYPE_NAMES.get(ptype, ptype)}）", str(e))
                    continue

                if ptype == T_DETECTIONS:
                    dets.append((t, doc.get("count", -1), doc.get("seq", -1)))
                    seqs.append(doc.get("seq", -1))
                elif ptype == T_ACK:
                    acks.append((t, doc))
                elif ptype == T_HEARTBEAT_ACK:
                    hbacks += 1
                elif ptype == T_STATUS:
                    status += 1
                else:
                    check(False, "收到的类型是板端会发的那些", str(ptype))
    finally:
        sock.close()

    bad_crc += parser.bad

    # ------------------------------------------------------------------
    print()
    print(f"  收包统计: 检测 {len(dets)} 包, 状态 {status} 包, ACK {len(acks)} 个, "
          f"心跳回应 {hbacks} 个, 总共 {raw_packets} 包")

    # ---- 1. 基本连通 ----
    check(len(dets) >= 8, f"收到 >= 8 包检测结果（实际 {len(dets)}）")
    check(bad_crc == 0, "没有坏包（CRC 全对）", f"丢了 {bad_crc} 字节")

    # ---- 2. 帧号单调 ----
    # 这条查的是"服务端是不是真的每推理一帧发一包"。
    # 如果拆包错了（比如偶尔吞掉半包），seq 就会跳或者乱序 —— 那是
    # 单元测试测不出来的，因为它需要**真实的 TCP 分段**才会发生。
    if len(seqs) >= 2:
        monotonic = all(seqs[i] < seqs[i + 1] for i in range(len(seqs) - 1))
        jumps = [seqs[i + 1] - seqs[i] for i in range(len(seqs) - 1)]
        check(monotonic, "帧号严格递增")
        # 帧号跳变说明"推理在丢帧"或者"发送被覆盖"。
        # 客户端跟不上时被覆盖是**设计好的行为**，所以这里只报告不判失败。
        if jumps:
            print(f"       帧号间隔: 最小 {min(jumps)}, 最大 {max(jumps)}")
    else:
        check(False, "至少要有 2 包检测结果才看得出帧号趋势")

    # ---- 3. 心跳 ----
    check(hbacks >= 1, f"收到心跳回应（{hbacks} 个）")

    # ---- 4. 阈值下发 ----
    check(len(acks) >= 2, f"两次阈值下发都收到 ACK（{len(acks)} 个）")
    if acks:
        check(acks[0][1].get("ok") is True, "抬高阈值那次 ACK 是 ok",
              str(acks[0][1]))
        check(abs(acks[0][1].get("conf", 0) - 0.9999) < 1e-4,
              "ACK 回显的 conf 是 0.9999", str(acks[0][1]))
    if len(acks) >= 2:
        # 回显的必须是**实际生效的值**，不是我们发过去的那个（这两个
        # 在板端被拒、被裁剪、或者有第二个客户端同时改的时候会不一样）。
        check(abs(acks[1][1].get("conf", 0) - 0.25) < 1e-4,
              "第二次 ACK 回显 conf 0.25", str(acks[1][1]))

    # ---- 5. 阈值真的改到了流水线 ----
    # 这一段是整个测试里最有价值的一条：它跨了
    #   TCP 线程 -> MetaServer 解析 -> pipeline 的锁 -> 推理线程读新阈值
    # 四层。任何一层断了，前面那些"收得到包"的检查**全都是绿的**。
    if len(acks) >= 2:
        t_high_ack = acks[0][0]
        t_low_ack = acks[1][0]
        # 留 0.4 秒余量：改阈值那一刻，已经在飞的帧还是按旧阈值处理出来的。
        high_window = [c for (t, c, _) in dets if t_high_ack + 0.4 < t < t_low_ack - 0.05]
        low_window = [c for (t, c, _) in dets if t > t_low_ack + 0.4]
        if high_window:
            check(max(high_window) == 0,
                  f"conf=0.9999 期间检测数归零（看了 {len(high_window)} 包，"
                  f"最大 {max(high_window)}）")
        else:
            check(False, "高阈值那段时间收到了检测包（好判断有没有生效）")
        if low_window:
            check(max(low_window) > 0,
                  f"恢复 conf=0.25 之后又有检测（{len(low_window)} 包，"
                  f"最大 {max(low_window)}）")
        else:
            check(False, "恢复阈值之后收到了检测包")
    else:
        check(False, "没有两次 ACK 就验不了阈值下发")

    print(f"\n========== {_total - _fails}/{_total} 通过 ==========")
    return 0 if _fails == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
