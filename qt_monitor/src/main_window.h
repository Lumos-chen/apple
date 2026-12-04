#pragma once

// 主窗口：视频区 / 目标列表 / 告警 / 日志 / 状态栏。
//
// 线程边界（设计文档第 3 节）：**UI 线程不做任何 IO、不做任何解码**。
//   网络线程  --(QueuedConnection)-->  UI 线程
//   视频线程  --(QueuedConnection)-->  UI 线程
// 两条通道各自独立：视频断了目标列表继续刷，网络断了画面继续播。
//
// 刷新节流：板端推理 ~26 fps，而人眼在列表这种密集控件上分辨不了 26 Hz；
// 每帧都重建表格的话，UI 线程会变成整条链路的瓶颈，而且**卡的是显示、
// 看起来像板端掉帧**。所以表格按 ~7 Hz 节流，视频区按到达即画。

#include <QElapsedTimer>
#include <QHash>
#include <QMainWindow>
#include <QThread>

#include "net_worker.h"
#include "types.h"
#include "video_view.h"
#include "video_worker.h"

class QLabel;
class QLineEdit;
class QPlainTextEdit;
class QSlider;
class QSpinBox;
class QTableWidget;
class QTimer;
class QToolButton;

namespace mon {

class MainWindow : public QMainWindow {
    Q_OBJECT

public:
    explicit MainWindow(QWidget* parent = nullptr);
    ~MainWindow() override;

    // 从命令行/演示源接管：让外部也能往窗口里灌元数据（--demo 用）。
    void feedMeta(const FrameMeta& f);

    // 设置地址并连过去。**自动连和用户点"连接"走同一条路** ——
    // 两套代码的话，只有一套会被测到。
    void connectTo(const QString& host, quint16 port);

    // 视频通道（RTSP）。和元数据通道各走各的，互不影响。
    void startVideo(const QString& url);
    void stopVideo();

    // 自检用：把阈值滑块设成给定值并下发。
    // **走的是用户拖完滑块松手之后那条一模一样的路**（改滑块 → 触发下发），
    // 不是另开一条直接发协议的路 —— 那样测的就不是用户会走的那条路了。
    void applyThreshold(double conf, double iou);

    // ---- 自检（--selftest）----
    // 不打开窗口（QT_QPA_PLATFORM=offscreen）也能验"数据有没有走到 UI 这一层"。
    // 这不是替代肉眼看窗口，是替代**我**肉眼看窗口：跑在 CI/无人值守里，
    // 用数字证明"连上了、收到了、解析对了、累计统计动了"。
    quint64 rxFrames() const { return rxFrames_; }
    qint64  uiFrames() const { return cumFrames_; }
    quint64 skippedTotal() const { return skippedTotal_; }
    bool    isConnected() const { return connected_; }
    // 视频侧：解出来的帧数 / 真正画到控件上的帧数 /
    // 有多少帧配上了元数据（对齐成功的帧数，M3 的核心指标）。
    quint64 videoDecoded() const { return videoDecoded_; }
    quint64 videoShown() const { return videoShown_; }
    quint64 pairedFrames() const { return pairedFrames_; }
    QString summary() const;

signals:
    void requestStart(const QString& host, quint16 port);
    void requestStop();
    void requestThreshold(double conf, double iou);
    void requestReconnect();

private slots:
    void onConnected(const QString& peer);
    void onDisconnected(const QString& why);
    void onFrameMeta(const mon::FrameMeta& f);
    void onDeviceStatus(const mon::DeviceStatus& s);
    void onThresholdAcked(bool ok, double conf, double iou);
    // 把滑块当前的值下发下去。滑块的 valueChanged 会**去抖**（见
    // kThresholdDebounceMs）：拖一次滑块会发几十个 valueChanged，
    // 每个都发一包的话，板端每包都要重新读一次配置，而我们只想让它
    // 在用户松手之后生效一次。
    void sendThresholdNow();
    void onCounters(quint64 frames, qint64 badBytes, quint64 heartbeats,
                    quint64 hbAcks, quint64 acks);
    void onLog(const QString& line);
    void refreshPanels();

    // --- 视频通道 ---
    // 收到"槽里有新帧"的通知（**通知不带数据**，见 video_worker.h），
    // 到这里才去槽里取，并顺手做对齐。
    void onVideoFrameReady();
    void onVideoUp(const QString& info);
    void onVideoDown(const QString& why);
    void onVideoStats();

private:
    void buildUi();
    void buildToolbar();
    void updateStatusBar();
    void appendLog(const QString& line);

    // --- 控件 ---
    VideoView*      view_ = nullptr;
    QTableWidget*   table_ = nullptr;
    QPlainTextEdit* logBox_ = nullptr;
    QLabel*         alarmLabel_ = nullptr;
    QLabel*         classLabels_[kClassCount] = {};
    QLabel*         connLabel_ = nullptr;
    QLabel*         statLabel_ = nullptr;
    QLabel*         boardLabel_ = nullptr;
    QLineEdit*      hostEdit_ = nullptr;
    QSpinBox*       portSpin_ = nullptr;
    QToolButton*    connectBtn_ = nullptr;
    QLineEdit*      urlEdit_ = nullptr;
    QToolButton*    videoBtn_ = nullptr;
    bool            videoOn_ = false;

    // --- 阈值下发（M4）---
    // ⚠️ 这里的核心区分：**滑块是"本客户端请求的值"，回显才是"板端生效的值"。**
    // 两者可能不一样（板端裁剪、拒绝、或者有第二个客户端同时在改），
    // 所以界面上必须显示回显值、并且在不一致时说清楚，不能拿滑块的值冒充
    // "板端现在用的是这个"。
    QSlider*        confSlider_ = nullptr;
    QSlider*        iouSlider_ = nullptr;
    QLabel*         confVal_ = nullptr;
    QLabel*         iouVal_ = nullptr;
    QLabel*         thrAckLabel_ = nullptr;
    QTimer*         thrDebounce_ = nullptr;

    double  reqConf_ = 0.25, reqIou_ = 0.45;   // 最近一次请求下发的值
    bool    haveAck_ = false;                  // 收到过回显没有
    bool    ackOk_ = false;                    // 最近一次回显是接受还是拒绝
    double  ackConf_ = 0.0, ackIou_ = 0.0;     // 板端**实际生效**的值
    quint64 thrSent_ = 0;                      // 下发过多少次（汇总里要看）

    // ---- 「阈值前 / 阈值后」的分数窗口 ----
    //
    // ⚠️ **为什么相机那条路不能用"框数变少"当判据**（夹具那条用的就是框数）：
    //    夹具是 20 张定死的图，A/B 两次跑唯一的变量就是阈值；相机是**活的**，
    //    两次跑的画面里苹果数就不一样 —— "框变少了"什么都证明不了。
    //    但有一条判据和画面**无关**：板端把 conf 抬到 0.95 之后，
    //    **它吐出来的每一个框分数都必须 >= 0.95**（阈值就是干这个的）。
    //    所以这里记的是分数分布，不是框数。
    //
    // 桶的边界 = **第一次下发阈值**的时刻，中间留 kThrGuardMs 保护带：
    // 下发到板端生效只差几毫秒，但**已经在路上**的那些元数据还是旧阈值的结果，
    // 不隔离掉就会把旧阈值的低分框算进"下发后"，判据直接失效。
    // 空窗口用 2.0 表示（分数最大是 1.0，所以 2.0 一定大于任何真实分数）。
    // 除了框数还要记**帧数**：阈值抬得够高时板端会一个框都不吐，
    // 那是**通过**的样子，但要和"这段时间元数据通道根本没来包"分开 ——
    // 只看框数的话这两种都是 0，会把通过误判成失败。
    quint64 scoreBeforeFrames_ = 0;
    quint64 scoreAfterFrames_  = 0;
    quint64 scoreBeforeBoxes_ = 0;
    quint64 scoreAfterBoxes_  = 0;
    double  scoreBeforeMin_ = 2.0;
    double  scoreAfterMin_  = 2.0;
    qint64  thrFirstSentMs_ = -1;   // 第一次下发阈值的时刻（本地单调钟），-1 = 还没发过

    void refreshThresholdLabel();

    // --- 线程与工作者 ---
    QThread*    netThread_ = nullptr;
    NetWorker*  net_ = nullptr;
    // 视频工作者**不搬线程**：它自己内部有 std::thread 跑解码循环，
    // 对象本身留在 UI 线程（见 video_worker.h）。
    VideoWorker* video_ = nullptr;

    // --- 数据 ---
    // 元数据环形缓冲放在 UI 线程：视频线程只知道"这一帧什么时候到的"，
    // 由 UI 线程按到达时刻去缓冲里找最近的一条 —— 这样缓冲只被一个
    // 线程碰，不需要加锁。见 MetaStore 的说明（这是**近似**对齐）。
    MetaStore store_;
    FrameMeta latest_;
    bool hasLatest_ = false;
    bool panelsDirty_ = false;

    // 累计计数（自本次连接起）
    quint64 cumFrames_ = 0;
    QHash<int, quint64> cumByClass_;

    QTimer* panelTimer_ = nullptr;
    bool connected_ = false;

    // 统计
    quint64 rxFrames_ = 0;
    qint64  badBytes_ = 0;
    quint64 heartbeats_ = 0;
    quint64 hbAcks_ = 0;      // 心跳回应（0x06），证明板端还活着
    quint64 acks_ = 0;        // 阈值下发确认（0x04）——和上面不是一回事
    quint64 skippedTotal_ = 0;
    DeviceStatus status_;
    QElapsedTimer since_;

    // --- 视频通道 ---
    quint64 videoDecoded_ = 0;    // 板端解出来的帧数（VideoWorker 侧的计数）
    quint64 videoShown_ = 0;      // 真正画到控件上的帧数
    quint64 pairedFrames_ = 0;    // 其中配上了元数据的帧数（对齐成功）

    // **对齐误差**：这一帧视频的到达时刻，和配给它的那条元数据的到达时刻，
    // 相差多少毫秒。两者都是 PC 时钟，所以这个差值**是有物理意义的** ——
    // 它直接说明"两条通道对得有多齐"，也就是近似对齐最多能偏多少。
    // 在循环里每隔 kAlignMax 帧记一个（见 onVideoFrameReady）。
    MedianWindow alignErrMs_;
    int          alignCountdown_ = 0;
    int          alignOutliersLogged_ = 0;   // 异常样本只报前几条，别刷屏

    // 板端时钟和 PC 时钟的差（arrivedMs - tsMs 的中位数）。
    // ⚠️ **这不是延迟**：里面含着一个完全任意的常数（两个时钟没有共同原点，
    // 实测差了一百多秒），延迟那几十毫秒完全淹没在里面。所以只作为
    // "两边时钟差多少"的信息显示，不叫延迟。
    qint64  clockOffsetMs_ = 0;
    bool    haveClockOffset_ = false;
    // 坐标空间一致性检查：元数据里的图像尺寸和视频帧尺寸**必须一样**，
    // 否则框会画错位。只在第一次不一致时报一次（不然会刷屏）。
    bool    sizeMismatchLogged_ = false;
};

}  // namespace mon
