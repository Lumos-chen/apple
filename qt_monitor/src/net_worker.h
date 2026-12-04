#pragma once

// 元数据通道的客户端：连板端的 `--meta-port`，收检测结果 / 设备状态，
// 发心跳和阈值下发。
//
// 线程模型（对应设计文档第 3 节）：整个对象 **moveToThread** 到一个 QThread，
// `QTcpSocket` 在**那个线程里**创建，所以它的所有信号槽都在那个线程执行，
// UI 线程一根手指都不碰 socket。跨线程只有一个方向：signals 出去，
// 默认 QueuedConnection 到 UI。
//
// 三条约束，每条都对应一个真实的坑：
//
//   ① **socket 必须在工作线程里 new**。如果在这里构造（UI 线程），
//      它归属 UI 线程，之后从工作线程调它的槽会得到
//      "QObject::killTimer: Timers cannot be stopped from another thread"
//      之类的警告，而且行为不确定。所以 socket 的创建推迟到 `start()`
//      槽里 —— 那个槽是在工作线程里执行的。
//
//   ② **心跳必须自己发**。板端 5 秒收不到任何字节就踢掉这个客户端
//      （`client_idle_timeout_ms`）。这不是可选的礼貌，是**必需的**：
//      拔网线时 TCP 不会立刻告诉服务端对端没了，光靠 recv 返回 0
//      要等内核重传超时（几十秒到几分钟）。
//
//   ③ **重连要退避**。板端没起来的时候，紧凑重连会刷屏，也会让板端
//      的 accept 队列一直有半开的连接。1s → 2s → 5s，封顶 5s。

#include <QObject>
#include <QString>
#include <QTcpSocket>
#include <QTimer>

#include "protocol.h"
#include "types.h"

namespace mon {

class NetWorker : public QObject {
    Q_OBJECT

public:
    explicit NetWorker(QObject* parent = nullptr);

public slots:
    // 在工作线程里建 socket 并连过去。重复调用会先断掉旧的。
    void start(const QString& host, quint16 port);
    void stop();

    // 阈值下发（0x03）。板端会回 ACK，里面是**实际生效**的值。
    void sendThreshold(double conf, double iou);
    // 立刻重连（UI 上"重连"按钮用）。
    void reconnectNow();

signals:
    void connected(const QString& peer);
    void disconnected(const QString& why);
    void frameMeta(const mon::FrameMeta& f);
    void deviceStatus(const mon::DeviceStatus& s);
    void thresholdAcked(bool ok, double conf, double iou);
    void log(const QString& line);
    // frames = 收到的检测包数，badBytes = 被丢掉的垃圾字节数
    // （**不是坏包数** —— 重同步逐字节前进，见 protocol.h）。
    // hbAcks 和 acks 是**两回事**：hbAcks 是心跳回应（0x06，板端用来证明
    // "我还活着、我收到你了"），acks 是阈值下发的确认（0x04）。
    // 一开始把两者合成一个数，结果界面显示"心跳发了 6 次、ACK 0 个"，
    // 看起来像板端不理人，其实只是没下发过阈值。
    void counters(quint64 frames, qint64 badBytes, quint64 heartbeats,
                  quint64 hbAcks, quint64 acks);

private slots:
    void onConnected();
    void onDisconnected();
    void onReadyRead();
    void onSocketError(QAbstractSocket::SocketError e);
    void onHeartbeat();
    void onReconnectTimer();

private:
    void ensureSocket();
    void handleMessage(const proto::Parser::Message& m);
    void handleDetections(const QByteArray& payload, qint64 arrivedMs);
    void handleStatus(const QByteArray& payload);
    void handleAck(const QByteArray& payload);
    void scheduleReconnect();
    void emitCounters();

    QTcpSocket* sock_ = nullptr;
    QTimer* heartbeat_ = nullptr;
    QTimer* reconnect_ = nullptr;

    proto::Parser parser_;
    QString host_;
    quint16 port_ = 0;

    bool wantConnected_ = false;
    int backoffIdx_ = 0;

    // 统计（只在工作线程里改，通过 signals 送到 UI）
    quint64 frames_ = 0;
    quint64 heartbeats_ = 0;
    quint64 hbAcks_ = 0;
    quint64 acks_ = 0;
    // 心跳回应的"保鲜期"检查：发了心跳收不到回应，说明对端即使 TCP 还连着
    // 也已经不处理我们了（比如元数据线程卡死）。TCP 自己不会告诉我们这种事，
    // 只有应用层回应能。整条链路里这是唯一的活体检测。
    qint64 lastHbAckMs_ = 0;
    bool hbStaleLogged_ = false;
    quint64 lastSeq_ = 0;
    bool haveSeq_ = false;
    bool loggedGap_ = false;
};

}  // namespace mon
