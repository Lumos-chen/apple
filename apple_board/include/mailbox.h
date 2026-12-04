#pragma once

#include <chrono>
#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <utility>

namespace apple {

using FrameSeq = std::uint64_t;  // 0 = 还没有任何帧

// 单槽「最新帧」邮箱（不是队列）。
//
// 为什么不是队列 —— 这是这个工程里最容易踩错的一个设计点：
//   摄像头 30 fps、推理只有 15 fps。用队列的话，生产比消费快一倍，
//   队列长度单调增长，**延迟无界** —— 屏幕上永远在放越来越旧的画面，
//   而且越来越卡。跑十分钟之后延迟就是十分钟。
//   单槽邮箱里新帧直接**覆盖**还没被取走的旧帧，延迟被钉死在"一个推理周期"内
//   （15 fps 时约 66 ms），被覆盖掉的那些就是"丢掉的过时帧"。
// 换句话说：丢帧不是要额外写的逻辑，而是单槽结构**自带**的后果。
// 我们要做的只是把它**数出来**，别让它变成看不见的行为。
//
// 线程安全。publish 不阻塞（拿锁即走），acquire 阻塞到有比 last_seq 更新的帧。
template <typename T>
class LatestFrameMailbox {
public:
    struct Stats {
        std::uint64_t published = 0;    // publish 调用次数
        std::uint64_t consumed = 0;     // acquire 成功次数
        std::uint64_t overwritten = 0;  // 投递时槽里还有没被取走的帧 -> 那帧被丢了
    };

    // 投递。**永远不阻塞**，也不会失败：拿不到锁就等锁，槽里有货就覆盖。
    // 这是刻意的 —— 采集线程绝不能被下游拖住。一旦它被拖住，V4L2 的缓冲会堵，
    // 驱动内部就成了新的队列，延迟又无界了，等于白设计。
    //
    // 返回 true 表示**这一投递丢掉了一帧**（槽里那帧还没被取走就被覆盖了）。
    // 让调用方直接拿这个布尔去累加丢帧计数，而不是先读一遍 stats 再读一遍、
    // 拿两次读数的差 —— 那样每个丢帧判断要多拿两次锁，也更容易写错。
    bool publish(T frame) {
        bool dropped = false;
        {
            std::lock_guard<std::mutex> lk(m_);
            ++stats_.published;
            ++seq_;
            if (slot_.has_value()) {
                ++stats_.overwritten;   // 上一帧还没人取，被这次覆盖掉了
                dropped = true;
            }
            slot_ = std::move(frame);
            slot_seq_ = seq_;
        }
        cv_.notify_one();
        return dropped;
    }

    // 等一帧比 last_seq 新的（无限等）。拿到就写进 out 并更新 last_seq。
    // 邮箱已关闭时返回 false，out 不动。
    //
    // 无限等是对的：推理线程没帧就该闲着，不该空转烧 CPU。
    bool acquire(T& out, FrameSeq& last_seq) {
        std::unique_lock<std::mutex> lk(m_);
        cv_.wait(lk, [&] { return closed_ || fresh(last_seq); });
        return take(out, last_seq);
    }

    // 带超时的版本。给"我还要周期性干点别的（打印统计、看退出标志）"的线程用。
    // 超时返回 false，**不会**动 out 和 last_seq。
    bool acquire(T& out, FrameSeq& last_seq, std::chrono::milliseconds timeout) {
        std::unique_lock<std::mutex> lk(m_);
        const bool ready = cv_.wait_for(lk, timeout, [&] {
            return closed_ || fresh(last_seq);
        });
        if (!ready) {
            return false;
        }
        return take(out, last_seq);
    }

    // 不阻塞地看一眼。给"顺手取最新帧"的场景用。
    bool try_acquire(T& out, FrameSeq& last_seq) {
        std::lock_guard<std::mutex> lk(m_);
        return take(out, last_seq);
    }

    // 唤醒所有等待者，让它们看到 closed_ 后返回 false。析构或收尾前必须调 ——
    // 否则正在 wait 的线程永远醒不来，表现就是"按了 Ctrl-C 但进程不退出"。
    void close() {
        {
            std::lock_guard<std::mutex> lk(m_);
            closed_ = true;
        }
        cv_.notify_all();
    }

    bool closed() const {
        std::lock_guard<std::mutex> lk(m_);
        return closed_;
    }

    Stats stats() const {
        std::lock_guard<std::mutex> lk(m_);
        return stats_;
    }

    FrameSeq latest_seq() const {
        std::lock_guard<std::mutex> lk(m_);
        return seq_;
    }

private:
    // 要求调用方已持锁。
    bool fresh(FrameSeq last_seq) const {
        return slot_.has_value() && slot_seq_ > last_seq;
    }

    bool take(T& out, FrameSeq& last_seq) {
        if (!fresh(last_seq)) {
            return false;   // 只可能是 closed_ 或被 try_acquire 抢先
        }
        out = std::move(*slot_);
        last_seq = slot_seq_;
        slot_.reset();      // 槽空出来了，下一帧进来不算"覆盖"
        ++stats_.consumed;
        return true;
    }

    mutable std::mutex m_;
    std::condition_variable cv_;
    std::optional<T> slot_;      // optional 复用同一块内存：换帧不重新分配
    bool closed_ = false;
    FrameSeq seq_ = 0;
    FrameSeq slot_seq_ = 0;
    Stats stats_;
};

// 消费者视角的丢帧数：上次拿到 last_seq 之后，又 publish 了几帧没被这个消费者看见。
//
// 和 Stats::overwritten 不是一回事 —— overwritten 是**生产者**视角
// （投递时槽里有货），这里是**消费者**视角（两次 acquire 之间跳了几个 seq）。
// 稳态下两者接近但不相等，差在"最后一帧还躺在槽里"这类边界上。
// 报告丢帧率时要说清用的是哪个，不然数字对不上。
inline std::uint64_t skipped_since(std::uint64_t published, FrameSeq last_seq) {
    return published > last_seq ? published - last_seq : 0;
}

}  // namespace apple
