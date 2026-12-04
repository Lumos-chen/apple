#include "video_worker.h"

#include <QElapsedTimer>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/error.h>
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
}

#include "types.h"

namespace mon {
namespace {

// 单次读的超时。**这不是可有可无的**：对端拔网线时 TCP 不会立刻告诉
// av_read_frame 对端没了，内核要重传、要等超时，默认可能几十秒到几分钟。
// 期间 UI 上就是画面冻住、什么提示都没有。
constexpr qint64 kReadTimeoutMs = 4000;

// 断流后的重连退避。和元数据通道**各自独立**（设计文档第 6 节）：
// 视频断了目标列表继续刷，元数据断了画面继续播。
//
// 第一档给 500 ms（不是 1 秒）：实测失败最多的一种是**流开头的 GOP 是坏的**，
// 表现是 find_stream_info 报 "Could not find codec parameters ... unspecified size"
// 或者连上了但一个包都解不出来。这种情况**换一条新连接就好了**（新的会话从
// 新的关键帧开始），是能自愈的；退避太长只会让"画面要等 5 秒才出来"。
constexpr int kBackoffMs[] = {500, 1000, 2000, 5000};
constexpr int kBackoffCount = int(sizeof(kBackoffMs) / sizeof(kBackoffMs[0]));

// 会话起手的看门狗：连上之后这么久还**一帧都没解出来**，就认为这条会话
// 已经废了，主动断开重连。
//
// 为什么需要它（实测踩到的）：板端 gst 推的流，开头那个 GOP 偶尔是坏的。
// 坏 GOP 会把解码器的参考帧状态带坏，后面即使来的是好包也一直
// "error while decoding MB ... byconcealing ..." 解不出画面 —— **不会自愈**。
// 而 av_read_frame 照样正常返回包，所以读超时那条路永远不触发：
// 客户端会显示"已连上"，然后画面一直黑着，一帧不吐，也不重连。
// 实测 4 次里中过 1 次，静默地挂着，从日志上看和"板端没推流"一模一样。
constexpr qint64 kWarmupMs = 4000;

// 统计发布间隔。
constexpr qint64 kStatsMs = 500;

QString avErr(int e) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(e, buf, sizeof(buf));
    return QString::fromUtf8(buf);
}

// libavformat 会周期性地调这个（在阻塞 IO 的等待里也会调），返回非 0 就放弃
// 当前操作并返回 AVERROR_EXIT。**没有它就退不干净**：stop() 只能干等
// av_read_frame 自己醒过来。
int interruptCb(void* opaque) {
    auto* self = static_cast<VideoWorker*>(opaque);
    return self->interruptRequested() ? 1 : 0;
}

}  // namespace

VideoWorker::VideoWorker(QObject* parent) : QObject(parent) {}

VideoWorker::~VideoWorker() {
    stop();
}

void VideoWorker::start(const QString& url) {
    stop();                       // 先停掉上一条，避免两个循环同时写槽
    url_ = url.toStdString();
    stop_.store(false);
    deadlineMs_.store(0);

    {
        std::lock_guard<std::mutex> lk(mu_);
        st_ = Stats();
        slot_ = QImage();
        slotFull_ = false;
    }

    busy_.store(true);
    th_ = std::thread([this] {
        loop();
        busy_.store(false);
    });
}

void VideoWorker::stop() {
    stop_.store(true);
    // 把 deadline 拨到"已经过期"，这样即使循环刚设完 now+4s，
    // 中断回调也会因为 stop_ 立刻返回 1。两个条件都要有：
    // stop_ 管正常情况，deadline 管 stop_ 还没来得及设就被 IO 挡住的情况。
    deadlineMs_.store(nowMonoMs());
    if (th_.joinable()) th_.join();
}

bool VideoWorker::interruptRequested() const {
    if (stop_.load()) return true;
    const qint64 d = deadlineMs_.load();
    return d > 0 && nowMonoMs() > d;
}

bool VideoWorker::takeLatest(QImage& img, qint64& arrivedMs) {
    std::lock_guard<std::mutex> lk(mu_);
    if (!slotFull_) return false;
    img = std::move(slot_);
    arrivedMs = slotArrived_;
    slotFull_ = false;
    return true;
}

VideoWorker::Stats VideoWorker::stats() const {
    std::lock_guard<std::mutex> lk(mu_);
    return st_;
}

void VideoWorker::setStats(const Stats& s) {
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_ = s;
    }
    // 出了锁再发信号：直接在锁里 emit，如果接收方是 DirectConnection
    // 就会回头调 stats() 拿锁 —— 自己等自己。
    emit statsChanged();
}

void VideoWorker::deliver(QImage&& img, qint64 arrivedMs) {
    bool notify = false;
    {
        std::lock_guard<std::mutex> lk(mu_);
        if (slotFull_) {
            // UI 还没取走上一帧就被覆盖了。**这是设计行为**（单槽），
            // 但要计数 —— 它是"UI 侧跟不上"的唯一指标，
            // 不显示的话画面卡会被误判成板端不推流。
            ++st_.overwritten;
        } else {
            ++st_.delivered;
            notify = true;        // 槽从空变满，通知一次
        }
        ++st_.decoded;
        slot_ = std::move(img);
        slotArrived_ = arrivedMs;
        slotFull_ = true;
    }
    if (notify) emit frameReady();
}

bool VideoWorker::openInput(const std::string& url, std::string& err) {
    // 必须先自己 alloc 再 open：中断回调要挂在 open 之前，
    // 否则 avformat_open_input 自己就可能卡在对端不响应上，那时候还没回调。
    fmt_ = avformat_alloc_context();
    if (fmt_ == nullptr) {
        err = "avformat_alloc_context 失败";
        return false;
    }
    fmt_->interrupt_callback.callback = &interruptCb;
    fmt_->interrupt_callback.opaque = this;

    // ---- 解复用选项：**故意只留最少的一组** ----
    //
    // 这里原来挂着一堆"低延迟"选项（fflags=nobuffer、max_delay、
    // reorder_queue_size=0、flags=low_delay、AVFMT_FLAG_NOBUFFER）。它们被删掉
    // 是**实测**的结果，不是审美：
    //
    // 症状：客户端大约 1/3 的会话解不出画面，报
    //   [rtsp] CSeq 4 expected, 0 received.
    //   [h264] error while decoding MB 25 12, bytestream -7
    //   [rtsp] Could not find codec parameters for stream 0 ... unspecified size
    // "bytestream -7" 是**码流被截断**（宏块解到一半数据没了），
    // "CSeq ... 0 received" 是 RTSP 控制/媒体通道**错位**。两者合起来指向
    // 同一件事：RTP 分片（FU-A）没有按序重装就被喂给了解码器 —— 而
    // `reorder_queue_size=0` 干的正是"不重排，收到什么给什么"。
    //
    // 怎么证的（都是反过来的，这一步很重要）：
    //   1. 同一时刻用 **ffmpeg CLI**（只给 -rtsp_transport tcp）连同一条流，
    //      连续 8 段每段 4 秒，段段 40~41 帧、0 条坏宏块 —— **流是好的**；
    //   2. 所以问题在我的选项上，不在板上。
    // 早先那版 A/B（probe_decode.cpp）之所以给了"这些选项无害"的错误结论，
    // 是因为它测的是**已经稳定推了一会儿**的流，而且每种只试了一次 ——
    // 一个 1/3 概率的故障，试一次碰不到太正常了。
    //
    // 现在的取舍：**只要 rtsp_transport=tcp**（这条是真正必需的：
    // 这个网络下 UDP 不工作，会报 "unspecified size"）。
    // 低延迟那点收益是几十毫秒，而它带来的是 1/3 的概率整路画面出不来 ——
    // 完全不值。真要抠延迟，也得先有"稳定出画"这个前提。
    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rtsp_transport", "tcp", 0);   // TCP：UDP 在这个网络下不通
    av_dict_set(&opts, "stimeout", "5000000", 0);     // 5s（微秒），socket IO 超时

    deadlineMs_.store(nowMonoMs() + kReadTimeoutMs);
    int r = avformat_open_input(&fmt_, url.c_str(), nullptr, &opts);
    av_dict_free(&opts);          // 无论成败都要放
    if (r < 0) {
        err = "打不开 " + url + ": " + avErr(r).toStdString();
        closeInput();
        return false;
    }

    deadlineMs_.store(nowMonoMs() + kReadTimeoutMs);
    r = avformat_find_stream_info(fmt_, nullptr);
    if (r < 0) {
        err = "find_stream_info 失败: " + avErr(r).toStdString();
        closeInput();
        return false;
    }

    // 注意这里**不能**是 `const AVCodec*`：FFmpeg 4.4 的 av_find_best_stream
    // 要的是 `AVCodec**`（新版才改成 const）。写 const 在这里是编译错误。
    AVCodec* codec = nullptr;
    videoIdx_ = av_find_best_stream(fmt_, AVMEDIA_TYPE_VIDEO, -1, -1, &codec, 0);
    if (videoIdx_ < 0 || codec == nullptr) {
        err = "流里没有视频轨";
        closeInput();
        return false;
    }

    dec_ = avcodec_alloc_context3(codec);
    if (dec_ == nullptr) {
        err = "avcodec_alloc_context3 失败";
        closeInput();
        return false;
    }
    avcodec_parameters_to_context(dec_, fmt_->streams[videoIdx_]->codecpar);
    // 低延迟：B 帧重排会引入固定的额外延迟，实时监控不需要。
    dec_->flags |= AV_CODEC_FLAG_LOW_DELAY;

    r = avcodec_open2(dec_, codec, nullptr);
    if (r < 0) {
        err = QStringLiteral("avcodec_open2(%1) 失败: %2")
                  .arg(QString::fromUtf8(codec->name), avErr(r))
                  .toStdString();
        closeInput();
        return false;
    }

    char info[128];
    std::snprintf(info, sizeof(info), "%s %dx%d", dec_->codec->name,
                  dec_->width, dec_->height);
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.info = QString::fromUtf8(info);
        st_.up = true;
    }
    return true;
}

void VideoWorker::closeInput() {
    if (sws_ != nullptr) {
        sws_freeContext(sws_);
        sws_ = nullptr;
    }
    swsW_ = swsH_ = 0;
    swsFmt_ = -1;
    if (dec_ != nullptr) {
        avcodec_free_context(&dec_);
        dec_ = nullptr;
    }
    if (fmt_ != nullptr) {
        avformat_close_input(&fmt_);   // 会一并 free，不要再 avformat_free_context
        fmt_ = nullptr;
    }
    videoIdx_ = -1;
    {
        std::lock_guard<std::mutex> lk(mu_);
        st_.up = false;
    }
}

quint64 VideoWorker::runOnce(const std::string& url) {
    std::string err;
    if (!openInput(url, err)) {
        emit down(QString::fromUtf8(err.c_str()));
        closeInput();
        return 0;
    }

    QString info;
    {
        std::lock_guard<std::mutex> lk(mu_);
        info = st_.info;
    }
    emit log(QStringLiteral("视频已连上：%1").arg(info));
    emit up(info);

    AVPacket* pkt = av_packet_alloc();
    AVFrame*  frm = av_frame_alloc();
    if (pkt == nullptr || frm == nullptr) {
        emit down(QStringLiteral("av_packet/frame_alloc 失败"));
        av_packet_free(&pkt);
        av_frame_free(&frm);
        closeInput();
        return 0;
    }

    QElapsedTimer t;
    quint64 windowFrames = 0;
    quint64 sessionFrames = 0;    // 整条会话解出来的帧数（看门狗 + 退避重置都用它）
    quint64 sessionPackets = 0;   // 整条会话收到的视频包数（只为了把失败原因说清楚）
    const qint64 sessionStart = nowMonoMs();
    qint64  windowStart = nowMonoMs();
    qint64  lastStats = windowStart;
    double  lastDecodeMs = 0.0;
    QString reason;

    while (!stop_.load()) {
        // ---- 起手看门狗：连上了但一直解不出画面 ----
        // 见 kWarmupMs 的说明。放在读之前：坏 GOP 的情况下 av_read_frame
        // 会一直好好地返回包，只有"解出多少帧"这个计数能发现问题。
        if (sessionFrames == 0 && nowMonoMs() - sessionStart > kWarmupMs) {
            reason = QStringLiteral("连上 %1 秒一帧都没解出来（收到 %2 个包）。"
                                    "多半是流开头那个 GOP 是坏的，重连换一条")
                         .arg(kWarmupMs / 1000).arg(sessionPackets);
            break;
        }

        deadlineMs_.store(nowMonoMs() + kReadTimeoutMs);
        const int rr = av_read_frame(fmt_, pkt);
        if (rr < 0) {
            // AVERROR_EXIT 是我们的中断回调干的（超时或 stop），
            // 和"对端关了"要分开说 —— 不然超时会报成"对端关闭"，误导排查。
            if (rr == AVERROR_EXIT) {
                reason = stop_.load() ? QStringLiteral("已停止")
                                      : QStringLiteral("读超时（%1 秒没有数据）")
                                            .arg(kReadTimeoutMs / 1000);
            } else {
                reason = QStringLiteral("读流结束: %1").arg(avErr(rr));
            }
            av_packet_unref(pkt);
            break;
        }

        if (pkt->stream_index != videoIdx_) {
            av_packet_unref(pkt);
            continue;
        }
        ++sessionPackets;

        t.start();
        const int sret = avcodec_send_packet(dec_, pkt);
        av_packet_unref(pkt);
        if (sret < 0 && sret != AVERROR(EAGAIN)) {
            emit log(QStringLiteral("送包失败（跳过）: %1").arg(avErr(sret)));
            continue;
        }

        while (!stop_.load()) {
            const int gret = avcodec_receive_frame(dec_, frm);
            if (gret == AVERROR(EAGAIN) || gret == AVERROR_EOF) break;
            if (gret < 0) {
                emit log(QStringLiteral("解码失败（跳过）: %1").arg(avErr(gret)));
                break;
            }

            const int w = frm->width;
            const int h = frm->height;
            if (sws_ == nullptr || w != swsW_ || h != swsH_ || frm->format != swsFmt_) {
                if (sws_ != nullptr) sws_freeContext(sws_);
                // RGB24 而不是 RGBA：QImage::Format_RGB888 直接能吃，
                // 少一次格式转换。宽度 640 时 bytesPerLine 正好是 1920，
                // 不存在对齐填充的问题（但下面还是按 bytesPerLine 走，稳妥）。
                sws_ = sws_getContext(w, h, static_cast<AVPixelFormat>(frm->format),
                                      w, h, AV_PIX_FMT_RGB24, SWS_BILINEAR,
                                      nullptr, nullptr, nullptr);
                swsW_ = w;
                swsH_ = h;
                swsFmt_ = frm->format;
                if (sws_ == nullptr) {
                    emit log(QStringLiteral("sws_getContext 失败 %1x%2").arg(w).arg(h));
                    av_frame_unref(frm);
                    continue;
                }
            }

            QImage img(w, h, QImage::Format_RGB888);
            uint8_t* dst[4] = {img.bits(), nullptr, nullptr, nullptr};
            int dstStride[4] = {int(img.bytesPerLine()), 0, 0, 0};
            sws_scale(sws_, frm->data, frm->linesize, 0, h, dst, dstStride);
            av_frame_unref(frm);

            lastDecodeMs = double(t.nsecsElapsed()) / 1e6;
            ++windowFrames;
            ++sessionFrames;
            // arrivedMs 取**解出来**的时刻，不是包到达的时刻：
            // 对齐时它要和元数据的到达时刻比，用"能显示的时刻"更公道。
            deliver(std::move(img), nowMonoMs());

            const qint64 now = nowMonoMs();
            if (now - lastStats >= kStatsMs) {
                Stats s = stats();
                const qint64 span = now - windowStart;
                s.fps = span > 0 ? double(windowFrames) * 1000.0 / double(span) : 0.0;
                s.decodeMs = lastDecodeMs;
                setStats(s);
                windowFrames = 0;
                windowStart = now;
                lastStats = now;
            }
        }
    }

    av_packet_free(&pkt);
    av_frame_free(&frm);
    closeInput();
    if (!stop_.load()) {
        emit down(reason.isEmpty() ? QStringLiteral("流断了") : reason);
    }
    return sessionFrames;
}

void VideoWorker::loop() {
    int backoffIdx = 0;
    while (!stop_.load()) {
        emit log(QStringLiteral("连接视频 %1 …").arg(QString::fromStdString(url_)));
        const quint64 frames = runOnce(url_);
        if (stop_.load()) break;

        // **出过画面才算这次连接是成功的**，退避重置回最小档。
        // 退避只涨不落是个真踩过的坑：开了半天的客户端中间断一次，
        // 之后就一直带着 5 秒的退避重连 —— 明明链路是好的。
        // 反过来，"连上了但一帧不出"那种不能重置（那不是成功的连接），
        // 否则会退化成每 4 秒雷打不动地重试一次。
        if (frames > 0) backoffIdx = 0;

        {
            Stats s = stats();
            ++s.reconnects;
            s.fps = 0.0;
            setStats(s);
        }
        const int ms = kBackoffMs[backoffIdx];
        if (backoffIdx < kBackoffCount - 1) ++backoffIdx;

        // 分段睡：stop() 之后不用等满退避时间。
        const qint64 until = nowMonoMs() + ms;
        while (!stop_.load() && nowMonoMs() < until) {
            std::this_thread::sleep_for(std::chrono::milliseconds(50));
        }
    }
}

}  // namespace mon
