#!/usr/bin/env python3
"""最小 RTSP 客户端：把板子推出来的流真正拉下来，数帧、验 H.264 内容。

为什么不用 ffprobe / VLC：
    验证"PC 能不能拉到流"需要一台**和板子同网的客户端**，而 WSL 里
    ffmpeg / gst / vlc 一个都没有。为了跑一次验证去装上百 MB 的 ffmpeg
    不划算，而且这个客户端还能塞进 ctest 当回归用（纯标准库，零依赖）。

它做什么：
    1) TCP 连 8554，走 RTSP over TCP 的 interleaved 模式（数据和信令复用同一条连接）
    2) OPTIONS -> DESCRIBE -> SETUP -> PLAY
    3) 统计数据：RTP 包数、**marker 位置**（=一个完整帧结束）、
       H.264 NAL 类型分布（SPS/PPS/IDR/非 IDR 片）
    4) 判定：拿到 SPS+PPS+IDR 才算"真在推视频"，
       只有零星几个包就是"连上了但没内容"

⚠️ TCP 上的 RTP 是**字节流**，RTP 包头和 RTSP 响应可能被任意切开 ——
   必须自己攒缓冲，不能假设一次 recv 正好是一个包。这是这个脚本里
   唯一容易写错的地方，所以 recv 循环写成"先尽量从 buffer 里取整帧，
   不够就再 recv"。

用法：
    python3 rtsp_probe.py rtsp://172.20.10.2:8554/live [秒数] [--dump 文件名]
"""

import base64
import socket
import sys
import time
from collections import Counter
from urllib.parse import urlparse

RTSP_VERSION = "RTSP/1.0"


class RtspError(Exception):
    pass


class RtspClient:
    def __init__(self, url, timeout=10.0):
        u = urlparse(url)
        if u.scheme != "rtsp":
            raise RtspError("只支持 rtsp://")
        self.host = u.hostname
        self.port = u.port or 554
        self.path = u.path or "/"
        self.url = url
        self.sock = socket.create_connection((self.host, self.port), timeout=timeout)
        self.sock.settimeout(timeout)
        self.cseq = 0
        self.session = None
        self.buf = b""
        self.sdp = ""
        self.controls = []
        self.control = None

    # ---------- 信令 ----------

    def _request(self, method, url=None, headers=None):
        self.cseq += 1
        lines = [f"{method} {url or self.url} {RTSP_VERSION}",
                 f"CSeq: {self.cseq}",
                 f"User-Agent: apple_board_probe"]
        if self.session:
            lines.append(f"Session: {self.session}")
        for k, v in (headers or {}).items():
            lines.append(f"{k}: {v}")
        msg = "\r\n".join(lines) + "\r\n\r\n"
        self.sock.sendall(msg.encode())
        return self._read_response()

    def _read_response(self):
        """读一个 RTSP 响应（状态行 + 头 + 可选 body）。
        中途可能夹着 interleaved 数据（$ 开头），要跳过并攒进 frame 统计里。"""
        while True:
            head, self.buf = self._split_header(self.buf)
            if head is None:
                self._fill()
                continue
            text = head.decode("utf-8", "replace")
            first = text.split("\r\n", 1)[0]
            parts = first.split(" ", 2)
            if len(parts) < 2 or not parts[1].isdigit():
                raise RtspError(f"看不懂的响应行: {first!r}")
            code = int(parts[1])
            hdrs = {}
            for ln in text.split("\r\n")[1:]:
                if ":" in ln:
                    k, v = ln.split(":", 1)
                    hdrs[k.strip().lower()] = v.strip()
            n = int(hdrs.get("content-length", "0"))
            if n:
                while len(self.buf) < n:
                    self._fill()
                body, self.buf = self.buf[:n], self.buf[n:]
            else:
                body = b""
            if "session" in hdrs:
                self.session = hdrs["session"].split(";")[0].strip()
            return code, hdrs, body

    def _split_header(self, b):
        i = b.find(b"\r\n\r\n")
        if i < 0:
            return None, b
        return b[:i], b[i + 4:]

    def _fill(self):
        chunk = self.sock.recv(65536)
        if not chunk:
            raise RtspError("连接被对端关闭")
        self.buf += chunk

    def describe(self):
        code, _, body = self._request("DESCRIBE", headers={"Accept": "application/sdp"})
        if code != 200:
            raise RtspError(f"DESCRIBE 返回 {code}")
        self.sdp = body.decode("utf-8", "replace")
        self.controls = [ln.split(":", 1)[1].strip()
                         for ln in self.sdp.splitlines()
                         if ln.strip().startswith("a=control:")]
        return self.sdp

    def _setup_url(self, control):
        """把 SDP 里的 a=control 拼成绝对 URL。
        ⚠️ control 值不能猜。mediamtx 里写死 streamid=0 会被判
           "invalid SETUP path" 并**直接关掉连接** —— 而它的日志还会补一句
           "This typically happens when VLC fails a request"，把人往播放器上引，
           其实是客户端拼错了 URL。正确做法是**用 SDP 通告的那个值**。"""
        if control.startswith("rtsp://") or control.startswith("rtsps://"):
            return control
        base = self.url.rstrip("/")
        if control.startswith("/"):
            return f"rtsp://{self.host}:{self.port}{control}"
        return f"{base}/{control}"

    def setup(self):
        trial = list(self.controls) or ["streamid=0", ""]
        last = None
        for control in trial:
            url = self._setup_url(control) if control else self.url
            code, _, _ = self._request(
                "SETUP", url=url,
                headers={"Transport": "RTP/AVP/TCP;unicast;interleaved=0-1"})
            if code == 200:
                self.control = control
                return code
            last = (code, url)
        raise RtspError(f"SETUP 全部失败，最后一次 {last[0]}（URL {last[1]}）")

    def play(self):
        code, _, _ = self._request("PLAY", headers={"Range": "npt=0.000-"})
        if code not in (200, 201):
            raise RtspError(f"PLAY 返回 {code}")
        return code

    def teardown(self):
        try:
            self._request("TEARDOWN")
        except Exception:
            pass
        try:
            self.sock.close()
        except Exception:
            pass

    # ---------- 收流 ----------

    def drain(self, seconds, dump_path=None):
        """收 seconds 秒，返回统计。"""
        packets = 0
        frames = 0
        payload_bytes = 0
        nals = Counter()
        first_ts = None
        last_ts = None
        dump = open(dump_path, "wb") if dump_path else None
        start = time.time()
        deadline = start + seconds
        try:
            while time.time() < deadline:
                # 1) 从 buffer 里取尽可能多的完整 interleaved 包
                while len(self.buf) >= 4 and self.buf[0] == 0x24:
                    ch = self.buf[1]
                    ln = int.from_bytes(self.buf[2:4], "big")
                    if len(self.buf) < 4 + ln:
                        break                # 半个包，去下面 recv 补齐
                    pkt = self.buf[4:4 + ln]
                    self.buf = self.buf[4 + ln:]
                    if ch % 2 == 0:          # 偶数通道是 RTP，奇数是 RTCP
                        st = self._count_rtp(pkt, nals)
                        if st:
                            packets += 1
                            m, ts, payload = st
                            payload_bytes += len(payload)
                            if m:
                                frames += 1
                            if first_ts is None:
                                first_ts = ts
                            last_ts = ts
                            if dump is not None:
                                dump.write(payload)

                # 2) 夹在流中间的 RTSP 响应（服务端主动发的东西）。
                # ⚠️ 判据只能是 "RTSP/" 开头。**不能写成 buf[0] == '$' 或
                #    "buf 里有 \r\n"** —— 上面那个 break 留下的正是"$ 开头的
                #    半个包"，会被误判成响应而送去解析：解析函数找不到
                #    \r\n\r\n 就一路 recv，于是把后面所有 RTP 数据当垃圾吞掉，
                #    统计恒为 0，一直卡到服务端 60 秒超时。
                #    症状是"SETUP/PLAY 都 200，但一个包都收不到"。踩过。
                if self.buf.startswith(b"RTSP/"):
                    try:
                        self._read_response()
                        continue
                    except Exception:
                        pass

                # 3) 其它情况：数据还没到齐，继续收
                self._fill()
        except socket.timeout:
            pass
        finally:
            if dump is not None:
                dump.close()
        elapsed = time.time() - start
        return {
            "packets": packets,
            "frames": frames,
            "payload_bytes": payload_bytes,
            "nals": nals,
            "elapsed": elapsed,
            "first_ts": first_ts,
            "last_ts": last_ts,
        }

    @staticmethod
    def _count_rtp(pkt, nals):
        """剥掉 RTP 头，统计 H.264 NAL 类型。返回 (marker, timestamp, payload)。"""
        if len(pkt) < 12:
            return None
        v = pkt[0] >> 6
        if v != 2:
            return None
        cc = pkt[0] & 0x0F
        marker = bool(pkt[1] & 0x80)
        ts = int.from_bytes(pkt[4:8], "big")
        off = 12 + 4 * cc
        if pkt[0] & 0x10:                    # extension
            if len(pkt) < off + 4:
                return None
            ext_len = int.from_bytes(pkt[off + 2:off + 4], "big")
            off += 4 + 4 * ext_len
        if off >= len(pkt):
            return None
        payload = pkt[off:]
        if not payload:
            return None
        ntype = payload[0] & 0x1F
        if ntype == 28:                      # FU-A 分片
            if len(payload) > 1:
                nals[f"FU-A(内层 {payload[1] & 0x1F})"] += 1
        else:
            nals[ntype] += 1
        return marker, ts, payload


NAL_NAMES = {1: "非IDR片", 5: "IDR片", 6: "SEI", 7: "SPS", 8: "PPS", 9: "AUD", 12: "填充"}


def main():
    if len(sys.argv) < 2:
        print(__doc__)
        return 2
    url = sys.argv[1]
    secs = float(sys.argv[2]) if len(sys.argv) > 2 and not sys.argv[2].startswith("-") else 10.0
    dump_path = None
    if "--dump" in sys.argv:
        dump_path = sys.argv[sys.argv.index("--dump") + 1]

    print(f"目标  : {url}")
    try:
        c = RtspClient(url)
        print(f"连上了: {c.host}:{c.port}")

        sdp = c.describe()
        print()
        print("== SDP ==")
        for ln in sdp.strip().splitlines():
            print("  " + ln)

        code = c.setup()
        print(f"\nSETUP : {code}  control={c.control!r}  session={c.session}")
        code = c.play()
        print(f"PLAY  : {code}")
    except RtspError as e:
        print(f"\n[FAIL] {e}")
        if "连接被对端关闭" in str(e):
            print("       服务端把连接关了。最常见的原因：")
            print("       1) 路径下没有流正在推 —— 板子上看 /tmp/mediamtx.log 有没有")
            print("          \"is publishing to path 'live'\"")
            print("       2) SETUP 的 URL 和 SDP 里的 a=control 对不上")
        return 1

    print(f"\n收流 {secs:.0f} 秒…")
    st = c.drain(secs, dump_path)
    c.teardown()

    print()
    print("== 结果 ==")
    print(f"RTP 包        : {st['packets']}")
    print(f"完整帧(marker): {st['frames']}")
    print(f"负载字节      : {st['payload_bytes']}")
    if st["elapsed"] > 0:
        print(f"时长          : {st['elapsed']:.2f} 秒")
        print(f"帧率          : {st['frames'] / st['elapsed']:.2f} fps")
        print(f"码率          : {st['payload_bytes'] * 8 / st['elapsed'] / 1e6:.2f} Mbps")
    span_s = None
    if st["first_ts"] is not None and st["last_ts"] is not None:
        span_ticks = st["last_ts"] - st["first_ts"]
        span_s = span_ticks / 90000.0
        print(f"RTP 时间戳跨度: {span_ticks} ticks = {span_s:.2f} 秒（90kHz）")
        if st["elapsed"] > 0:
            print(f"媒体时钟/真实时钟: {span_s / st['elapsed']:.2f}  "
                  f"(=1.00 正常；>1 快放，<1 慢放)")
    print()
    print("== H.264 NAL 类型 ==")
    for k, v in sorted(st["nals"].items(), key=lambda kv: -kv[1]):
        name = NAL_NAMES.get(k, "")
        print(f"  {k:<22} {v:>6}  {name}")
    if dump_path:
        print(f"\n裸 H.264 已存: {dump_path}")

    print()
    ok = True
    if st["packets"] == 0:
        print("[FAIL] 一个 RTP 包都没收到 —— 连上了但没有流")
        return 1

    nals = st["nals"]
    sps_in_band = bool(nals.get(7)) or any("内层 7" in str(k) for k in nals)
    # ⚠️ GStreamer 的 rtspclientsink 默认**不把 SPS/PPS 塞进码流**，而是通过
    #    SDP 的 sprop-parameter-sets 带外传给客户端 —— 这是完全合法的做法，
    #    解码器照样能起播。所以"码流里没有 NAL 7"**不等于**有问题，
    #    只有 SDP 里也没有才算真的没参数集。一开始这条判成了 WARN，是误报。
    sps_in_sdp = "sprop-parameter-sets=" in sdp
    if not sps_in_band and not sps_in_sdp:
        print("[FAIL] SPS/PPS 既不在码流里、也不在 SDP 里 —— 解码器无法起播")
        ok = False
    elif not sps_in_band and sps_in_sdp:
        print("[OK] SPS/PPS 走 SDP 的 sprop-parameter-sets 带外传输（正常做法）")

    if not (nals.get(5) or any("内层 5" in str(k) for k in nals)):
        print("[WARN] 没看到 IDR 片（NAL 5）—— 没有关键帧，客户端起播会等很久")
        ok = False
    if st["frames"] == 0:
        print("[WARN] 没有任何带 marker 的完整帧")
        ok = False

    # 媒体时钟必须跟着真实时钟走。偏离说明时间戳是按 caps 的 framerate
    # 生成的（gst 那边漏了 filesrc do-timestamp=true），播放器会快放/慢放。
    if span_s is not None and st["elapsed"] > 1.0:
        ratio = span_s / st["elapsed"]
        if ratio < 0.75 or ratio > 1.33:
            print(f"[FAIL] 媒体时钟是真实时钟的 {ratio:.2f} 倍 —— "
                  f"播放速度不对。多半是 gst 那条命令漏了 do-timestamp=true")
            ok = False

    if ok:
        print(f"[PASS] 流是真的：{st['packets']} 个 RTP 包、{st['frames']} 帧、"
              f"{st['frames'] / st['elapsed']:.2f} fps、时间戳跟真实时钟一致")
    return 0 if ok else 1


if __name__ == "__main__":
    sys.exit(main())
