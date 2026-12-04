// 单槽邮箱的单元测试。**零依赖**，PC 和板子上都能编、都能跑。
//
// 这块逻辑是整条流水线里最容易写错的部分（而且错了不会崩，只会"延迟慢慢变大"，
// 特别难查）。所以把它单独拎出来测，不上摄像头、不上 NPU —— 逻辑先在 PC 上验死，
// 再上板。这正是"多线程代码不用在板端写"这句话能站得住的前提。
//
// 编：g++ -std=c++17 -O2 -Iinclude -pthread tests/test_mailbox.cpp -o test_mailbox
// 跑：./test_mailbox

#include <atomic>
#include <chrono>
#include <cstdio>
#include <thread>
#include <vector>

#include "mailbox.h"

using namespace apple;
using namespace std::chrono_literals;

namespace {

int g_failed = 0;
int g_total = 0;

void check(bool ok, const char* what) {
    ++g_total;
    if (!ok) {
        ++g_failed;
        std::printf("  [FAIL] %s\n", what);
    } else {
        std::printf("  [ ok ] %s\n", what);
    }
}

struct Frame {
    int value = 0;
};

// ---------------------------------------------------------------------------
void test_latest_wins() {
    std::printf("\n== 取到的必须是最新的那一帧 ==\n");
    LatestFrameMailbox<Frame> mb;

    mb.publish(Frame{1});
    mb.publish(Frame{2});
    mb.publish(Frame{3});

    Frame f;
    FrameSeq seq = 0;
    const bool got = mb.acquire(f, seq);
    check(got, "acquire 拿到东西");
    check(f.value == 3, "拿到的是第 3 帧（不是第 1 帧）");
    check(seq == 3, "seq 是 3");

    const auto s = mb.stats();
    check(s.published == 3, "published == 3");
    check(s.overwritten == 2, "overwritten == 2（前两帧被覆盖）");
    check(s.consumed == 1, "consumed == 1");
}

void test_no_new_frame_no_consume() {
    std::printf("\n== 没有新帧就不能重复取到同一帧 ==\n");
    LatestFrameMailbox<Frame> mb;
    mb.publish(Frame{7});

    Frame f;
    FrameSeq seq = 0;
    check(mb.acquire(f, seq), "第一次 acquire 成功");
    check(!mb.try_acquire(f, seq), "第二次 try_acquire 失败（没有新帧）");
    check(mb.stats().consumed == 1, "consumed 仍然是 1");

    mb.publish(Frame{8});
    check(mb.try_acquire(f, seq), "publish 之后又能取到");
    check(f.value == 8, "取到的是新值");
}

void test_timeout() {
    std::printf("\n== 超时返回 false，且不动输出 ==\n");
    LatestFrameMailbox<Frame> mb;
    Frame f;
    f.value = 42;
    FrameSeq seq = 0;

    const auto t0 = std::chrono::steady_clock::now();
    const bool got = mb.acquire(f, seq, 80ms);
    const auto dt = std::chrono::duration_cast<std::chrono::milliseconds>(
                        std::chrono::steady_clock::now() - t0).count();
    check(!got, "空邮箱上 acquire 超时返回 false");
    check(dt >= 70, "确实等满了超时时间（>=70ms）");
    check(f.value == 42, "超时没有动 out");
    check(seq == 0, "超时没有动 last_seq");
}

void test_close_wakes_waiter() {
    std::printf("\n== close() 能唤醒阻塞中的线程（不然退出时会卡住）==\n");
    LatestFrameMailbox<Frame> mb;
    std::atomic<bool> returned{false};
    std::atomic<bool> result{true};

    std::thread waiter([&] {
        Frame f;
        FrameSeq seq = 0;
        result = mb.acquire(f, seq);   // 无限等
        returned = true;
    });

    std::this_thread::sleep_for(100ms);
    check(!returned.load(), "关闭前线程确实阻塞着");
    mb.close();
    for (int i = 0; i < 100 && !returned.load(); ++i) {
        std::this_thread::sleep_for(10ms);
    }
    check(returned.load(), "close() 之后线程醒了");
    check(!result.load(), "acquire 返回 false");
    waiter.join();
}

// 核心场景：生产 30 fps、消费 10 fps。邮箱必须是"有界延迟"，不是"排队"。
void test_bounded_latency_under_oversupply() {
    std::printf("\n== 过供给下的延迟有界（这就是「丢掉过时帧」的实测）==\n");
    LatestFrameMailbox<Frame> mb;
    constexpr int kFrames = 60;       // 生产 60 帧
    constexpr auto kProduce = 10ms;   // 100 fps
    constexpr auto kConsume = 30ms;   // 约 33 fps，消费明显慢于生产

    std::thread producer([&] {
        for (int i = 1; i <= kFrames; ++i) {
            mb.publish(Frame{i});
            std::this_thread::sleep_for(kProduce);
        }
        mb.close();
    });

    int consumed = 0;
    int worst_lag = 0;          // 取到的帧值 vs 生产者当时已经产到第几帧
    int max_seen_value = 0;
    std::atomic<int> produced_now{0};
    std::thread counter([&] {
        // 记录「取用这一刻生产者已经产了多少帧」，用来算积压
        while (!mb.closed()) {
            produced_now = static_cast<int>(mb.stats().published);
            std::this_thread::sleep_for(1ms);
        }
        produced_now = kFrames;
    });

    Frame f;
    FrameSeq seq = 0;
    while (mb.acquire(f, seq)) {
        ++consumed;
        max_seen_value = f.value;
        const int lag = produced_now.load() - f.value;
        if (lag > worst_lag) worst_lag = lag;
        // 消费者要**干活**：这一步就是"推理耗时"的替身。
        // 少了它，消费者会以空闲循环的速度抢帧，一帧都丢不掉，
        // 测试就变成了"验证消费者比生产者快"——毫无意义。
        std::this_thread::sleep_for(kConsume);
    }
    producer.join();
    counter.join();

    const auto s = mb.stats();
    std::printf("     生产 %llu 帧，消费 %d 帧，被覆盖 %llu 帧，最大积压 %d 帧\n",
                (unsigned long long)s.published, consumed,
                (unsigned long long)s.overwritten, worst_lag);

    check(consumed > 0, "消费者确实取到了帧");
    check(consumed < kFrames, "消费帧数少于生产帧数（确实丢了）");
    // 关键判据：积压必须是个小常数，不能随帧数增长。
    // 队列实现（60 帧、消费慢 3 倍）在这里会积到几十帧，而且随帧数线性增长。
    // 留 5 帧的余量是给 WSL 的调度抖动 —— 真实值一般 0~1，上面那行会打出来。
    check(worst_lag <= 5, "最大积压 <= 5 帧（队列实现在这里会到几十）");
    check(s.published == static_cast<std::uint64_t>(kFrames), "published 计数对得上");
    check(s.consumed + s.overwritten == s.published,
          "consumed + overwritten == published（帧守恒，没有凭空消失）");
    check(max_seen_value > 0, "取到过内容");
}

// 多线程压一下，看计数器自洽不自洽（能顺手暴露数据竞争）
void test_stress_counters() {
    std::printf("\n== 压测：计数器自洽 ==\n");
    LatestFrameMailbox<Frame> mb;
    constexpr int kFrames = 20000;

    std::thread producer([&] {
        for (int i = 1; i <= kFrames; ++i) {
            mb.publish(Frame{i});
        }
        mb.close();
    });

    std::uint64_t consumed = 0;
    Frame f;
    FrameSeq seq = 0;
    while (mb.acquire(f, seq)) {
        ++consumed;
    }
    producer.join();

    const auto s = mb.stats();
    std::printf("     生产 %llu，消费 %llu，覆盖 %llu\n",
                (unsigned long long)s.published, (unsigned long long)consumed,
                (unsigned long long)s.overwritten);
    check(s.published == static_cast<std::uint64_t>(kFrames), "published == 20000");
    check(consumed == s.consumed, "consumer 自己数 == stats.consumed");
    check(consumed + s.overwritten == s.published,
          "consumed + overwritten == published");
    check(skipped_since(s.published, seq) <= 1, "最后只剩最多 1 帧没取");
}

}  // namespace

int main() {
    std::printf("单槽邮箱单元测试\n");
    test_latest_wins();
    test_no_new_frame_no_consume();
    test_timeout();
    test_close_wakes_waiter();
    test_bounded_latency_under_oversupply();
    test_stress_counters();

    std::printf("\n%d/%d 通过\n", g_total - g_failed, g_total);
    if (g_failed) {
        std::printf("[FAIL] 有 %d 项没过\n", g_failed);
        return 1;
    }
    std::printf("[PASS]\n");
    return 0;
}
