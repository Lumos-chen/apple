// Qt 监控端入口。
//
// 用法:
//   qt_monitor [--host 172.20.10.2] [--port 9000] [--no-autoconnect]
//
// 起来之后：工具栏上的"连接"就按当前主机/端口去连板端的 --meta-port。

#include <QApplication>
#include <QCommandLineParser>
#include <QMetaType>
#include <QString>
#include <QTimer>

#include <cstdio>

#include "main_window.h"
#include "types.h"

int main(int argc, char** argv) {
    QApplication app(argc, argv);
    QApplication::setApplicationName(QStringLiteral("qt_monitor"));
    QApplication::setApplicationVersion(QStringLiteral("0.1"));

    // **必须在任何 QueuedConnection 之前注册。** 不注册的话，
    // 跨线程投递 mon::FrameMeta 时会在运行时报
    // "Cannot queue arguments of type 'mon::FrameMeta'"：
    // 编译期一声不吭，跑到收到第一包才炸。
    qRegisterMetaType<mon::FrameMeta>("mon::FrameMeta");
    qRegisterMetaType<mon::DeviceStatus>("mon::DeviceStatus");

    QCommandLineParser p;
    p.setApplicationDescription(
        QStringLiteral("苹果损伤检测的 Qt 监控端。视频走 libavcodec，"
                       "检测结果走板端的 TCP 元数据通道。"));
    p.addHelpOption();
    p.addVersionOption();

    QCommandLineOption hostOpt(QStringLiteral("host"),
                               QStringLiteral("板端地址"), QStringLiteral("host"),
                               QStringLiteral("172.20.10.2"));
    QCommandLineOption portOpt(QStringLiteral("port"),
                               QStringLiteral("板端元数据端口（--meta-port）"),
                               QStringLiteral("port"), QStringLiteral("9000"));
    QCommandLineOption noConnOpt(QStringLiteral("no-autoconnect"),
                                 QStringLiteral("启动后不自动连，手动点连接"));
    QCommandLineOption videoOpt(
        QStringLiteral("video"),
        QStringLiteral("自动开视频：RTSP 地址（默认 rtsp://<host>:8554/live）"),
        QStringLiteral("url"));
    QCommandLineOption noVideoOpt(QStringLiteral("no-video"),
                                  QStringLiteral("不自动开视频，手动点\"看视频\""));
    QCommandLineOption snapshotOpt(
        QStringLiteral("snapshot"),
        QStringLiteral("跑几秒后把窗口存成 PNG 然后退出。给**人眼**看画面和框对没对上"
                       "（--selftest 只能证明数据到了，证明不了框画在苹果上）"),
        QStringLiteral("file"));
    QCommandLineOption snapshotAtOpt(
        QStringLiteral("snapshot-at"),
        QStringLiteral("第几秒截图（默认 6）"), QStringLiteral("N"),
        QStringLiteral("6"));
    QCommandLineOption selfTestOpt(
        QStringLiteral("selftest"),
        QStringLiteral("自检：连上去跑 N 秒，把收到的数据打出来然后退出"
                       "（配合 QT_QPA_PLATFORM=offscreen 可以无人值守跑）"),
        QStringLiteral("N"));
    QCommandLineOption thrAtOpt(
        QStringLiteral("thr-at"),
        QStringLiteral("在第 SECS 秒把阈值滑块设成 conf/iou 并下发（可重复给多次）。"
                       "给无人值守自检用 —— offscreen 里没有鼠标，"
                       "\"拖滑块\"这件事只能这么替代"),
        QStringLiteral("SECS:CONF:IOU"));
    p.addOption(hostOpt);
    p.addOption(portOpt);
    p.addOption(noConnOpt);
    p.addOption(videoOpt);
    p.addOption(noVideoOpt);
    p.addOption(selfTestOpt);
    p.addOption(thrAtOpt);
    p.addOption(snapshotOpt);
    p.addOption(snapshotAtOpt);
    p.process(app);

    mon::MainWindow w;
    w.show();

    const QString host = p.value(hostOpt);
    const quint16 port = quint16(p.value(portOpt).toUShort());
    // 视频地址：没给就按主机名推一个（和板端 mediamtx 的约定一致）。
    const QString videoUrl = p.isSet(videoOpt)
                                 ? p.value(videoOpt)
                                 : QStringLiteral("rtsp://%1:8554/live").arg(host);
    const bool wantVideo = !p.isSet(noVideoOpt);

    if (p.isSet(selfTestOpt)) {
        const int secs = qMax(1, p.value(selfTestOpt).toInt());
        // 跑够时间就把汇总打出来。**退出码是有意义的**：
        // 收到过检测包才算通过 —— 连上了但一包没收到（比如板端 --meta-port
        // 没开、或者协议对不上）必须是失败，不能只看"连上了"。
        // M3 之后再加一条：开了视频就必须真的解出帧、而且配上元数据，
        // 否则"画面在动但框不跟着走"会算成通过。
        QTimer::singleShot(secs * 1000, &app, [&w, &app, secs, wantVideo] {
            std::printf("\n===== 自检（跑了 %d 秒）=====\n%s\n", secs,
                        qPrintable(w.summary()));
            const bool meta_ok = w.rxFrames() > 0 && w.uiFrames() > 0;
            const bool video_ok = !wantVideo || (w.videoDecoded() > 0 && w.videoShown() > 0);
            const bool pair_ok  = !wantVideo || w.pairedFrames() > 0;
            const bool ok = meta_ok && video_ok && pair_ok;

            if (!meta_ok) {
                std::printf("===== 失败：没收到检测包 =====\n");
            } else if (!video_ok) {
                std::printf("===== 失败：视频一帧都没解出来 =====\n");
            } else if (!pair_ok) {
                std::printf("===== 失败：解出了画面，但没有一帧配上元数据"
                            "（元数据和视频的到达时刻对不上）=====\n");
            } else {
                std::printf("===== 通过：元数据走到 UI，视频解出来了，两边对上了 =====\n");
            }
            app.exit(ok ? 0 : 3);
        });
    }

    if (p.isSet(snapshotOpt)) {
        const QString file = p.value(snapshotOpt);
        const int at = qMax(2, p.value(snapshotAtOpt).toInt());
        // 存的是**窗口这一层真正画出来的东西**（走的是同一个 paintEvent），
        // 不是另画一遍。所以要人眼看"框有没有画在苹果上"，看这张就够了。
        QTimer::singleShot(at * 1000, &app, [&w, &app, file, at] {
            const QPixmap pm = w.grab();
            const bool ok = pm.save(file);
            std::printf("\n===== 截图（第 %d 秒）=====\n  %s -> %s (%dx%d)\n", at,
                        ok ? "已保存" : "保存失败!", qPrintable(file),
                        pm.width(), pm.height());
            std::printf("%s\n", qPrintable(w.summary()));
            app.exit(ok ? 0 : 4);
        });
    }

    // 定时下发阈值（可给多次，用来做"抬高 conf → 检测数变少"这条自检）。
    for (const QString& spec : p.values(thrAtOpt)) {
        const QStringList parts = spec.split(QLatin1Char(':'));
        if (parts.size() != 3) {
            std::fprintf(stderr, "--thr-at 要写成 SECS:CONF:IOU，收到 %s\n",
                         qPrintable(spec));
            return 2;
        }
        bool okSecs = false, okConf = false, okIou = false;
        const int secs = parts[0].toInt(&okSecs);
        const double conf = parts[1].toDouble(&okConf);
        const double iou = parts[2].toDouble(&okIou);
        if (!okSecs || !okConf || !okIou) {
            std::fprintf(stderr, "--thr-at 解析失败: %s\n", qPrintable(spec));
            return 2;
        }
        // 负的秒数当 0 处理，别让 singleShot 收到负数。
        QTimer::singleShot(qMax(0, secs) * 1000, &w, [&w, conf, iou, secs] {
            std::printf("\n----- 第 %d 秒：阈值滑块设成 conf=%.2f iou=%.2f 并下发 -----\n",
                        secs, conf, iou);
            w.applyThreshold(conf, iou);
        });
    }

    // 排到事件循环里再连（而不是 show() 之后立刻连）：
    // 这样"连接中/已断开"这些日志一定出现在窗口已经建好之后，
    // 顺序和手动点连接完全一致。
    if (!p.isSet(noConnOpt)) {
        QMetaObject::invokeMethod(&w, [&w, host, port] { w.connectTo(host, port); },
                                  Qt::QueuedConnection);
    }
    if (wantVideo) {
        QMetaObject::invokeMethod(&w, [&w, videoUrl] { w.startVideo(videoUrl); },
                                  Qt::QueuedConnection);
    }

    return app.exec();
}
