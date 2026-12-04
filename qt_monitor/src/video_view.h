#pragma once

// 视频显示区：画一帧图 + 叠上检测框。
//
// 坐标换算只有**一次**：图像像素坐标 → 控件坐标。
// 为什么不需要别的换算：板端的框本来就是在**视频图像坐标系**里的
// （letterbox 之后框会映射回原图坐标），而给 Qt 端看的视频是 640x360，
// `1280x720 缩 0.5` 和 `640x360 缩 1.0` 经过 letterbox 得到的是**同一个
// 640x640**，所以模型输入没变、框坐标天然就是视频坐标。见 README §十 和
// 板端 README 的"降分辨率保帧率"一节。
//
// 本控件**不做任何 IO、不解码**，只负责画。

#include <QImage>
#include <QWidget>

#include "types.h"

namespace mon {

class VideoView : public QWidget {
    Q_OBJECT

public:
    explicit VideoView(QWidget* parent = nullptr);

    // meta 可以为 nullptr（这一帧还没配上元数据），此时只画图不画框。
    // 图像按 `img` 的尺寸自己缩放，调用方不用管控件多大。
    //
    // latencyMs 是调用方估出来的"大约多少毫秒"（见 MetaStore::medianOffsetMs），
    // 只用于左上角那行字。-1 表示还没估出来。**估算不在这里做** ——
    // 这个控件不解码、不碰网络，只负责画。
    void setFrame(const QImage& img, const mon::FrameMeta* meta,
                  qint64 latencyMs = -1);
    void clearFrame(const QString& hint);

    // 视频通道当前的状态文字（"未连接"/"解码中"…），画在没画面的时候。
    void setHint(const QString& hint);

protected:
    void paintEvent(QPaintEvent* e) override;
    void resizeEvent(QResizeEvent* e) override;

private:
    // 图像在控件里的摆放（等比缩放 + 居中留黑边）。
    QRectF imageRect() const;

    QImage img_;
    QString hint_ = QStringLiteral("等待视频…");
    // 画框用的那一份元数据。**存值不存指针**：MetaStore 是环形的，
    // 下一次 push 就会覆盖掉旧的那条，存指针会在重绘时读到别的帧。
    QVector<Detection> dets_;
    quint64 seq_ = 0;
    qint64 latencyMs_ = 0;
    quint64 skipped_ = 0;
    bool hasMeta_ = false;
};

}  // namespace mon
