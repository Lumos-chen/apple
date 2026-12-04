#include "sources.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <stdexcept>
#include <thread>
#include <vector>

#if defined(__linux__)
#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>
#endif

namespace apple {

const char* gst_format_name(PixelFormat f) {
    switch (f) {
        case PixelFormat::BGR: return "bgr";
        case PixelFormat::RGB: return "rgb";
        case PixelFormat::GRAY: return "gray8";
    }
    return "bgr";
}

namespace {

std::vector<std::string> split_tab(const std::string& line) {
    std::vector<std::string> out;
    std::size_t start = 0;
    while (true) {
        const std::size_t p = line.find('\t', start);
        if (p == std::string::npos) {
            out.push_back(line.substr(start));
            break;
        }
        out.push_back(line.substr(start, p - start));
        start = p + 1;
    }
    return out;
}

bool read_exact(const std::string& path, std::vector<std::uint8_t>& out, std::size_t expect) {
    std::ifstream f(path, std::ios::binary);
    if (!f) return false;
    out.resize(expect);
    f.read(reinterpret_cast<char*>(out.data()), static_cast<std::streamsize>(expect));
    return static_cast<std::size_t>(f.gcount()) == expect;
}

}  // namespace

// ---------------------------------------------------------------------------
RawDirSource::RawDirSource(Options opts) : opts_(std::move(opts)) {
    if (opts_.dir.empty()) {
        throw std::invalid_argument("RawDirSource: 目录为空");
    }
    if (!std::filesystem::is_directory(opts_.dir)) {
        throw std::runtime_error("RawDirSource: 不是目录 " + opts_.dir);
    }

    // manifest.txt 的 stem 是净化过的（去掉了空格括号），而 .raw 就是按 stem 命名的。
    // 逐行读 w/h，再拼出 .raw 路径 —— 顺序就是 manifest 的顺序，可复现。
    std::ifstream mf(opts_.manifest);
    if (!mf) {
        throw std::runtime_error("RawDirSource: 打不开 " + opts_.manifest);
    }
    std::string line;
    std::vector<Item> all;
    while (std::getline(mf, line)) {
        if (line.empty() || line[0] == '#') continue;
        const std::vector<std::string> p = split_tab(line);
        if (p.size() < 3) continue;
        Item it;
        it.path = opts_.dir + "/" + p[0] + ".raw";
        it.w = std::atoi(p[1].c_str());
        it.h = std::atoi(p[2].c_str());
        if (it.w <= 0 || it.h <= 0) continue;
        if (!std::filesystem::exists(it.path)) continue;
        all.push_back(std::move(it));
    }
    if (all.empty()) {
        throw std::runtime_error("RawDirSource: " + opts_.dir
                                 + " 下没有 manifest 里列的 .raw");
    }

    // 合成摄像头必须是固定尺寸 —— 真摄像头的每一帧尺寸当然一样。
    // 数据集里混着 1920x1080 的照片和 4K 截图，所以这里挑**出现最多的**那个尺寸，
    // 而不是"第一张的尺寸"：第一张可能是个 233x216 的小图，那样整个"视频"
    // 就只有一张图在循环，测出来的东西没什么代表性。
    // （教训：一开始就是按第一张挑的，结果 20 张里只用上了 1 张。）
    std::vector<std::pair<std::pair<int, int>, int>> sizes;
    for (const Item& it : all) {
        bool found = false;
        for (auto& e : sizes) {
            if (e.first.first == it.w && e.first.second == it.h) {
                ++e.second;
                found = true;
                break;
            }
        }
        if (!found) sizes.push_back({{it.w, it.h}, 1});
    }
    auto best = sizes[0];
    for (const auto& e : sizes) {
        if (e.second > best.second) best = e;
    }
    width_ = best.first.first;
    height_ = best.first.second;

    for (Item& it : all) {
        if (it.w == width_ && it.h == height_) {
            files_.push_back(std::move(it));
        }
    }
    const int skipped = static_cast<int>(all.size() - files_.size());
    if (skipped > 0) {
        std::fprintf(stderr, "[WARN] 尺寸不一致的有 %d 张，跳过；只用 %dx%d 的 %zu 张\n",
                     skipped, width_, height_, files_.size());
    }

    // 预加载。见 Options::max_cache_bytes 的注释 —— 不预加载的话"采集"会变成
    // 磁盘 IO 的瓶颈，帧率根本喂不上去，丢帧测试就白做了。
    const std::size_t frame_bytes =
        static_cast<std::size_t>(width_) * static_cast<std::size_t>(height_) * 3U;
    for (const Item& it : files_) {
        if (cache_bytes_ + frame_bytes > opts_.max_cache_bytes && !cache_.empty()) {
            break;
        }
        std::vector<std::uint8_t> buf;
        if (!read_exact(it.path, buf, frame_bytes)) {
            std::fprintf(stderr, "[WARN] 读不了 %s，跳过\n", it.path.c_str());
            continue;
        }
        cache_bytes_ += buf.size();
        cache_.push_back(std::move(buf));
    }
    if (cache_.empty()) {
        throw std::runtime_error("RawDirSource: 一帧都没预加载成功");
    }
}

bool RawDirSource::next(Image& out) {
    if (stopped_ || cache_.empty()) return false;
    if (!opts_.loop && idx_ >= cache_.size()) return false;

    // 定速：按理想的下一帧时刻累加，而不是每帧 sleep(1/fps)。
    // 后者会把每帧自身的开销也叠进去，跑一会儿实际帧率就明显低于设定值，
    // 而那会让丢帧统计失去意义（"丢帧"其实是被源自身的开销拖出来的）。
    if (opts_.fps > 0.0) {
        const auto period = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(1.0 / opts_.fps));
        auto now = std::chrono::steady_clock::now();
        if (!started_) {
            next_due_ = now;
            started_ = true;
        }
        if (next_due_ > now) {
            std::this_thread::sleep_until(next_due_);
            now = std::chrono::steady_clock::now();
        }
        next_due_ += period;
        // 落后太多就把基准拉回当下。否则会进入"追赶"模式：连续突发补帧，
        // 短时间喂进来的帧数远超设定帧率 —— 那测出来的丢帧数就是假的。
        if (next_due_ < now) {
            next_due_ = now;
        }
    }

    if (idx_ >= cache_.size()) {
        idx_ = 0;   // loop
    }
    // 拷贝而不是 move：循环播放时同一帧要被反复用。
    // 这一步就是"从驱动缓冲区拷一帧出来"的等价物，也是 Image 存在的理由 ——
    // 拷贝完这帧就和源无关了，可以安全地跨线程传。
    out.width = width_;
    out.height = height_;
    out.format = PixelFormat::RGB;   // dump_raw.py 写出的是 RGB
    out.pixels = cache_[idx_++];
    return true;
}

void RawDirSource::stop() { stopped_ = true; }

std::string RawDirSource::describe() const {
    char buf[256];
    std::snprintf(buf, sizeof(buf),
                  "RawDirSource %s : %zu 张 %dx%d 已预加载 %.1f MB @ %.1f fps%s",
                  opts_.dir.c_str(), cache_.size(), width_, height_,
                  static_cast<double>(cache_bytes_) / (1024.0 * 1024.0), opts_.fps,
                  opts_.loop ? " loop" : "");
    return buf;
}

// ---------------------------------------------------------------------------
RawDirSink::RawDirSink(std::string dir, int max_frames)
    : dir_(std::move(dir)), max_frames_(max_frames) {
    std::error_code ec;
    std::filesystem::create_directories(dir_, ec);
}

bool RawDirSink::write(const Image& img) {
    if (max_frames_ > 0 && written_ >= max_frames_) {
        return false;
    }
    char name[64];
    std::snprintf(name, sizeof(name), "frame_%05d.raw", written_);
    std::ofstream f(dir_ + "/" + name, std::ios::binary);
    if (!f) {
        std::fprintf(stderr, "[FAIL] 写不了 %s/%s\n", dir_.c_str(), name);
        return false;
    }
    f.write(reinterpret_cast<const char*>(img.pixels.data()),
            static_cast<std::streamsize>(img.pixels.size()));
    ++written_;
    return true;
}

std::string RawDirSink::describe() const {
    return "RawDirSink " + dir_ + (max_frames_ ? " (最多 " + std::to_string(max_frames_) + " 帧)"
                                               : "");
}

// ---------------------------------------------------------------------------
FifoSink::FifoSink(Options opts) : opts_(std::move(opts)) {
    if (opts_.path.empty()) {
        throw std::invalid_argument("FifoSink: 路径为空");
    }
#if defined(__linux__)
    // FIFO 不存在就建（mkfifo 是幂等的：已存在会返回 EEXIST，不算错）
    if (mkfifo(opts_.path.c_str(), 0666) != 0 && errno != EEXIST) {
        throw std::runtime_error("FifoSink: mkfifo " + opts_.path + " 失败: "
                                 + std::strerror(errno));
    }

    // 等读端。**这里绝对不能直接 open(O_WRONLY)** —— 那是阻塞的，读端不来就
    // 永远卡住，表现和死机一模一样：没有输出、Ctrl-C 也没反应（还在 open 里），
    // 完全看不出是"gst-launch 没起"。这个坑是实测踩到的：
    // 读端因为 FIFO 还没建而失败退出，这边就静静地挂住了。
    //
    // 所以用 O_WRONLY|O_NONBLOCK：没有读端时立刻返回 ENXIO 而不是挂住，
    // 于是可以带超时地轮询，并且**每 5 秒报一次在等什么**。
    const auto deadline = std::chrono::steady_clock::now()
                        + std::chrono::seconds(opts_.open_timeout_s);
    int waited_ms = 0;
    while (true) {
        fd_ = ::open(opts_.path.c_str(), O_WRONLY | O_NONBLOCK);
        if (fd_ >= 0) break;
        if (errno != ENXIO) {
            throw std::runtime_error("FifoSink: 打开 " + opts_.path + " 失败: "
                                     + std::strerror(errno));
        }
        if (std::chrono::steady_clock::now() >= deadline) {
            throw std::runtime_error(
                "FifoSink: 等了 " + std::to_string(opts_.open_timeout_s)
                + " 秒还没有读端打开 " + opts_.path
                + "。gst-launch / mediamtx 起了吗？要先起读端，再起这个程序。");
        }
        if (waited_ms == 0 || waited_ms % 5000 == 0) {
            std::fprintf(stderr, "[FifoSink] 等读端打开 %s ...（%d 秒）\n",
                         opts_.path.c_str(), waited_ms / 1000);
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(100));
        waited_ms += 100;
    }

    // 打开之后必须把 O_NONBLOCK 摘掉。带着它写，"管道满了"会返回 EAGAIN，
    // 而 write() 变成部分写 —— 一帧 1 MB 写一半返回，gst 那边按固定
    // blocksize 读，整条流从此错位，画面花掉而且不会自愈。
    const int flags = ::fcntl(fd_, F_GETFL, 0);
    if (flags >= 0) {
        ::fcntl(fd_, F_SETFL, flags & ~O_NONBLOCK);
    }
    std::fprintf(stderr, "[FifoSink] 读端已连接（等了 %.1f 秒）\n",
                 static_cast<double>(waited_ms) / 1000.0);
#else
    throw std::runtime_error("FifoSink 只能在 Linux 上用（板子是 Linux，PC 上用 --sink null）");
#endif
}

FifoSink::~FifoSink() {
#if defined(__linux__)
    if (fd_ >= 0) {
        ::close(fd_);
        fd_ = -1;
    }
#endif
}

bool FifoSink::write(const Image& img) {
#if defined(__linux__)
    if (fd_ < 0 || broken_) return false;
    if (opts_.width == 0) {
        opts_.width = img.width;
        opts_.height = img.height;
        std::fprintf(stderr, "[FifoSink] 尺寸定为 %dx%d %s（gst 那边要一致）\n",
                     opts_.width, opts_.height, gst_format_name(opts_.format));
    }
    if (img.width != opts_.width || img.height != opts_.height) {
        std::fprintf(stderr, "[FAIL] FifoSink: 帧尺寸变了 %dx%d（约定 %dx%d）\n",
                     img.width, img.height, opts_.width, opts_.height);
        broken_ = true;
        return false;
    }
    if (img.format != opts_.format) {
        std::fprintf(stderr, "[FAIL] FifoSink: 帧格式是 %s，约定 %s\n",
                     gst_format_name(img.format), gst_format_name(opts_.format));
        broken_ = true;
        return false;
    }

    // 完整写完一帧再返回。**部分写**（pipe 满了被信号打断）在这里是致命的：
    // gst 那边按固定 blocksize 读，少写一个字节整条流就会错位，画面从此花掉。
    // 所以循环写到写完为止。
    const std::uint8_t* p = img.pixels.data();
    std::size_t left = img.pixels.size();
    while (left > 0) {
        const ssize_t n = ::write(fd_, p, left);
        if (n < 0) {
            if (errno == EINTR) continue;
            // EPIPE = 读端没了（gst-launch 退了 / VLC 关了）。不当错误，
            // 报告一句就让流水线收工 —— 推流断了不该把检测也停了。
            std::fprintf(stderr, "[FifoSink] 写失败（读端大概退出了）: %s\n",
                         std::strerror(errno));
            broken_ = true;
            return false;
        }
        p += n;
        left -= static_cast<std::size_t>(n);
    }
    ++written_;
    if (opts_.max_frames > 0 && written_ >= opts_.max_frames) {
        return false;
    }
    return true;
#else
    (void)img;
    return false;
#endif
}

std::string FifoSink::gst_caps() const {
    return gst_caps_for(opts_.format, opts_.width, opts_.height);
}

std::string FifoSink::gst_command(const std::string& fifo_path) const {
    if (opts_.width <= 0 || opts_.height <= 0) return {};
    return gst_rtsp_command(fifo_path, opts_.format, opts_.width, opts_.height);
}

std::string gst_caps_for(PixelFormat f, int width, int height, int fps) {
    char buf[192];
    std::snprintf(buf, sizeof(buf), "rawvideoparse format=%s width=%d height=%d framerate=%d/1",
                  gst_format_name(f), width, height, fps);
    return buf;
}

std::string gst_rtsp_command(const std::string& fifo_path, PixelFormat f, int width, int height,
                             int fps, const std::string& rtsp_url) {
    // blocksize 必须是**一整帧**的字节数：filesrc 按这个粒度往读，
    // 给小于一帧的值会让 gst 把一帧拆成好几次 read，配合 rawvideoparse 的
    // 固定 caps 就会错位。给正好一帧最简单也最不会错。
    const long long frame_bytes =
        static_cast<long long>(width) * static_cast<long long>(height) *
        (f == PixelFormat::GRAY ? 1 : 3);
    //
    // ⚠️ **do-timestamp=true 是必须的**，它不是可选优化。
    //    没有它，rawvideoparse 会按 caps 里的 framerate 给每帧贴时间戳：
    //    我们的 caps 写 framerate=30/1（要给 mpph264enc 的 gop/码率控制用），
    //    可流水线实际只有 ~12.6 fps（瓶颈在 NPU 推理），于是每帧被贴上
    //    1/30 秒的时间戳 —— **媒体时钟比真实时钟快 2.4 倍，播放器会快放**。
    //    实测：12 秒收到 155 帧，而 RTP 时间戳只跨了 155 × 3000 = 465000
    //    ticks = 5.17 秒。这就是"推流看着正常但画面在赶"的根因。
    //
    //    加上 do-timestamp=true 之后，filesrc 按**读到的时刻**给 buffer 打戳，
    //    媒体时钟就跟真实时钟一致了。实测 PTS 间隔从 33.3ms 变成 85.6ms
    //    （喂帧间隔本来就是 85ms），证实生效。
    //    板子上实测过：rawvideoparse **不会**覆盖上游已有的 PTS，
    //    所以不需要把 framerate 改成 0/1 —— 那样反而有让编码器 fps=0 的风险。
    char buf[576];
    std::snprintf(buf, sizeof(buf),
                  "gst-launch-1.0 -q filesrc location=%s blocksize=%lld do-timestamp=true "
                  "! %s ! videoconvert "
                  "! mpph264enc ! h264parse ! rtspclientsink location=%s",
                  fifo_path.c_str(), frame_bytes, gst_caps_for(f, width, height, fps).c_str(),
                  rtsp_url.c_str());
    return buf;
}

std::string FifoSink::describe() const {
    char buf[256];
    if (opts_.width <= 0) {
        // 还没见过第一帧。别打 "(0x0)" —— 那看着像出了错，
        // 其实只是"还没定"。说清楚在等什么。
        std::snprintf(buf, sizeof(buf), "FifoSink %s（%s，尺寸等第一帧来定）",
                      opts_.path.c_str(), gst_format_name(opts_.format));
    } else {
        std::snprintf(buf, sizeof(buf), "FifoSink %s (%dx%d %s)", opts_.path.c_str(),
                      opts_.width, opts_.height, gst_format_name(opts_.format));
    }
    return buf;
}

}  // namespace apple
