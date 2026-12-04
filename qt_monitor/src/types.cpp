#include "types.h"

#include <QElapsedTimer>

#include <algorithm>

namespace mon {

qint64 nowMonoMs() {
    // 函数内 static：C++11 保证初始化是线程安全的（magic static），
    // 而且只会在第一次调用时 start()。之后 elapsed() 是 const，
    // 多线程读没问题。
    static QElapsedTimer timer = [] {
        QElapsedTimer t;
        t.start();
        return t;
    }();
    return timer.elapsed();
}

QString defaultClassName(int id) {
    switch (id) {
        case kHealthy:   return QStringLiteral("healthy");
        case kWoundBite: return QStringLiteral("wound_bite");
        case kRotten:    return QStringLiteral("rotten");
        case kBurnOther: return QStringLiteral("burn_other");
        default:         return QStringLiteral("class_%1").arg(id);
    }
}

// 配色只跟 class_id 走，和名字无关 —— 模型换名字不该换颜色。
// 选色理由：healthy 用绿（"没事"的通用语义），三个缺陷类按严重程度上暖色。
QColor classColor(int id) {
    switch (id) {
        case kHealthy:   return QColor(0x2e, 0xc4, 0x4f);   // 绿
        case kWoundBite: return QColor(0xff, 0xa5, 0x0f);   // 橙
        case kRotten:    return QColor(0xe5, 0x39, 0x35);   // 红
        case kBurnOther: return QColor(0x9b, 0x59, 0xb6);   // 紫
        default:         return QColor(0x9e, 0x9e, 0x9e);   // 灰（未知类别）
    }
}

bool isDefect(int id) {
    return id != kHealthy && id >= 0;
}

bool isAlarm(int id) {
    return id == kRotten || id == kBurnOther;
}

int FrameMeta::defectCount() const {
    int n = 0;
    for (const Detection& d : dets) {
        if (isDefect(d.classId)) ++n;
    }
    return n;
}

// ---------------------------------------------------------------------------
//  MetaStore
// ---------------------------------------------------------------------------

void MetaStore::push(const FrameMeta& f) {
    buf_[head_] = f;
    head_ = (head_ + 1) % kCapacity;
    if (size_ < kCapacity) ++size_;
}

const FrameMeta* MetaStore::last() const {
    if (size_ == 0) return nullptr;
    return &buf_[(head_ - 1 + kCapacity) % kCapacity];
}

void MetaStore::clear() {
    head_ = 0;
    size_ = 0;
}

const FrameMeta* MetaStore::nearestByArrival(qint64 t) const {
    if (size_ == 0) return nullptr;
    // 环形缓冲里从新到旧找，第一个"到达时刻不晚于 t"的……但更简单也更稳的
    // 做法是全扫一遍取绝对值最小 —— 128 条，一帧一次，开销可以忽略，
    // 而且不怕环形缓冲里跨了回绕点、时间戳不单调。
    const FrameMeta* best = nullptr;
    qint64 bestDiff = 0;
    for (int i = 0; i < size_; ++i) {
        const int idx = (head_ - 1 - i + kCapacity * 2) % kCapacity;
        const FrameMeta& f = buf_[idx];
        const qint64 diff = f.arrivedMs > t ? f.arrivedMs - t : t - f.arrivedMs;
        if (best == nullptr || diff < bestDiff) {
            best = &f;
            bestDiff = diff;
        }
    }
    return best;
}

void MedianWindow::push(qint64 v) {
    buf_[head_] = v;
    head_ = (head_ + 1) % kCapacity;
    if (n_ < kCapacity) ++n_;
}

qint64 MedianWindow::median() const {
    if (n_ == 0) return 0;
    QVector<qint64> v(buf_, buf_ + n_);
    std::sort(v.begin(), v.end());
    return v[v.size() / 2];
}

qint64 MedianWindow::min() const {
    if (n_ == 0) return 0;
    qint64 m = buf_[0];
    for (int i = 1; i < n_; ++i) m = std::min(m, buf_[i]);
    return m;
}

qint64 MedianWindow::max() const {
    if (n_ == 0) return 0;
    qint64 m = buf_[0];
    for (int i = 1; i < n_; ++i) m = std::max(m, buf_[i]);
    return m;
}

void MedianWindow::clear() {
    head_ = 0;
    n_ = 0;
}

qint64 MetaStore::medianOffsetMs() const {
    if (size_ == 0) return 0;

    QVector<qint64> offs;
    offs.reserve(size_);
    for (int i = 0; i < size_; ++i) {
        const int idx = (head_ - 1 - i + kCapacity * 2) % kCapacity;
        const FrameMeta& f = buf_[idx];
        // arrivedMs 和 tsMs 来自**两个不同的时钟**，相减本身没有物理意义，
        // 但差值在一段时间内是稳定的（= 时钟差 + 单向延迟），
        // 取中位数正好把抖动和偶发的排队毛刺压掉。
        offs.push_back(f.arrivedMs - f.tsMs);
    }
    std::sort(offs.begin(), offs.end());
    return offs[offs.size() / 2];
}

}  // namespace mon
