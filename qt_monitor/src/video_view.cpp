#include "video_view.h"

#include <QFontMetrics>
#include <QPainter>
#include <QPaintEvent>
#include <QResizeEvent>

namespace mon {

VideoView::VideoView(QWidget* parent) : QWidget(parent) {
    setMinimumSize(320, 180);
    setAutoFillBackground(false);
    // 让控件自己去要重绘，别让背景被别的控件刷花。
    setAttribute(Qt::WA_OpaquePaintEvent, true);
}

void VideoView::setFrame(const QImage& img, const FrameMeta* meta, qint64 latencyMs) {
    img_ = img;
    latencyMs_ = latencyMs;
    if (meta != nullptr) {
        // **拷一份** —— 见 video_view.h 里为什么不能存指针。
        dets_ = meta->dets;
        seq_ = meta->seq;
        skipped_ = meta->skipped;
        hasMeta_ = true;
    } else {
        dets_.clear();
        hasMeta_ = false;
    }
    update();
}

void VideoView::clearFrame(const QString& hint) {
    img_ = QImage();
    dets_.clear();
    hasMeta_ = false;
    hint_ = hint;
    update();
}

void VideoView::setHint(const QString& hint) {
    if (hint_ == hint) return;
    hint_ = hint;
    update();
}

QRectF VideoView::imageRect() const {
    if (img_.isNull()) return QRectF();
    const double cw = width();
    const double ch = height();
    const double iw = img_.width();
    const double ih = img_.height();
    if (iw <= 0 || ih <= 0) return QRectF();

    const double scale = qMin(cw / iw, ch / ih);
    const double w = iw * scale;
    const double h = ih * scale;
    return QRectF((cw - w) * 0.5, (ch - h) * 0.5, w, h);
}

void VideoView::resizeEvent(QResizeEvent* e) {
    QWidget::resizeEvent(e);
    update();
}

void VideoView::paintEvent(QPaintEvent*) {
    QPainter p(this);
    p.fillRect(rect(), QColor(0x14, 0x14, 0x16));   // 近黑，和有画面时区分得开

    const QRectF dst = imageRect();

    if (img_.isNull() || !dst.isValid()) {
        p.setPen(QColor(0x9e, 0x9e, 0x9e));
        QFont f = p.font();
        f.setPointSizeF(f.pointSizeF() + 1.0);
        p.setFont(f);
        p.drawText(rect(), Qt::AlignCenter | Qt::TextWordWrap, hint_);
        return;
    }

    // 缩放用 SmoothTransformation 而不是 FastTransformation：
    // 640x360 放大到控件尺寸时 Fast 会有明显锯齿，而这只是软件光栅
    // （WSL 没有 /dev/dri，走 llvmpipe），640x360 这个尺寸下平滑缩放
    // 的开销实测可以忽略。
    p.setRenderHint(QPainter::SmoothPixmapTransform, true);
    p.drawImage(dst, img_);

    if (!hasMeta_) return;

    // ---- 叠框 ----
    const double sx = dst.width() / img_.width();
    const double sy = dst.height() / img_.height();

    // 线宽随控件缩放走，但别细到看不见。
    const double lw = qBound(1.2, dst.width() / 400.0, 3.5);
    QFont labelFont = p.font();
    labelFont.setPointSizeF(qBound(7.0, dst.width() / 70.0, 11.0));
    p.setFont(labelFont);
    const QFontMetrics fm(labelFont);

    for (const Detection& d : dets_) {
        const QColor c = classColor(d.classId);

        QRectF r(dst.left() + d.x1 * sx, dst.top() + d.y1 * sy,
                 (d.x2 - d.x1) * sx, (d.y2 - d.y1) * sy);
        if (r.width() < 1.0 || r.height() < 1.0) continue;

        p.setPen(QPen(c, lw));
        p.setBrush(Qt::NoBrush);
        p.drawRect(r);

        // 标签：类别名 + 分数。**画在框里面靠上**（框贴到画面顶边时
        // 画在外面会跑到图像外，被裁掉看不见）。
        const QString text =
            QStringLiteral("%1 %2").arg(d.className).arg(d.score, 0, 'f', 2);
        const int tw = fm.horizontalAdvance(text) + 8;
        const int th = fm.height();
        QRectF bg(r.left(), r.top(), tw, th);
        if (bg.bottom() > dst.bottom()) bg.moveTop(r.bottom() - th);

        p.fillRect(bg, QColor(c.red(), c.green(), c.blue(), 200));
        p.setPen(QColor(0x10, 0x10, 0x10));
        p.drawText(bg, Qt::AlignCenter, text);
    }

    // ---- 左上角信息条 ----
    // 板端 seq 和"被覆盖了多少帧"直接画在画面上：截图/录屏的时候
    // 这两个数比日志有用（日志在另一个终端里）。
    if (hasMeta_) {
        QString info = QStringLiteral("seq %1").arg(seq_);
        if (skipped_ > 0) info += QStringLiteral("  (+%1 帧被覆盖)").arg(skipped_);
        // 写"对齐"不写"延迟"：这个数是视频帧和元数据**到达时刻**之差，
        // 两者都是 PC 时钟所以有意义；但它不是端到端延迟（板端和 PC 的
        // 时钟没有共同原点，算不出端到端）。见 types.h 的说明。
        if (latencyMs_ >= 0) info += QStringLiteral("  对齐 ±%1 ms").arg(latencyMs_);

        QFont f = p.font();
        f.setPointSizeF(qBound(7.0, dst.width() / 80.0, 10.0));
        p.setFont(f);
        const QFontMetrics fm2(f);
        const QRectF bg(dst.left() + 6, dst.top() + 6,
                        fm2.horizontalAdvance(info) + 10, fm2.height() + 2);
        p.fillRect(bg, QColor(0, 0, 0, 130));
        p.setPen(QColor(0xe0, 0xe0, 0xe0));
        p.drawText(bg, Qt::AlignCenter, info);
    }
}

}  // namespace mon
