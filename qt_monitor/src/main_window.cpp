#include "main_window.h"

#include <QApplication>
#include <QCheckBox>
#include <QDateTime>
#include <QDockWidget>
#include <QFormLayout>
#include <QGroupBox>
#include <QHBoxLayout>
#include <QHeaderView>
#include <QLabel>
#include <QLineEdit>
#include <QPlainTextEdit>
#include <QPushButton>
#include <QSpinBox>
#include <QSplitter>
#include <QStatusBar>
#include <QStringList>
#include <QTableWidget>
#include <QTimer>
#include <QToolBar>
#include <QToolButton>
#include <QVBoxLayout>

namespace mon {
namespace {

// 表格/告警的刷新节流。~7 Hz 足够人看，又不会让 UI 线程成为瓶颈。
constexpr int kPanelRefreshMs = 140;
constexpr int kLogMaxLines = 500;
// 对齐误差每这么多帧采一个。中位数要排序，没必要每帧都算。
constexpr int kAlignSampleEvery = 8;

// 对齐样本超过这个值就在日志里点名。板端元数据 ~100 ms 一条，配对正常时
// 误差不可能超过半个间隔（~50 ms），所以 150 ms 已经是"明显不正常"。
//
// **为什么必须单独报出来**：这个数平时只以中位数出现在信息条上，
// 而中位数会把偶发的极端值整个吃掉。踩过 —— 一次 9 秒的运行报"对齐 520 ms"、
// 一次 18 秒的报"11 ms"，只看中位数很容易得出"跑久一点就收敛了、是启动暂态、
// 不用管"这个**错误**结论。真相是那 9 秒里元数据通道断过一次。所以异常样本
// 要单独落一条日志，让人能顺着它去查（而不是盯着一个被平均掉的中位数猜）。
constexpr qint64 kAlignWarnMs = 150;
constexpr int kAlignWarnMax = 3;   // 只报前几条，别刷屏

// 阈值滑块的去抖。拖动时 valueChanged 会连发几十次，每次发一包的话
// 板端每包都要重新读一次配置；而我们只想让它在用户停下来之后生效一次。
// 250 ms 比人松手的间隔短得多，所以感觉上就是"松手即生效"。
constexpr int kThresholdDebounceMs = 250;

// 阈值下发前后的保护带（见 main_window.h 的"分数窗口"）。
// 为什么是 600 ms：下发到板端生效只差几毫秒，但**已经在路上**的元数据
// （板端单槽覆盖 + TCP + 客户端解析）还是旧阈值的结果，视频那条路更慢。
// 实测对齐误差中位数在 2~14 ms，600 ms 是它的几十倍，够隔离；
// 而自检里两次阈值事件至少隔几秒，不会把真正"新阈值之后"的样本也切掉。
constexpr qint64 kThrGuardMs = 600;

QString fmtBox(const Detection& d) {
    return QStringLiteral("%1,%2 %3×%4")
        .arg(int(d.x1)).arg(int(d.y1))
        .arg(int(d.width())).arg(int(d.height()));
}

}  // namespace

MainWindow::MainWindow(QWidget* parent) : QMainWindow(parent) {
    buildUi();

    // ---- 网络线程 ----
    netThread_ = new QThread(this);
    netThread_->setObjectName(QStringLiteral("net"));
    net_ = new NetWorker;                 // 无 parent：moveToThread 要求
    net_->moveToThread(netThread_);
    connect(netThread_, &QThread::finished, net_, &QObject::deleteLater);

    // 跨线程一律 QueuedConnection（设计文档第 3 节）。Qt::AutoConnection
    // 在这里其实也会选 Queued（不同线程），但**写出来**，免得以后有人把
    // worker 挪进 UI 线程测试时，连接悄悄变成 Direct 而没人发现。
    connect(this, &MainWindow::requestStart,     net_, &NetWorker::start,          Qt::QueuedConnection);
    connect(this, &MainWindow::requestStop,      net_, &NetWorker::stop,           Qt::QueuedConnection);
    connect(this, &MainWindow::requestThreshold, net_, &NetWorker::sendThreshold,  Qt::QueuedConnection);
    connect(this, &MainWindow::requestReconnect, net_, &NetWorker::reconnectNow,   Qt::QueuedConnection);

    connect(net_, &NetWorker::connected,      this, &MainWindow::onConnected);
    connect(net_, &NetWorker::disconnected,   this, &MainWindow::onDisconnected);
    connect(net_, &NetWorker::frameMeta,      this, &MainWindow::onFrameMeta);
    connect(net_, &NetWorker::deviceStatus,   this, &MainWindow::onDeviceStatus);
    connect(net_, &NetWorker::thresholdAcked, this, &MainWindow::onThresholdAcked);
    connect(net_, &NetWorker::counters,       this, &MainWindow::onCounters);
    connect(net_, &NetWorker::log,            this, &MainWindow::onLog);
    netThread_->start();

    panelTimer_ = new QTimer(this);
    panelTimer_->setInterval(kPanelRefreshMs);
    connect(panelTimer_, &QTimer::timeout, this, &MainWindow::refreshPanels);
    panelTimer_->start();

    // ---- 视频线程 ----
    // 对象住在 UI 线程，解码循环在它内部的 std::thread 里。
    // 这里的 connect 全部是跨线程 -> 队列投递；frameReady 那条
    // **故意不带数据**（见 video_worker.h）：带了的话每一帧都会进
    // Qt 的事件队列，单槽邮箱就白设了。
    video_ = new VideoWorker(this);
    connect(video_, &VideoWorker::frameReady,   this, &MainWindow::onVideoFrameReady);
    connect(video_, &VideoWorker::up,           this, &MainWindow::onVideoUp);
    connect(video_, &VideoWorker::down,         this, &MainWindow::onVideoDown);
    connect(video_, &VideoWorker::statsChanged, this, &MainWindow::onVideoStats);
    connect(video_, &VideoWorker::log,          this, &MainWindow::onLog);

    since_.start();
}

MainWindow::~MainWindow() {
    // 视频先停：它的 stop() 会 join 解码线程，把阻塞的 av_read_frame 打断。
    // **必须在窗口析构完成之前做完**，否则解码线程可能在控件已经析构之后
    // 还往队列里投 frameReady。
    if (video_ != nullptr) video_->stop();

    // 先让 worker 停下来（它是在自己的线程里跑的），再退线程。
    emit requestStop();
    netThread_->quit();
    if (!netThread_->wait(3000)) {
        // 退不干净就强杀 —— 但要说出来。静默 terminate 会让"关窗口偶发
        // 卡一下"变成一个没人查得下去的悬案。
        netThread_->terminate();
        netThread_->wait(1000);
    }
}

void MainWindow::buildUi() {
    setWindowTitle(QStringLiteral("苹果损伤检测 · 监控端"));
    resize(1180, 720);

    buildToolbar();

    auto* central = new QWidget(this);
    auto* hbox = new QHBoxLayout(central);
    hbox->setContentsMargins(6, 6, 6, 6);

    auto* split = new QSplitter(Qt::Horizontal, central);

    view_ = new VideoView(split);
    view_->setHint(QStringLiteral(
        "视频通道还没接（M3 接 libavcodec）\n\n"
        "现在验的是 TCP 元数据这一半：\n"
        "右边的目标列表和告警应该跟着板端数据动。"));
    split->addWidget(view_);

    // ---- 右侧面板 ----
    auto* side = new QWidget(split);
    auto* sv = new QVBoxLayout(side);
    sv->setContentsMargins(0, 0, 0, 0);

    // 告警
    auto* alarmBox = new QGroupBox(QStringLiteral("告警"), side);
    auto* av = new QVBoxLayout(alarmBox);
    alarmLabel_ = new QLabel(QStringLiteral("—"), alarmBox);
    QFont af = alarmLabel_->font();
    af.setPointSizeF(af.pointSizeF() + 6.0);
    af.setBold(true);
    alarmLabel_->setFont(af);
    alarmLabel_->setAlignment(Qt::AlignCenter);
    av->addWidget(alarmLabel_);

    auto* grid = new QGroupBox(QStringLiteral("累计（本次连接）"), alarmBox);
    auto* gl = new QFormLayout(grid);
    for (int i = 0; i < kClassCount; ++i) {
        classLabels_[i] = new QLabel(QStringLiteral("0"), grid);
        classLabels_[i]->setStyleSheet(
            QStringLiteral("color: %1; font-weight: bold;").arg(classColor(i).name()));
        gl->addRow(defaultClassName(i), classLabels_[i]);
    }
    av->addWidget(grid);
    sv->addWidget(alarmBox);

    // ---- 阈值下发 ----
    // 放在告警下面、目标列表上面：拖滑块的效果要能**当场**从上面两个
    // 面板看出来（检测数变少 / 告警变色），所以它们得在同一个视野里。
    auto* thrBox = new QGroupBox(QStringLiteral("检测阈值（下发到板端）"), side);
    auto* tv = new QVBoxLayout(thrBox);

    const QString sliderTip = QStringLiteral(
        "拖动后自动下发（松手即发）。\n\n"
        "⚠️ 滑块是**本客户端请求的值**；下面那行才是**板端实际生效的值** ——\n"
        "两者可能不一样（板端拒绝、裁剪，或者有第二个客户端同时在改）。");
    auto addSlider = [&](const QString& name, QSlider** sl, QLabel** val,
                         int init) -> QHBoxLayout* {
        auto* row = new QHBoxLayout();
        auto* lab = new QLabel(name, thrBox);
        lab->setFixedWidth(42);
        *sl = new QSlider(Qt::Horizontal, thrBox);
        // 0.05 ~ 0.95，留出两头免得一点检测都没有。
        // ⚠️ **上限 0.95 是这条链的硬边界**：`--thr-at` 也走这里，
        //    所以自检想要更高的阈值会被**静默夹到 0.95**。
        //    改这个量程的话，`run_selftest_cam_thr.sh` 里的 MAX_CONF 要一起改，
        //    否则那个脚本会拿着一个到不了的目标值去判"阈值没生效"。
        (*sl)->setRange(5, 95);
        (*sl)->setValue(init);
        (*sl)->setToolTip(sliderTip);
        *val = new QLabel(thrBox);
        (*val)->setFixedWidth(38);
        (*val)->setAlignment(Qt::AlignRight | Qt::AlignVCenter);
        row->addWidget(lab);
        row->addWidget(*sl, 1);
        row->addWidget(*val);
        return row;
    };
    tv->addLayout(addSlider(QStringLiteral("conf"), &confSlider_, &confVal_,
                            int(reqConf_ * 100)));
    tv->addLayout(addSlider(QStringLiteral("iou"), &iouSlider_, &iouVal_,
                            int(reqIou_ * 100)));

    // 去抖：拖动过程中 valueChanged 会连发几十次，只在停下来之后发一包。
    thrDebounce_ = new QTimer(this);
    thrDebounce_->setSingleShot(true);
    thrDebounce_->setInterval(kThresholdDebounceMs);
    connect(thrDebounce_, &QTimer::timeout, this, &MainWindow::sendThresholdNow);

    auto updateValLabels = [this] {
        confVal_->setText(QStringLiteral("%1").arg(confSlider_->value() / 100.0, 0, 'f', 2));
        iouVal_->setText(QStringLiteral("%1").arg(iouSlider_->value() / 100.0, 0, 'f', 2));
    };
    updateValLabels();

    for (QSlider* sl : {confSlider_, iouSlider_}) {
        connect(sl, &QSlider::valueChanged, this, [this, updateValLabels] {
            updateValLabels();
            thrDebounce_->start();      // 重新计时：拖的时候一直不发
        });
        // 松手就立刻发，不等去抖那 250 ms —— 拖完立刻想看效果。
        connect(sl, &QSlider::sliderReleased, this, &MainWindow::sendThresholdNow);
    }

    thrAckLabel_ = new QLabel(thrBox);
    thrAckLabel_->setWordWrap(true);
    tv->addWidget(thrAckLabel_);

    auto* thrRow = new QHBoxLayout();
    auto* sendBtn = new QToolButton(thrBox);
    sendBtn->setText(QStringLiteral("立即下发"));
    connect(sendBtn, &QToolButton::clicked, this, &MainWindow::sendThresholdNow);
    thrRow->addWidget(sendBtn);
    auto* thrHint = new QLabel(QStringLiteral("松手即自动下发"), thrBox);
    thrHint->setStyleSheet(QStringLiteral("color: #888;"));
    thrRow->addWidget(thrHint);
    thrRow->addStretch(1);
    tv->addLayout(thrRow);

    sv->addWidget(thrBox);
    refreshThresholdLabel();

    // 目标列表
    auto* listBox = new QGroupBox(QStringLiteral("目标列表（当前帧）"), side);
    auto* lv = new QVBoxLayout(listBox);
    table_ = new QTableWidget(0, 5, listBox);
    table_->setHorizontalHeaderLabels(
        {QStringLiteral("类别"), QStringLiteral("分数"),
         QStringLiteral("框 (x,y 宽×高)"), QStringLiteral("面积%"),
         QStringLiteral("帧号")});
    table_->horizontalHeader()->setSectionResizeMode(QHeaderView::ResizeToContents);
    table_->horizontalHeader()->setStretchLastSection(true);
    table_->verticalHeader()->setVisible(false);
    table_->setEditTriggers(QAbstractItemView::NoEditTriggers);
    table_->setSelectionBehavior(QAbstractItemView::SelectRows);
    // 26 fps 下选中行会被每帧刷掉，用户根本选不中 —— 先关掉排序和
    // 选中跟随，留出稳定的交互。
    table_->setSortingEnabled(false);
    lv->addWidget(table_);
    sv->addWidget(listBox, 1);

    split->addWidget(side);
    split->setStretchFactor(0, 3);
    split->setStretchFactor(1, 2);
    hbox->addWidget(split);
    setCentralWidget(central);

    // ---- 日志 dock ----
    auto* dock = new QDockWidget(QStringLiteral("日志"), this);
    logBox_ = new QPlainTextEdit(dock);
    logBox_->setReadOnly(true);
    logBox_->setMaximumBlockCount(kLogMaxLines);   // 不设的话跑一晚上会吃光内存
    logBox_->setStyleSheet(QStringLiteral("font-family: monospace;"));
    dock->setWidget(logBox_);
    addDockWidget(Qt::BottomDockWidgetArea, dock);
    dock->setMaximumHeight(180);

    // ---- 状态栏 ----
    connLabel_ = new QLabel(QStringLiteral("未连接"), this);
    boardLabel_ = new QLabel(QStringLiteral("板端 —"), this);
    statLabel_ = new QLabel(QStringLiteral("—"), this);
    statusBar()->addWidget(connLabel_);
    statusBar()->addPermanentWidget(boardLabel_);
    statusBar()->addPermanentWidget(statLabel_);
}

void MainWindow::buildToolbar() {
    auto* tb = addToolBar(QStringLiteral("连接"));
    tb->setMovable(false);

    tb->addWidget(new QLabel(QStringLiteral(" 板端 ")));
    hostEdit_ = new QLineEdit(QStringLiteral("172.20.10.2"), tb);
    hostEdit_->setMaximumWidth(140);
    tb->addWidget(hostEdit_);
    tb->addWidget(new QLabel(QStringLiteral(":")));
    portSpin_ = new QSpinBox(tb);
    portSpin_->setRange(1, 65535);
    portSpin_->setValue(9000);
    portSpin_->setMaximumWidth(80);
    tb->addWidget(portSpin_);

    connectBtn_ = new QToolButton(tb);
    connectBtn_->setText(QStringLiteral("连接"));
    connect(connectBtn_, &QToolButton::clicked, this, [this] {
        if (connected_) {
            emit requestStop();
        } else {
            emit requestStart(hostEdit_->text().trimmed(), quint16(portSpin_->value()));
        }
    });
    tb->addWidget(connectBtn_);

    auto* reBtn = new QToolButton(tb);
    reBtn->setText(QStringLiteral("立即重连"));
    connect(reBtn, &QToolButton::clicked, this, [this] { emit requestReconnect(); });
    tb->addWidget(reBtn);

    tb->addSeparator();
    tb->addWidget(new QLabel(QStringLiteral(" 视频 ")));
    urlEdit_ = new QLineEdit(QStringLiteral("rtsp://172.20.10.2:8554/live"), tb);
    urlEdit_->setMinimumWidth(230);
    tb->addWidget(urlEdit_);

    videoBtn_ = new QToolButton(tb);
    videoBtn_->setText(QStringLiteral("看视频"));
    videoBtn_->setToolTip(QStringLiteral(
        "和上面那条 TCP 元数据通道**各走各的**：视频断了目标列表继续刷，\n"
        "元数据断了画面继续播。"));
    connect(videoBtn_, &QToolButton::clicked, this, [this] {
        if (videoOn_) {
            stopVideo();
        } else {
            startVideo(urlEdit_->text().trimmed());
        }
    });
    tb->addWidget(videoBtn_);

    tb->addSeparator();
    auto* demoBtn = new QToolButton(tb);
    demoBtn->setText(QStringLiteral("灌一帧假数据"));
    demoBtn->setToolTip(QStringLiteral(
        "不连板端也能看 UI 反应：造一条带 1 个 rotten + 1 个 healthy 的假帧。\n"
        "板端没起来、或者只想调界面的时候用。"));
    connect(demoBtn, &QToolButton::clicked, this, [this] {
        FrameMeta f;
        f.seq = hasLatest_ ? latest_.seq + 1 : 1;
        f.tsMs = nowMonoMs();
        f.arrivedMs = nowMonoMs();
        // 和视频帧同尺寸，这样"灌一帧假数据"也能验坐标空间对不对得上。
        f.width = 640;
        f.height = 360;

        Detection a;
        a.classId = kRotten;
        a.className = defaultClassName(kRotten);
        a.score = 0.91;
        a.x1 = 120; a.y1 = 80; a.x2 = 300; a.y2 = 260;
        f.dets.push_back(a);

        Detection b;
        b.classId = kHealthy;
        b.className = defaultClassName(kHealthy);
        b.score = 0.77;
        b.x1 = 380; b.y1 = 120; b.x2 = 520; b.y2 = 250;
        f.dets.push_back(b);

        onFrameMeta(f);
        appendLog(QStringLiteral("(演示) 灌了一帧假数据 seq=%1").arg(f.seq));
    });
    tb->addWidget(demoBtn);

    tb->addSeparator();
    auto* clearBtn = new QToolButton(tb);
    clearBtn->setText(QStringLiteral("清空累计"));
    connect(clearBtn, &QToolButton::clicked, this, [this] {
        cumFrames_ = 0;
        cumByClass_.clear();
        skippedTotal_ = 0;
        videoShown_ = 0;
        pairedFrames_ = 0;
        alignErrMs_.clear();
        appendLog(QStringLiteral("累计已清零"));
        refreshPanels();
    });
    tb->addWidget(clearBtn);
}

// ---------------------------------------------------------------------------
//  来自网络线程
// ---------------------------------------------------------------------------

void MainWindow::onConnected(const QString& peer) {
    connected_ = true;
    connectBtn_->setText(QStringLiteral("断开"));
    connLabel_->setText(QStringLiteral("● 已连接 %1").arg(peer));
    connLabel_->setStyleSheet(QStringLiteral("color: #2ec44f;"));
    since_.restart();
    appendLog(QStringLiteral("已连接 %1").arg(peer));
}

void MainWindow::onDisconnected(const QString& why) {
    connected_ = false;
    connectBtn_->setText(QStringLiteral("连接"));
    connLabel_->setText(QStringLiteral("● 已断开"));
    connLabel_->setStyleSheet(QStringLiteral("color: #e53935;"));
    appendLog(QStringLiteral("已断开: %1").arg(why));
}

void MainWindow::onFrameMeta(const FrameMeta& f) {
    feedMeta(f);
}

void MainWindow::connectTo(const QString& host, quint16 port) {
    hostEdit_->setText(host);
    portSpin_->setValue(port);
    emit requestStart(host, port);
}

// ---------------------------------------------------------------------------
//  视频通道
// ---------------------------------------------------------------------------

void MainWindow::startVideo(const QString& url) {
    if (url.isEmpty()) return;
    urlEdit_->setText(url);
    videoOn_ = true;
    videoBtn_->setText(QStringLiteral("关视频"));
    video_->start(url);
}

void MainWindow::stopVideo() {
    videoOn_ = false;
    videoBtn_->setText(QStringLiteral("看视频"));
    if (video_ != nullptr) video_->stop();
    view_->clearFrame(QStringLiteral("视频已关"));
}

void MainWindow::onVideoUp(const QString& info) {
    appendLog(QStringLiteral("视频通道就绪: %1").arg(info));
}

void MainWindow::onVideoDown(const QString& why) {
    // 画面不清掉：留着最后一帧比换成一片黑更有用（能看出断在哪一刻）。
    appendLog(QStringLiteral("视频断了: %1").arg(why));
}

void MainWindow::onVideoStats() {
    if (video_ == nullptr) return;
    const VideoWorker::Stats s = video_->stats();
    videoDecoded_ = s.decoded;
    updateStatusBar();
}

void MainWindow::onVideoFrameReady() {
    if (video_ == nullptr) return;
    QImage img;
    qint64 arrivedMs = 0;
    // **一次只取一帧**。取的时候槽就被清空了，解码线程马上可以放新的进来 ——
    // 期间 UI 在画，画面掉帧就掉帧，不会积压。
    if (!video_->takeLatest(img, arrivedMs)) return;

    // ---- 近似对齐 ----
    // 在元数据环形缓冲里找"到达时刻最接近这一帧"的那条。见 MetaStore 的
    // 注释：两边时钟没有共同原点，只能按到达时刻比，所以这是**近似**对齐。
    const FrameMeta* m = store_.nearestByArrival(arrivedMs);

    // 坐标空间一致性：板端给的 w/h 是**图像坐标系**，框就在这个坐标系里。
    // 视频帧尺寸和它一样，框才能直接画上去、不用任何缩放。
    // 不一样就说明"降分辨率保帧率"那条前提没成立（比如板端换了 --cam-size
    // 而这里还在拉旧流），**必须报出来** —— 否则表现是"框画偏了"，
    // 而人会去怀疑检测模型。
    if (m != nullptr && !sizeMismatchLogged_ &&
        (m->width != img.width() || m->height != img.height())) {
        sizeMismatchLogged_ = true;
        appendLog(QStringLiteral(
            "⚠ 坐标空间不一致：元数据说 %1×%2，视频帧是 %3×%4。"
            "框会画偏。检查板端的 --cam-size 和拉的这个流是不是同一个。")
                      .arg(m->width).arg(m->height)
                      .arg(img.width()).arg(img.height()));
    }

    // 对齐误差：两个时间戳**都是 PC 时钟**，所以这个差是有物理意义的 ——
    // 它就是"近似对齐最多能偏多少"。不能每帧都算（中位数要排序），
    // 隔一段取一个就足够反映当前状态。
    if (m != nullptr) {
        if (--alignCountdown_ <= 0) {
            alignCountdown_ = kAlignSampleEvery;
            const qint64 err = qAbs(arrivedMs - m->arrivedMs);
            alignErrMs_.push(err);
            if (err > kAlignWarnMs && alignOutliersLogged_ < kAlignWarnMax) {
                ++alignOutliersLogged_;
                // 说清楚"这个数是怎么来的"：视频帧的到达时刻，和缓冲里
                // **离它最近**的那条元数据的到达时刻，差了这么远。
                // 元数据是连续的（间隔 ~100 ms）却配到远的，只可能是
                // 那段时间元数据压根没来 —— 顺着这条去查重连日志。
                appendLog(QStringLiteral(
                              "⚠ 对齐样本偏大：%1 ms（视频帧到达时配到的是 seq=%2 "
                              "那条元数据。元数据间隔 ~100 ms，正常应 ≤50 ms；"
                              "偏大说明这段时间元数据是断的）")
                              .arg(err).arg(m->seq));
            }
        }
        clockOffsetMs_ = store_.medianOffsetMs();
        haveClockOffset_ = true;
        ++pairedFrames_;
    }

    // 画之前把对齐误差塞给控件（它自己不做这个估算，见 video_view.h）。
    view_->setFrame(img, m, alignErrMs_.empty() ? -1 : alignErrMs_.median());

    ++videoShown_;
}

QString MainWindow::summary() const {
    QStringList lines;
    lines << QStringLiteral("自检汇总（%1:%2）")
                 .arg(hostEdit_->text()).arg(portSpin_->value());
    lines << QStringLiteral("  连接状态   : %1")
                 .arg(connected_ ? QStringLiteral("已连接") : QStringLiteral("未连接"));
    lines << QStringLiteral("  收到检测包 : %1（解析成功的）").arg(rxFrames_);
    lines << QStringLiteral("  UI 记到帧数: %1").arg(cumFrames_);
    lines << QStringLiteral("  丢掉垃圾字节: %1（不是坏包个数，见 protocol.h）").arg(badBytes_);
    lines << QStringLiteral("  心跳       : 发出 %1，收到回应 %2（回应为 0 说明板端不理我们）")
                 .arg(heartbeats_).arg(hbAcks_);
    lines << QStringLiteral("  阈值 ACK   : %1（没下发过阈值就是 0，正常）").arg(acks_);
    if (thrSent_ > 0 || haveAck_) {
        lines << QStringLiteral("  阈值下发   : 发出 %1 次，请求 conf=%2 iou=%3")
                     .arg(thrSent_).arg(reqConf_, 0, 'f', 2).arg(reqIou_, 0, 'f', 2);
        lines << QStringLiteral("  板端生效   : %1")
                     .arg(!haveAck_ ? QStringLiteral("还没收到回显")
                          : !ackOk_ ? QStringLiteral("**被板端拒绝**")
                                    : QStringLiteral("conf=%1 iou=%2")
                                          .arg(ackConf_, 0, 'f', 3)
                                          .arg(ackIou_, 0, 'f', 3));
    }
    // 阈值前/后的分数分布。格式特意做成**一行一个数**，方便脚本
    // `grep -oE '最低分 [0-9.]+'` 直接取（相机那条自检就是这么读的）。
    if (thrSent_ > 0) {
        const auto fmt = [](quint64 frames, quint64 boxes, double mn) {
            if (frames == 0) return QStringLiteral("（这段时间没收到元数据）");
            if (boxes == 0) return QStringLiteral("%1 帧，**一个框都没有**").arg(frames);
            return QStringLiteral("%1 帧 / %2 个框，最低分 %3")
                .arg(frames).arg(boxes).arg(mn, 0, 'f', 3);
        };
        lines << QStringLiteral("  阈值前     : %1")
                     .arg(fmt(scoreBeforeFrames_, scoreBeforeBoxes_, scoreBeforeMin_));
        lines << QStringLiteral("  阈值后     : %1")
                     .arg(fmt(scoreAfterFrames_, scoreAfterBoxes_, scoreAfterMin_));
    }
    lines << QStringLiteral("  帧号被覆盖 : %1（板端单槽覆盖，设计行为）").arg(skippedTotal_);

    if (hasLatest_) {
        const FrameMeta& f = latest_;
        lines << QStringLiteral("  最近一帧   : seq=%1  %2×%3  %4 个框，其中缺陷 %5 个")
                     .arg(f.seq).arg(f.width).arg(f.height)
                     .arg(f.dets.size()).arg(f.defectCount());
        for (const Detection& d : f.dets) {
            lines << QStringLiteral("      · %1  %2  框(%3,%4)-(%5,%6)")
                         .arg(d.className).arg(d.score, 0, 'f', 3)
                         .arg(int(d.x1)).arg(int(d.y1)).arg(int(d.x2)).arg(int(d.y2));
        }
    } else {
        lines << QStringLiteral("  最近一帧   : （一包都没收到）");
    }

    lines << QStringLiteral("  累计各类别 :");
    for (int i = 0; i < kClassCount; ++i) {
        lines << QStringLiteral("      · %1 = %2")
                     .arg(defaultClassName(i)).arg(cumByClass_.value(i));
    }
    if (status_.valid) {
        lines << QStringLiteral("  板端状态   : 采集 %1 / 推理 %2 fps，推理 %3 ms，端到端 %4 ms")
                     .arg(status_.fpsCam, 0, 'f', 1).arg(status_.fpsInf, 0, 'f', 1)
                     .arg(status_.inferMs, 0, 'f', 1).arg(status_.e2eMs, 0, 'f', 0);
    }

    // ---- 视频通道（M3）----
    if (video_ != nullptr) {
        const VideoWorker::Stats vs = video_->stats();
        lines << QStringLiteral("  视频       : %1  %2")
                     .arg(vs.up ? QStringLiteral("已连上") : QStringLiteral("没连上"),
                          vs.info.isEmpty() ? QStringLiteral("—") : vs.info);
        lines << QStringLiteral("  解出帧数   : %1，画到界面上 %2，被新帧覆盖 %3")
                     .arg(vs.decoded).arg(videoShown_).arg(vs.overwritten);
        // **M3 的核心指标**：有多少帧真的配上了元数据。
        // 光"有画面"不算过 —— 画面和框各走各的通道，配不上就是框乱跳。
        lines << QStringLiteral("  配上元数据 : %1 帧（占画出来的 %2%）")
                     .arg(pairedFrames_)
                     .arg(videoShown_ > 0 ? int(pairedFrames_ * 100 / videoShown_) : 0);
        lines << QStringLiteral("  解码帧率   : %1 fps，单帧解码 %2 ms，重连 %3 次")
                     .arg(vs.fps, 0, 'f', 1).arg(vs.decodeMs, 0, 'f', 1).arg(vs.reconnects);
        // ⚠️ 这里**不能**报"端到端延迟"。板端的 ts_ms 和 PC 的单调时钟没有
        // 共同原点（板子没有 RTC 电池也不联网对时），两者相减得到的常数项
        // 是一百多秒量级的，真实延迟那几十毫秒完全被淹没 —— 报出来就是假的。
        // 有物理意义的是**对齐误差**：视频帧和元数据各自的到达时刻都是 PC
        // 时钟，两者之差直接说明"近似对齐最多能偏多少"。
        // 元数据每 100 ms 一条，所以**配对健康时误差不可能超过 50 ms**
        // （最近的一条就在半个间隔之内）。中位数明显大于 50 只有两种可能：
        // 元数据中间断了一段，或者两条通道的固有延迟差就是这么大。
        // 把 min/max 一起报出来就是为了当场分清这两种 —— 见 MedianWindow::max()。
        lines << QStringLiteral("  对齐误差   : %1（视频帧和它的元数据到达时刻之差，"
                                "中位数；这个是**有物理意义**的）")
                     .arg(alignErrMs_.empty()
                              ? QStringLiteral("还没采样")
                              : QStringLiteral("约 %1 ms").arg(alignErrMs_.median()));
        if (!alignErrMs_.empty()) {
            lines << QStringLiteral("      （%1 个样本，最小 %2 / 最大 %3 ms。"
                                    "元数据 100 ms 一条，健康时最大也不该超过 ~50 ms）")
                         .arg(alignErrMs_.count())
                         .arg(alignErrMs_.min())
                         .arg(alignErrMs_.max());
        }
        lines << QStringLiteral("  时钟差     : %1（**不是延迟**，见 main_window.h）")
                     .arg(haveClockOffset_
                              ? QStringLiteral("%1 ms").arg(clockOffsetMs_)
                              : QStringLiteral("—"));
    }
    return lines.join(QLatin1Char('\n'));
}

void MainWindow::feedMeta(const FrameMeta& f) {
    store_.push(f);
    latest_ = f;
    hasLatest_ = true;

    cumFrames_ = cumFrames_ + 1;
    skippedTotal_ += f.skipped;
    for (const Detection& d : f.dets) {
        cumByClass_[d.classId] = cumByClass_.value(d.classId) + 1;
    }

    // 阈值前/后的分数窗口（给相机那条路的判据用，见头文件）。
    //
    // ⚠️ **"前"段的条件是 `thrFirstSentMs_ < 0`（还没下发过），不是
    //    `f.arrivedMs < thrFirstSentMs_`。** 两种写法看着等价，其实差远了：
    //    分桶发生在**帧到达的那一刻**，而下发之前 `thrFirstSentMs_` 一直是 -1 ——
    //    拿它当比较对象的话，前几秒到达的框在到达时就被判成"不满足 >= 0 的下发时刻"、
    //    直接漏掉，等下发了再回头看已经来不及了。
    //    实测踩过：16 秒的会话、"阈值前"收到整整 4 秒的包，窗口却是空的（0 个框）。
    //    改成"还没下发过 = 都算前"，落进桶里的才是真的。
    if (thrFirstSentMs_ < 0) {
        ++scoreBeforeFrames_;
        for (const Detection& d : f.dets) {
            ++scoreBeforeBoxes_;
            if (d.score < scoreBeforeMin_) scoreBeforeMin_ = d.score;
        }
    } else if (f.arrivedMs >= thrFirstSentMs_ + kThrGuardMs) {
        // 保护带（下发后 kThrGuardMs 之内）里的帧**两边都不算** ——
        // 它们是在路上就已经是旧阈值结果的那一段，算进哪边都是错的。
        ++scoreAfterFrames_;
        for (const Detection& d : f.dets) {
            ++scoreAfterBoxes_;
            if (d.score < scoreAfterMin_) scoreAfterMin_ = d.score;
        }
    }

    // 面板按节流刷；这里只标脏。视频区等到 M3 接上以后按帧刷。
    panelsDirty_ = true;
    if (store_.size() == 1) {
        appendLog(QStringLiteral("收到第一包检测结果：seq=%1，%2 个框，图像 %3×%4")
                      .arg(f.seq).arg(f.dets.size()).arg(f.width).arg(f.height));
    }
}

void MainWindow::onDeviceStatus(const DeviceStatus& s) {
    status_ = s;
    boardLabel_->setText(
        QStringLiteral("板端 采集 %1 / 推理 %2 fps · 推理 %3 ms · 端到端 %4 ms · 已跑 %5 s")
            .arg(s.fpsCam, 0, 'f', 1).arg(s.fpsInf, 0, 'f', 1)
            .arg(s.inferMs, 0, 'f', 1).arg(s.e2eMs, 0, 'f', 0)
            .arg(s.uptimeS, 0, 'f', 0));
}

void MainWindow::onThresholdAcked(bool ok, double conf, double iou) {
    // 存的是**板端回显的值**（board 那边回显的是它重新读出来的配置，
    // 不是我们发过去的那个）。界面上要显示的、以及汇总里要报的，都是这个。
    ackOk_ = ok;
    haveAck_ = true;
    ackConf_ = conf;
    ackIou_ = iou;
    appendLog(QStringLiteral("板端确认阈值: %1 conf=%2 iou=%3")
                  .arg(ok ? QStringLiteral("生效") : QStringLiteral("拒绝"))
                  .arg(conf, 0, 'f', 3).arg(iou, 0, 'f', 3));
    refreshThresholdLabel();
}

void MainWindow::applyThreshold(double conf, double iou) {
    if (confSlider_ == nullptr) return;
    // 先改滑块（会触发 valueChanged 起一次去抖），再显式发一次 ——
    // 等价于"拖到位置上、松手"，只是把鼠标换成代码。
    confSlider_->setValue(int(qRound(conf * 100.0)));
    iouSlider_->setValue(int(qRound(iou * 100.0)));
    sendThresholdNow();
}

void MainWindow::sendThresholdNow() {
    if (thrDebounce_ != nullptr) thrDebounce_->stop();   // 松手那条路会走到这，别重复发
    if (confSlider_ == nullptr) return;

    reqConf_ = confSlider_->value() / 100.0;
    reqIou_ = iouSlider_->value() / 100.0;
    ++thrSent_;
    // 只记**第一次**：分数窗口要的是"阈值前 vs 阈值后"两段，
    // 下发多次的话以第一次为界，后面的下发落在"后"这一段里。
    if (thrFirstSentMs_ < 0) thrFirstSentMs_ = nowMonoMs();
    emit requestThreshold(reqConf_, reqIou_);
    refreshThresholdLabel();
}

void MainWindow::refreshThresholdLabel() {
    if (thrAckLabel_ == nullptr) return;

    QString text;
    QString color;
    if (!haveAck_) {
        // 没下发过就**不知道**板端现在是什么阈值，别拿滑块的初值冒充。
        // 板端的 Status 包（0x02）里没有 conf/iou，所以没有别的办法问出来 ——
        // 想让它可观测的话，给 Status 加两个字段是最干净的做法。
        text = QStringLiteral("板端生效：未知（这个客户端还没下发过）");
        color = QStringLiteral("#888");
    } else if (!ackOk_) {
        text = QStringLiteral("板端**拒绝**了（原因见日志）");
        color = QStringLiteral("#d33");
    } else {
        text = QStringLiteral("板端生效：conf=%1 iou=%2")
                   .arg(ackConf_, 0, 'f', 3).arg(ackIou_, 0, 'f', 3);
        // 和滑块不一致就点出来。不一致是**有意义的**：说明板端裁过、
        // 或者有第二个客户端也在改。这时候信回显，不信滑块。
        if (qAbs(ackConf_ - reqConf_) > 1e-4 || qAbs(ackIou_ - reqIou_) > 1e-4) {
            text += QStringLiteral("（和滑块 %1/%2 不一致）")
                        .arg(reqConf_, 0, 'f', 2).arg(reqIou_, 0, 'f', 2);
            color = QStringLiteral("#e08a00");
        } else {
            color = QStringLiteral("#2a2");
        }
    }
    thrAckLabel_->setText(text);
    thrAckLabel_->setStyleSheet(
        QStringLiteral("color: %1; font-weight: bold;").arg(color));
}

void MainWindow::onCounters(quint64 frames, qint64 badBytes, quint64 heartbeats,
                            quint64 hbAcks, quint64 acks) {
    rxFrames_ = frames;
    badBytes_ = badBytes;
    heartbeats_ = heartbeats;
    hbAcks_ = hbAcks;
    acks_ = acks;
    updateStatusBar();
}

void MainWindow::onLog(const QString& line) {
    appendLog(line);
}

void MainWindow::appendLog(const QString& line) {
    const QString stamped =
        QDateTime::currentDateTime().toString(QStringLiteral("HH:mm:ss.zzz")) +
        QStringLiteral("  ") + line;
    logBox_->appendPlainText(stamped);

    // **同时写到 stderr。**
    //
    // 不写的话，无人值守（--selftest + offscreen）时这些事件日志**根本没人看得见**：
    // 它们只进了那个日志 dock，而 offscreen 下没有窗口、没人能读它。
    // 于是最需要日志的场合（CI/无人值守）恰好一个字都拿不到 ——
    // 表现是"自检打了汇总，但中间发生了什么完全不知道"，
    // 连"两条通道有没有各自断开再恢复"都没法判。
    //
    // 走 stderr 而不是 stdout，有两个理由：
    //   1. stderr 默认**不缓冲**，进程被杀（比如 SIGTERM/崩溃）时已经写出去的
    //      日志不会留在缓冲区里丢掉 —— 这种场合恰恰最需要日志；
    //   2. stdout 留给**机器读的汇总**（自检的那段），别和给人看的日志混在一起。
    std::fprintf(stderr, "%s\n", qPrintable(stamped));
    std::fflush(stderr);
}

// ---------------------------------------------------------------------------
//  面板刷新（节流）
// ---------------------------------------------------------------------------

void MainWindow::updateStatusBar() {
    // "心跳 回应/发出"：两个数一样才说明板端每一拍都答了。
    QString s = QStringLiteral("收包 %1 · 丢掉垃圾字节 %2 · 心跳回应/发出 %3/%4 · 阈值ACK %5")
                    .arg(rxFrames_).arg(badBytes_).arg(hbAcks_).arg(heartbeats_).arg(acks_);
    if (video_ != nullptr) {
        const VideoWorker::Stats vs = video_->stats();
        s += QStringLiteral(" · 视频 %1 fps · 解码 %2 ms · 覆盖 %3")
                 .arg(vs.fps, 0, 'f', 1).arg(vs.decodeMs, 0, 'f', 1).arg(vs.overwritten);
    }
    statLabel_->setText(s);
}

void MainWindow::refreshPanels() {
    updateStatusBar();
    if (!panelsDirty_ || !hasLatest_) return;
    panelsDirty_ = false;

    const FrameMeta& f = latest_;

    // ---- 告警 ----
    const int defects = f.defectCount();
    int alarms = 0;
    for (const Detection& d : f.dets) {
        if (isAlarm(d.classId)) ++alarms;
    }
    if (alarms > 0) {
        alarmLabel_->setText(QStringLiteral("⚠ %1 个需处理").arg(alarms));
        alarmLabel_->setStyleSheet(QStringLiteral("color: #e53935;"));
    } else if (defects > 0) {
        alarmLabel_->setText(QStringLiteral("%1 个缺陷").arg(defects));
        alarmLabel_->setStyleSheet(QStringLiteral("color: #ffa50f;"));
    } else {
        alarmLabel_->setText(QStringLiteral("✓ 无异常"));
        alarmLabel_->setStyleSheet(QStringLiteral("color: #2ec44f;"));
    }

    for (int i = 0; i < kClassCount; ++i) {
        classLabels_[i]->setText(QString::number(cumByClass_.value(i)));
    }

    // ---- 目标列表 ----
    table_->setRowCount(f.dets.size());
    const double imgArea = double(f.width) * double(f.height);
    for (int r = 0; r < f.dets.size(); ++r) {
        const Detection& d = f.dets[r];
        const double pct = imgArea > 0 ? d.area() * 100.0 / imgArea : 0.0;

        auto* c0 = new QTableWidgetItem(d.className);
        c0->setForeground(classColor(d.classId));
        if (isAlarm(d.classId)) {
            QFont bf = c0->font();
            bf.setBold(true);
            c0->setFont(bf);
        }
        table_->setItem(r, 0, c0);
        table_->setItem(r, 1, new QTableWidgetItem(QString::number(d.score, 'f', 3)));
        table_->setItem(r, 2, new QTableWidgetItem(fmtBox(d)));
        table_->setItem(r, 3, new QTableWidgetItem(QString::number(pct, 'f', 2)));
        table_->setItem(r, 4, new QTableWidgetItem(QString::number(f.seq)));
    }

    updateStatusBar();
}

}  // namespace mon
