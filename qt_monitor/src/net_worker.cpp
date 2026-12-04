#include "net_worker.h"

#include <QAbstractSocket>
#include <QJsonArray>
#include <QJsonDocument>
#include <QJsonObject>
#include <QJsonValue>
#include <QLoggingCategory>

namespace mon {
namespace {

// 心跳间隔。板端 `client_idle_timeout_ms` 是 5000，2 秒是很宽的余量。
constexpr int kHeartbeatMs = 2000;

// 多久收不到心跳回应就算"对面不理我了"。2 秒一拍，6 秒 = 连丢三拍。
constexpr qint64 kHbStaleMs = 6000;

// 重连退避。封顶 5 秒：板子重启大概十几秒，5 秒的粒度够用，
// 又不会让 UI 上的"已断开"提示闪得太频繁。
constexpr int kBackoffMs[] = {1000, 2000, 5000};
constexpr int kBackoffCount = int(sizeof(kBackoffMs) / sizeof(kBackoffMs[0]));

double jsonNum(const QJsonObject& o, const char* key, double dflt = 0.0) {
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isDouble() ? v.toDouble() : dflt;
}

quint64 jsonU64(const QJsonObject& o, const char* key) {
    const QJsonValue v = o.value(QLatin1String(key));
    return v.isDouble() ? quint64(v.toDouble()) : 0;
}

}  // namespace

NetWorker::NetWorker(QObject* parent) : QObject(parent) {}

void NetWorker::ensureSocket() {
    if (sock_ != nullptr) return;

    // 在这里（而不是构造函数里）建 —— 见 net_worker.h 的约束 ①。
    sock_ = new QTcpSocket(this);
    connect(sock_, &QTcpSocket::connected,    this, &NetWorker::onConnected);
    connect(sock_, &QTcpSocket::disconnected, this, &NetWorker::onDisconnected);
    connect(sock_, &QTcpSocket::readyRead,    this, &NetWorker::onReadyRead);
    connect(sock_, &QAbstractSocket::errorOccurred, this, &NetWorker::onSocketError);

    heartbeat_ = new QTimer(this);
    heartbeat_->setInterval(kHeartbeatMs);
    connect(heartbeat_, &QTimer::timeout, this, &NetWorker::onHeartbeat);

    reconnect_ = new QTimer(this);
    reconnect_->setSingleShot(true);
    connect(reconnect_, &QTimer::timeout, this, &NetWorker::onReconnectTimer);
}

void NetWorker::start(const QString& host, quint16 port) {
    ensureSocket();
    host_ = host;
    port_ = port;
    wantConnected_ = true;
    backoffIdx_ = 0;

    if (sock_->state() != QAbstractSocket::UnconnectedState) {
        sock_->abort();   // 立即断，不等四次挥手
    }
    parser_.clear();
    haveSeq_ = false;
    loggedGap_ = false;
    emit log(QStringLiteral("连接 %1:%2 …").arg(host).arg(port));
    sock_->connectToHost(host, port);
}

void NetWorker::stop() {
    wantConnected_ = false;
    if (reconnect_) reconnect_->stop();
    if (heartbeat_) heartbeat_->stop();
    if (sock_ != nullptr && sock_->state() != QAbstractSocket::UnconnectedState) {
        // disconnectFromHost 是优雅关闭（会等对端）；这里用 abort 直接断，
        // 免得关窗口的时候卡住等一个已经没了的对端。
        sock_->abort();
    }
}

void NetWorker::reconnectNow() {
    backoffIdx_ = 0;
    if (reconnect_) reconnect_->stop();
    if (sock_ != nullptr && sock_->state() != QAbstractSocket::UnconnectedState) {
        sock_->abort();
    }
    if (wantConnected_ && !host_.isEmpty()) {
        sock_->connectToHost(host_, port_);
    }
}

void NetWorker::onConnected() {
    backoffIdx_ = 0;
    parser_.clear();          // 新连接，旧缓冲里的半包必须丢掉
    haveSeq_ = false;
    loggedGap_ = false;
    // 把"上次收到回应"的时刻重设成现在：否则重连后 lastHbAckMs_ 还是上一次
    // 连接的旧值，第一次心跳就会误报"60 秒没回应"。
    lastHbAckMs_ = nowMonoMs();
    hbStaleLogged_ = false;
    heartbeat_->start();
    emit connected(QStringLiteral("%1:%2").arg(host_).arg(port_));
}

void NetWorker::onDisconnected() {
    heartbeat_->stop();
    const QString why = sock_ != nullptr ? sock_->errorString() : QString();
    emit disconnected(why.isEmpty() ? QStringLiteral("对端关闭") : why);
    scheduleReconnect();
}

void NetWorker::onSocketError(QAbstractSocket::SocketError e) {
    Q_UNUSED(e);
    const QString why = sock_ != nullptr ? sock_->errorString() : QStringLiteral("未知错误");
    // 连接失败时 Qt 不一定发 disconnected（比如 ConnectionRefused 发生在
    // 还没连上的阶段），所以这里也要排一次重连，并且要**去重**：
    // 已经排了就不再排，否则每次 error 都排一个，重连会越来越密。
    emit log(QStringLiteral("socket 错误: %1").arg(why));
    if (!reconnect_->isActive()) {
        scheduleReconnect();
    }
}

void NetWorker::scheduleReconnect() {
    if (!wantConnected_ || reconnect_ == nullptr) return;
    if (reconnect_->isActive()) return;

    const int ms = kBackoffMs[backoffIdx_];
    if (backoffIdx_ < kBackoffCount - 1) ++backoffIdx_;
    reconnect_->start(ms);
}

void NetWorker::onReconnectTimer() {
    if (!wantConnected_) return;
    emit log(QStringLiteral("重连 %1:%2 …").arg(host_).arg(port_));
    sock_->connectToHost(host_, port_);
}

void NetWorker::onHeartbeat() {
    if (sock_ == nullptr || sock_->state() != QAbstractSocket::ConnectedState) return;
    const QByteArray payload = QStringLiteral("{\"t\":%1}").arg(nowMonoMs()).toUtf8();
    sock_->write(proto::encode(proto::MsgType::Heartbeat, payload));
    ++heartbeats_;

    // 唯一一条"对面不理我了"的检测线索。**只在收到过回应之后才判**：
    // 刚连上时第一拍还没回来，拿它当超时会误报一次。
    if (hbAcks_ > 0 && !hbStaleLogged_ && nowMonoMs() - lastHbAckMs_ > kHbStaleMs) {
        hbStaleLogged_ = true;
        emit log(QStringLiteral("⚠ 心跳发了但 %1 秒没回应：TCP 还连着，"
                                "板端已经不处理这个连接了")
                     .arg(kHbStaleMs / 1000));
    }
    emitCounters();
}

void NetWorker::sendThreshold(double conf, double iou) {
    if (sock_ == nullptr || sock_->state() != QAbstractSocket::ConnectedState) {
        emit log(QStringLiteral("没连上，阈值没发出去"));
        return;
    }
    // 只发这两个字段。板端的提取器只认数值，多余字段会被忽略 ——
    // 但**别顺手把整个设置都塞进来**：以后加了别的参数，
    // 老版本板端会静默忽略，新客户端会以为设上了。
    const QByteArray payload =
        QStringLiteral("{\"conf\":%1,\"iou\":%2}")
            .arg(conf, 0, 'f', 4)
            .arg(iou, 0, 'f', 4)
            .toUtf8();
    sock_->write(proto::encode(proto::MsgType::SetThreshold, payload));
    emit log(QStringLiteral("下发阈值 conf=%1 iou=%2").arg(conf).arg(iou));
}

void NetWorker::onReadyRead() {
    const QByteArray data = sock_->readAll();
    if (data.isEmpty()) return;
    parser_.feed(data);

    proto::Parser::Message m;
    while (parser_.next(m)) {
        handleMessage(m);
    }
    emitCounters();
}

void NetWorker::handleMessage(const proto::Parser::Message& m) {
    switch (m.type) {
        case proto::MsgType::Detections:
            handleDetections(m.payload, nowMonoMs());
            break;
        case proto::MsgType::Status:
            handleStatus(m.payload);
            break;
        case proto::MsgType::Ack:
            handleAck(m.payload);
            break;
        case proto::MsgType::HeartbeatAck:
            // 收到就说明链路是活的。内容（回显的 t）不用看 ——
            // 两边时钟没有共同原点，算不出有意义的 RTT。
            ++hbAcks_;
            lastHbAckMs_ = nowMonoMs();
            if (hbStaleLogged_) {
                hbStaleLogged_ = false;
                emit log(QStringLiteral("板端心跳回应恢复"));
            }
            break;
        default:
            // 板端不会发 0x03/0x05 给我们，收到了说明对端不是板端，
            // 或者协议串了。说一声，别静默吞掉。
            emit log(QStringLiteral("收到意外的消息类型 0x%1")
                         .arg(int(m.type), 2, 16, QLatin1Char('0')));
            break;
    }
}

void NetWorker::handleDetections(const QByteArray& payload, qint64 arrivedMs) {
    QJsonParseError err{};
    const QJsonDocument doc = QJsonDocument::fromJson(payload, &err);
    if (err.error != QJsonParseError::NoError || !doc.isObject()) {
        emit log(QStringLiteral("检测包 JSON 解析失败: %1").arg(err.errorString()));
        return;
    }
    const QJsonObject o = doc.object();

    FrameMeta f;
    f.seq = jsonU64(o, "seq");
    f.tsMs = qint64(jsonNum(o, "ts_ms"));
    f.width = int(jsonNum(o, "w"));
    f.height = int(jsonNum(o, "h"));
    f.arrivedMs = arrivedMs;

    // 帧号跳变 = 板端把中间那些帧覆盖掉了（单槽覆盖，客户端跟不上）。
    // **这是设计好的行为，不是错误**，但要记下跳了多少：丢帧率是
    // 这条通道的核心健康指标，藏起来的话"客户端卡"会被误判成"板端没检测"。
    if (haveSeq_ && f.seq > lastSeq_ + 1) {
        f.skipped = f.seq - lastSeq_ - 1;
        if (!loggedGap_ || f.skipped > 3) {
            emit log(QStringLiteral("客户端跟不上，板端覆盖了 %1 帧（seq %2 → %3）")
                         .arg(f.skipped).arg(lastSeq_).arg(f.seq));
            loggedGap_ = true;
        }
    }
    lastSeq_ = f.seq;
    haveSeq_ = true;

    const QJsonArray arr = o.value(QLatin1String("dets")).toArray();
    f.dets.reserve(arr.size());
    for (const QJsonValue& v : arr) {
        const QJsonObject d = v.toObject();
        Detection det;
        det.classId = int(jsonNum(d, "c", -1));
        det.className = d.value(QLatin1String("n")).toString();
        if (det.className.isEmpty()) det.className = defaultClassName(det.classId);
        det.score = jsonNum(d, "s");
        det.x1 = jsonNum(d, "x1");
        det.y1 = jsonNum(d, "y1");
        det.x2 = jsonNum(d, "x2");
        det.y2 = jsonNum(d, "y2");
        f.dets.push_back(det);
    }

    ++frames_;
    emit frameMeta(f);
}

void NetWorker::handleStatus(const QByteArray& payload) {
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject()) return;
    const QJsonObject o = doc.object();

    DeviceStatus s;
    s.valid = true;
    s.clients = int(jsonNum(o, "clients"));
    s.fpsCam = jsonNum(o, "fps_cam");
    s.fpsInf = jsonNum(o, "fps_inf");
    s.fpsStream = jsonNum(o, "fps_stream");
    s.inferMs = jsonNum(o, "infer_ms");
    s.postMs = jsonNum(o, "post_ms");
    s.e2eMs = jsonNum(o, "e2e_ms");
    s.uptimeS = jsonNum(o, "uptime_s");
    s.detsTotal = jsonU64(o, "dets_total");
    s.dropA = jsonU64(o, "drop_a");
    s.dropB = jsonU64(o, "drop_b");
    emit deviceStatus(s);
}

void NetWorker::handleAck(const QByteArray& payload) {
    const QJsonDocument doc = QJsonDocument::fromJson(payload);
    if (!doc.isObject()) return;
    const QJsonObject o = doc.object();
    ++acks_;
    const bool ok = o.value(QLatin1String("ok")).toBool(false);
    // 回显的是**板端实际生效的值**，不是我们发过去的那个 ——
    // 被裁剪、被拒、或者有第二个客户端同时在改的时候这两个不一样。
    // 所以 UI 上要显示回显值，不能显示滑块自己的值。
    const double conf = jsonNum(o, "conf");
    const double iou = jsonNum(o, "iou");
    emit thresholdAcked(ok, conf, iou);
    if (!ok) {
        // 板端拒绝时用的 key 是 **err**（见 meta_server.cpp 的
        // "{\"ok\":false,\"err\":...}"）。这里原来读的是 "why" ——
        // 键名对不上，取出来永远是空串，于是日志变成"阈值被板端拒了: "，
        // 原因被吞掉。这种**静默取空**最难查：有日志、但日志里没有信息。
        // 两边的键名要当成协议的一部分来对待。
        QString why = o.value(QLatin1String("err")).toString();
        if (why.isEmpty()) why = o.value(QLatin1String("why")).toString();
        emit log(QStringLiteral("阈值被板端拒了: %1")
                     .arg(why.isEmpty() ? QStringLiteral("（板端没给原因）") : why));
    }
    emitCounters();
}

void NetWorker::emitCounters() {
    emit counters(frames_, parser_.badBytes(), heartbeats_, hbAcks_, acks_);
}

}  // namespace mon
