#pragma once

#include <cstdint>
#include <cstdio>
#include <string>
#include <vector>

#include "image.h"
#include "pipeline.h"

namespace apple {

// ---------------------------------------------------------------------------
// 帧来源
// ---------------------------------------------------------------------------

// 把一批 .raw 当成"摄像头"按固定帧率播放。
//
// 存在的意义：**让三线程流水线和丢帧逻辑能在 PC 上完整验证**，不用碰真摄像头。
// 30 fps 喂进去、推理人为限速到 15 fps（PipelineConfig::fake_infer_ms），
// 就能量出邮箱到底丢了多少帧、端到端延迟有没有随运行时间增长。
// 板端跑的是同一个 Pipeline，只换 IFrameSource 的实现。
//
// .raw 的格式：紧凑的 HxWx3 uint8，由 tools/dump_raw.py 产出（orig/ 目录）。
class RawDirSource final : public IFrameSource {
public:
    struct Options {
        std::string dir;         // orig/*.raw 所在目录
        std::string manifest;    // manifest.txt（拿每张的 w/h）
        double fps = 30.0;       // 0 = 全速喂，不限速
        bool loop = true;        // 播完是否从头再来
        // 预加载到内存的上限。**必须预加载**：真摄像头的一帧是从驱动缓冲区
        // 来的（微秒级），而这里的 .raw 在磁盘上、在 WSL 里还要经过 /mnt/c 的
        // 9p 文件系统（一次读 6 MB 要 100 ms 以上）。不预加载的话"采集"
        // 就成了 IO 瓶颈，30 fps 根本喂不进去，丢帧测试也就无从谈起 ——
        // 一开始就是这么踩的：设了 30 fps 实际只跑出 8.4 fps，一帧没丢，
        // 看起来"邮箱没问题"，其实是源根本没喂快。
        std::size_t max_cache_bytes = 256U * 1024U * 1024U;
    };

    explicit RawDirSource(Options opts);

    bool next(Image& out) override;
    void stop() override;
    std::string describe() const override;

    int width() const { return width_; }
    int height() const { return height_; }
    std::size_t count() const { return files_.size(); }

    std::size_t cached_frames() const { return cache_.size(); }
    std::size_t cache_bytes() const { return cache_bytes_; }

private:
    struct Item {
        std::string path;
        int w = 0;
        int h = 0;
    };

    Options opts_;
    std::vector<Item> files_;
    std::vector<std::vector<std::uint8_t>> cache_;   // 预加载的帧内容
    std::size_t cache_bytes_ = 0;
    std::size_t idx_ = 0;
    int width_ = 0;
    int height_ = 0;
    std::chrono::steady_clock::time_point next_due_{};
    bool stopped_ = false;
    bool started_ = false;
};

// ---------------------------------------------------------------------------
// 帧去处
// ---------------------------------------------------------------------------

// 什么都不做，只计数。用来量流水线本身的开销（不含编码/推流）。
class NullSink final : public IFrameSink {
public:
    bool write(const Image&) override {
        ++count_;
        return true;
    }
    std::string describe() const override { return "null（只计数）"; }
    std::uint64_t count() const { return count_; }

private:
    std::uint64_t count_ = 0;
};

// 把处理完的帧逐张写成 .raw。对拍/肉眼检查画框结果用。
class RawDirSink final : public IFrameSink {
public:
    RawDirSink(std::string dir, int max_frames = 0);

    bool write(const Image& img) override;
    std::string describe() const override;

private:
    std::string dir_;
    int max_frames_;
    int written_ = 0;
};

// 把帧写进命名管道，交给 gst-launch-1.0 去硬编 + 推 RTSP。
//
// **这个类里没有一行推流代码** —— 编码/H.264/RTSP 全在 gst-launch 那边。
// C++ 只负责把裸像素按固定尺寸塞进 FIFO。这样 C++ 侧不需要 FFmpeg/GStreamer
// 的开发头文件和库，交叉编译的 sysroot 能一直保持"十几个文件"的规模。
//
// ⚠️ 打开 FIFO 写端会**阻塞到有读端打开为止**。所以必须先起 gst-launch（或
//    mediamtx 那套），再起这个程序。反过来会卡在 open 上，看起来像死机。
class FifoSink final : public IFrameSink {
public:
    struct Options {
        std::string path;                    // /tmp/apple_board.fifo
        PixelFormat format = PixelFormat::BGR;  // gst 那边的 rawvideoparse format=
        int width = 0;                       // 0 = 用第一帧的实际尺寸
        int height = 0;
        int max_frames = 0;                  // 0 = 不限
        // 等读端最多等多久。超时就报错退出，而不是无限挂住 ——
        // "没有输出也不响应"是最难查的失败形态，宁可明确报错。
        int open_timeout_s = 30;
    };

    explicit FifoSink(Options opts);
    ~FifoSink() override;

    bool write(const Image& img) override;
    std::string describe() const override;

    // 给 tools/rtsp.sh 打印对应的 gst-launch 命令行用（两边的尺寸/格式必须一致，
    // 所以由同一个类来报，而不是各写一份常量）。
    std::string gst_caps() const;

    // 完整的 gst-launch 命令，用的是**已经定下来的**尺寸/格式。
    // 尺寸还没定（没给 --fifo-size 且第一帧还没来）时返回空串。
    std::string gst_command(const std::string& fifo_path) const;

private:
    Options opts_;
    int fd_ = -1;
    int written_ = 0;
    bool broken_ = false;
    std::string resolved_wh_;
};

// PixelFormat -> gst 的 format 名。放这儿是为了让 C++ 和 shell 脚本
// 不会各写一份字符串然后慢慢漂移。
const char* gst_format_name(PixelFormat f);

// rawvideoparse 的 caps 串。**静态的，不需要构造 FifoSink** ——
// 这一点是必须的：FifoSink 的构造函数会阻塞在 open(FIFO) 上等读端打开，
// 而配套的 gst 命令恰恰要**在那之前**打出来给用户抄到另一个终端去跑。
// 先构造再打印 = 永远打印不出来（程序已经卡住了）。
// 实例方法 gst_caps() 和这里共用同一份实现，所以不会出现"打印的和实际写的不一致"。
std::string gst_caps_for(PixelFormat f, int width, int height, int fps = 30);

// 完整的 gst-launch 命令：从 FIFO 读裸像素 -> H.264 硬件编码 -> 推给本机 RTSP 服务。
// 尺寸/格式/帧率三项两边必须完全一致，对不上不会报错，只会花屏或颜色颠倒 ——
// 所以它由**这一个函数**生成，rtsp.sh 通过 `apple_pipeline --print-gst` 拿，
// 不自己在 shell 里拼一遍。
std::string gst_rtsp_command(const std::string& fifo_path, PixelFormat f, int width, int height,
                             int fps = 30,
                             const std::string& rtsp_url = "rtsp://127.0.0.1:8554/live");

}  // namespace apple
