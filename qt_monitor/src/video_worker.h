#pragma once

// 视频通道的客户端：用 libavcodec 直接拉板端的 RTSP 流，解成 QImage。
//
// 为什么不用 Qt Multimedia：jammy 的 Qt 6.2.4 多媒体后端还很早期，而我们要的是
// `rtsp_transport=tcp` / `nobuffer` / `low_delay` 这些**精确的延迟控制**，
// Qt Multimedia 内部的缓冲不透明、延迟会自己长。直接调 libavcodec 可控。
//
// 线程模型：自己的 std::thread 跑**阻塞的**解码循环。
// `av_read_frame` 是阻塞的，硬塞进 Qt 的事件循环要把它拆成一堆状态机，
// 得不偿失。这个对象本身住在 UI 线程，只有 run 循环在解码线程里，
// 两边靠下面这个邮箱交接。
//
// ---------------------------------------------------------------------------
//  单槽邮箱（设计文档第 5 节）
// ---------------------------------------------------------------------------
// 解码线程**不往队列里堆帧**：它只把最新一帧放进一个带锁的槽里，
// 新帧直接覆盖还没被取走的旧帧。这正是要的行为 —— 客户端跟不上时丢的是
// **旧帧**；如果用队列，积压会让"实时监控"慢慢变成"看几秒前的录像"，
// 而且延迟无界增长（板端那条取流线程是同一个道理）。
//
// ⚠️ **所以 `frameReady()` 这个信号故意不带任何参数。**
// 如果写成 `frameReady(QImage)`，QueuedConnection 会把**每一帧**都塞进
// Qt 的事件队列 —— 事件队列就变成了那个我们刚刚避免掉的无界队列，
// 单槽白做了，而且更隐蔽（看上去代码里明明有单槽）。
// 信号只当"槽里有新东西了"的**通知**用，而且只在槽**从空变满**时发一次，
// 所以事件队列里最多只有一个待处理的通知。
//
// 取帧走 `takeLatest()`（UI 线程在收到通知后调用），数据从槽里拿。

#include <QImage>
#include <QObject>
#include <QString>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <mutex>
#include <string>
#include <thread>

struct AVFormatContext;
struct AVCodecContext;
struct SwsContext;

namespace mon {

class VideoWorker : public QObject {
    Q_OBJECT

public:
    explicit VideoWorker(QObject* parent = nullptr);
    ~VideoWorker() override;

    // 下面三个都由 **UI 线程**调用。
    void start(const QString& url);
    void stop();

    // 取走槽里最新的一帧。槽是空的话返回 false（此时 img 不动）。
    // arrivedMs 是这一帧**解出来**的时刻（PC 单调时钟），对齐用它。
    bool takeLatest(QImage& img, qint64& arrivedMs);

    struct Stats {
        bool     up = false;
        QString  info;           // "h264 640x640" 之类
        quint64  decoded = 0;    // 解出来的总帧数
        quint64  delivered = 0;  // 真正交到 UI 的帧数
        quint64  overwritten = 0;// UI 还没取走就被下一帧覆盖的次数（单槽覆盖）
        quint64  reconnects = 0; // 断流重连次数
        double   fps = 0.0;      // 最近窗口的解码帧率
        double   decodeMs = 0.0; // 最近一帧的解码耗时
    };
    Stats stats() const;

    bool isUp() const { return stats().up; }

    // 给 libavformat 的中断回调问的（它由 C 回调直接调，所以要 public）。
    // 返回 true 就让阻塞中的 av_read_frame / avformat_open_input 放弃当前操作。
    bool interruptRequested() const;

signals:
    // **不带参数**，理由见文件头。只在槽从空变满时发。
    void frameReady();
    void up(const QString& info);
    void down(const QString& why);
    void log(const QString& line);
    void statsChanged();

private:
    void loop();                       // 解码线程主体
    // 跑一条 RTSP 会话直到断/停。返回值是**这条会话解出来的帧数** ——
    // loop() 拿它判断"这次连接算不算成功过"：只要出过画面，重连退避就
    // 重置回最小档。不这样的话，一个开了半天、中间断一次的客户端会
    // 带着已经涨到 5 秒的退避一直跑下去（退避只涨不落）。
    quint64 runOnce(const std::string& url);
    bool openInput(const std::string& url, std::string& err);
    void closeInput();
    void deliver(QImage&& img, qint64 arrivedMs);
    void setStats(const Stats& s);

    // --- 解码线程 ---
    std::thread       th_;
    std::atomic<bool> stop_{false};
    std::atomic<bool> busy_{false};    // 循环是不是在跑（防止重复 start）
    std::string       url_;

    // 给 libavformat 的中断回调用：让它能从阻塞的 IO 里退出来。
    // **没有它就没法干净退出** —— 对端不响应时 av_read_frame 会一直卡着。
    std::atomic<qint64> deadlineMs_{0};

    // --- 单槽邮箱 ---
    mutable std::mutex mu_;
    QImage  slot_;
    qint64  slotArrived_ = 0;
    bool    slotFull_ = false;

    // --- 统计（mu_ 保护）---
    Stats st_;

    // --- libav 对象（只在解码线程里碰）---
    AVFormatContext* fmt_ = nullptr;
    AVCodecContext*  dec_ = nullptr;
    SwsContext*      sws_ = nullptr;
    int videoIdx_ = -1;
    int swsW_ = 0, swsH_ = 0;
    int swsFmt_ = -1;
};

}  // namespace mon
