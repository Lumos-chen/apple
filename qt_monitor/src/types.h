#pragma once

// 板端检测结果的 PC 侧表示，以及元数据的环形缓冲。
//
// 这些结构要**跨线程传**（网络线程 → UI 线程），所以：
//   - 值语义，没有指针/引用成员；
//   - 注册成 Qt 元类型（main.cpp 里 qRegisterMetaType），
//     否则 QueuedConnection 会在运行时报
//     "Cannot queue arguments of type ..."（编译期不报，很容易漏）。

#include <QColor>
#include <QMetaType>   // Q_DECLARE_METATYPE
#include <QString>
#include <QVector>
#include <QtGlobal>

namespace mon {

// 四个类别。**名字只是兜底** —— 板端每一条检测都带 `n`（类别名），
// 客户端优先用它，这样以后模型改了类别不用跟着改客户端。
// 这里这份用于"还没收到名字时"占位，以及配色。
enum ClassId {
    kHealthy   = 0,
    kWoundBite = 1,
    kRotten    = 2,
    kBurnOther = 3,
    kClassCount = 4,
};

QString defaultClassName(int id);
QColor  classColor(int id);

// 这个类别算不算"缺陷"。healthy 不算。
bool isDefect(int id);
// 这个类别要不要报警（烂 / 烧伤）。比 isDefect 更严一档：
// 目标列表里全都列，告警区只放这两个。
bool isAlarm(int id);

// 全局单调时钟（毫秒，从第一次调用起算）。
//
// **网络线程和视频线程必须共用这一个**：对齐就是把视频帧的到达时刻和
// 元数据的到达时刻放在一起比大小，两边各用各的原点就没法比了。
//
// 用单调时钟而不是 QDateTime::currentMSecsSinceEpoch()（墙上时间）：
// 墙上时间会被 NTP 校正、时区调整、手动改时间拽着跳，
// 跳一下就会让"最近的那一帧"突然选错，而且这种错是偶发的、很难复现。
qint64 nowMonoMs();

struct Detection {
    int     classId = -1;
    QString className;
    double  score = 0.0;
    double  x1 = 0, y1 = 0, x2 = 0, y2 = 0;

    double width()  const { return x2 - x1; }
    double height() const { return y2 - y1; }
    double area()   const { return width() * height(); }
    double cx()     const { return (x1 + x2) * 0.5; }
    double cy()     const { return (y1 + y2) * 0.5; }
};

// 一帧的检测结果。对应板端一个 `Frame`。
struct FrameMeta {
    quint64 seq = 0;          // 板端的推理帧号（单调递增）
    qint64  tsMs = 0;         // **板端**的单调时钟（steady_clock，不是墙上时间）
    int     width = 0;        // 图像尺寸（框坐标就是这个坐标系）
    int     height = 0;
    QVector<Detection> dets;

    // **PC 侧**收到这一包的时刻（PC 的单调时钟）。
    // 对齐用的就是它 —— 见 MetaStore 的说明。
    qint64  arrivedMs = 0;
    // 有多少帧因为客户端跟不上被板端丢掉了（seq 的跳变）。
    // 单槽覆盖是**设计好的行为**，不是错误，但要显示出来。
    quint64 skipped = 0;

    int defectCount() const;
};

// 板端设备状态（0x02）。每秒一包。
struct DeviceStatus {
    bool    valid = false;
    int     clients = 0;
    double  fpsCam = 0, fpsInf = 0, fpsStream = 0;
    double  inferMs = 0, postMs = 0, e2eMs = 0, uptimeS = 0;
    quint64 detsTotal = 0, dropA = 0, dropB = 0;
};

// ---------------------------------------------------------------------------
//  固定窗口的中位数
// ---------------------------------------------------------------------------
// 窗口只有几十个元素、每帧才 push 一次，所以直接存数组、每次排序取中位数
// 就够了，不值得上更聪明的结构。
class MedianWindow {
public:
    static constexpr int kCapacity = 64;

    void push(qint64 v);
    // 空的时候返回 0。**调用方要自己用 empty() 区分"中位数就是 0"和"还没有数据"**
    // —— 这个坑真踩过：延迟估算那块原来靠"返回负数 = 还没估出来"来判断，
    // 结果时钟差是负的时候，明明估出来了却报"还没估出来"。
    qint64 median() const;
    // 最值不是给界面用的，是给**排查**用的：中位数会把"偶发的极端值"
    // 藏起来。对齐误差这块踩过 —— 9 秒那次中位数报 520 ms、18 秒那次报
    // 11 ms，光看中位数会以为"跑久一点就收敛了"（像是启动瞬间的暂态），
    // 其实是那 9 秒里元数据通道断过一次、中间有 1.1 秒根本没有元数据，
    // 落在这段里的视频帧当然配不到近的元数据。看 max 就一眼能分辨
    // "每个样本都大"（真的对不齐）和"个别样本大"（中间丢了一段）。
    qint64 min() const;
    qint64 max() const;
    int    count() const { return n_; }
    bool empty() const { return n_ == 0; }
    void clear();

private:
    qint64 buf_[kCapacity] = {};
    int head_ = 0;
    int n_ = 0;
};

// ---------------------------------------------------------------------------
//  元数据环形缓冲
// ---------------------------------------------------------------------------
//
// 为什么要有它：视频和元数据走**两条不同的通道**（RTSP/MJPEG + TCP），
// 各自的延迟和帧率都不一样，显示的时候要拿"最接近"的那一帧元数据来配。
//
// ⚠️ **这是近似对齐，不是精确对齐。** 我们只有：
//   - 板端的 `tsMs`（板子自己的单调时钟，和 PC 的时钟没有共同原点，
//     板子没有 RTC 电池、也没联网对时，两边差多少是随机的）；
//   - 每一包在 PC 侧的到达时刻 `arrivedMs`。
// 所以只能按**到达时刻**找最近的（假设两条通道的单向延迟接近），
// 再用滑动的中位数把 `arrivedMs - tsMs` 估出来，报一个"大约多少毫秒"。
//
// 要做**精确**对齐，得把 frame_id 塞进视频流本身（SEI 或 RTP 扩展头），
// 那是另一件事，现在没做。这个限制在 README 里也照实写了。
class MetaStore {
public:
    static constexpr int kCapacity = 128;

    void push(const FrameMeta& f);

    // 找 arrival 最接近 t 的那一帧。空的时候返回 nullptr。
    const FrameMeta* nearestByArrival(qint64 t) const;

    // 最近 kOffsetWindow 帧的 (arrivedMs - tsMs) 中位数，即"大约的端到端
    // 延迟 + 两边时钟差"。**只有 arrive 和 ts 都在的帧才算。**
    qint64 medianOffsetMs() const;

    const FrameMeta* last() const;
    int size() const { return size_; }
    void clear();

private:
    FrameMeta buf_[kCapacity];
    int head_ = 0;    // 下一个要写的位置
    int size_ = 0;
};

}  // namespace mon

// 这两个要跨线程走 QueuedConnection。**必须声明 + 注册**，
// 否则运行时报 "Cannot queue arguments of type 'mon::FrameMeta'"
// —— 编译期一声不吭，只在跑到那一步才炸，很容易以为是自己代码错了。
Q_DECLARE_METATYPE(mon::FrameMeta)
Q_DECLARE_METATYPE(mon::DeviceStatus)
