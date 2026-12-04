#include "camera.h"

#include <algorithm>
#include <cerrno>
#include <cstdio>
#include <cstring>
#include <stdexcept>
#include <string>
#include <vector>

#include <dirent.h>
#include <fcntl.h>
#include <poll.h>
#include <sys/ioctl.h>
#include <sys/mman.h>
#include <unistd.h>

#include <linux/videodev2.h>

namespace apple {
namespace {

std::string errno_str() { return std::strerror(errno); }

const char* ioctl_name(unsigned long req) {
    switch (req) {
        case VIDIOC_QUERYCAP: return "VIDIOC_QUERYCAP";
        case VIDIOC_ENUM_FMT: return "VIDIOC_ENUM_FMT";
        case VIDIOC_G_FMT: return "VIDIOC_G_FMT";
        case VIDIOC_S_FMT: return "VIDIOC_S_FMT";
        case VIDIOC_G_PARM: return "VIDIOC_G_PARM";
        case VIDIOC_S_PARM: return "VIDIOC_S_PARM";
        case VIDIOC_REQBUFS: return "VIDIOC_REQBUFS";
        case VIDIOC_QUERYBUF: return "VIDIOC_QUERYBUF";
        case VIDIOC_QBUF: return "VIDIOC_QBUF";
        case VIDIOC_DQBUF: return "VIDIOC_DQBUF";
        case VIDIOC_STREAMON: return "VIDIOC_STREAMON";
        case VIDIOC_STREAMOFF: return "VIDIOC_STREAMOFF";
        default: return "VIDIOC_?";
    }
}

// 统一的 ioctl 报错。V4L2 的 ioctl 失败时 errno 的含义经常被误读：
//   EBUSY  —— 通常不是"设备被占用"，而是 STREAMON 时缓冲没全部 QBUF 进去
//   EINVAL —— 多半是 v4l2_format/streamparm 的 type 字段没填对
// 所以把 ioctl 名字一起打出来，比自己对着 errno 猜快得多。
void throw_ioctl(unsigned long req, const std::string& dev, const std::string& extra = "") {
    std::string m = dev + ": " + ioctl_name(req) + " 失败: " + errno_str();
    if (!extra.empty()) m += "（" + extra + "）";
    throw std::runtime_error(m);
}

// 在当前 fd 上列出所有格式/分辨率/帧率组合。
//
// 为什么在**当前 fd** 上做而不是再 open 一次：V4L2 设备允许多次 open，
// 但每次 open 都是一个独立的 file handle，某些驱动（尤其 Rockchip 的 ISP
// 节点）在第二次 open 时会返回不同的能力集。用同一个 fd 拿到的一定是
// 这个设备真实的支持列表。
std::vector<CameraFormat> enumerate_fd(int fd, std::string& err) {
    std::vector<CameraFormat> out;

    for (int fi = 0;; ++fi) {
        v4l2_fmtdesc fdesc{};
        fdesc.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        fdesc.index = static_cast<__u32>(fi);
        if (ioctl(fd, VIDIOC_ENUM_FMT, &fdesc) < 0) {
            break;   // EINVAL = 到头了，不是错误
        }

        const std::string pf = fourcc_to_str(fdesc.pixelformat);
        const std::string desc = reinterpret_cast<const char*>(fdesc.description);

        // 分辨率
        std::vector<std::pair<int, int>> sizes;
        for (int si = 0;; ++si) {
            v4l2_frmsizeenum fsize{};
            fsize.index = static_cast<__u32>(si);
            fsize.pixel_format = fdesc.pixelformat;
            if (ioctl(fd, VIDIOC_ENUM_FRAMESIZES, &fsize) < 0) break;
            if (fsize.type == V4L2_FRMSIZE_TYPE_DISCRETE) {
                sizes.push_back({static_cast<int>(fsize.discrete.width),
                                 static_cast<int>(fsize.discrete.height)});
            } else {
                // STEPWISE/CONTINUOUS —— 只报上下限，不去穷举（会有几千个组合）。
                // 这种设备（多为 ISP 节点，不是 UVC 摄像头）本来也不是我们
                // 主要对付的对象。
                sizes.push_back({static_cast<int>(fsize.stepwise.min_width),
                                 static_cast<int>(fsize.stepwise.min_height)});
                sizes.push_back({static_cast<int>(fsize.stepwise.max_width),
                                 static_cast<int>(fsize.stepwise.max_height)});
                break;
            }
            if (si > 512) break;   // 防驱动给个无穷列表把内存吃光
        }
        if (sizes.empty()) sizes.push_back({0, 0});   // 报不出尺寸也要报格式

        for (const auto& wh : sizes) {
            std::vector<std::pair<int, int>> rates;
            if (wh.first > 0) {
                for (int ii = 0;; ++ii) {
                    v4l2_frmivalenum fival{};
                    fival.index = static_cast<__u32>(ii);
                    fival.pixel_format = fdesc.pixelformat;
                    fival.width = static_cast<__u32>(wh.first);
                    fival.height = static_cast<__u32>(wh.second);
                    if (ioctl(fd, VIDIOC_ENUM_FRAMEINTERVALS, &fival) < 0) break;
                    if (fival.type == V4L2_FRMIVAL_TYPE_DISCRETE) {
                        rates.push_back({static_cast<int>(fival.discrete.denominator),
                                         static_cast<int>(fival.discrete.numerator)});
                    } else {
                        rates.push_back({static_cast<int>(fival.stepwise.max.denominator),
                                         static_cast<int>(fival.stepwise.max.numerator)});
                        break;
                    }
                    if (ii > 256) break;
                }
            }
            if (rates.empty()) rates.push_back({0, 1});

            for (const auto& r : rates) {
                CameraFormat cf;
                cf.width = wh.first;
                cf.height = wh.second;
                cf.fourcc = fdesc.pixelformat;
                cf.pixel_format = pf;
                cf.description = desc;
                cf.fps_num = r.first;
                cf.fps_den = r.second;
                out.push_back(cf);
            }
        }
    }

    if (out.empty()) {
        err = "设备没有报出任何采集格式（是采集节点吗？）";
    }
    return out;
}

// 默认的格式选择：优先 MJPG。
//
// 理由见 camera.h：YUYV 未压缩，1080p 需要 124 MB/s，USB2 喂不动，
// 驱动会自己降到 ~5 fps。MJPG 压到 1/10 左右，同样的线能跑 30 fps。
// 这是**默认选 MJPG** 的唯一原因，不是为了省带宽。
std::uint32_t pick_default_fourcc(const std::vector<CameraFormat>& fmts, int w, int h,
                                  bool& exact_match) {
    exact_match = false;
    auto has = [&](std::uint32_t fc, bool need_exact) {
        for (const auto& f : fmts) {
            if (f.fourcc != fc) continue;
            if (!need_exact) return true;
            if (f.width == w && f.height == h) return true;
        }
        return false;
    };
    if (has(V4L2_PIX_FMT_MJPEG, true)) { exact_match = true; return V4L2_PIX_FMT_MJPEG; }
    if (has(V4L2_PIX_FMT_MJPEG, false)) return V4L2_PIX_FMT_MJPEG;
    if (has(V4L2_PIX_FMT_YUYV, true)) { exact_match = true; return V4L2_PIX_FMT_YUYV; }
    if (has(V4L2_PIX_FMT_YUYV, false)) return V4L2_PIX_FMT_YUYV;
    // 都没有就用驱动报的第一个（总比 S_FMT 一个不认识的 fourcc 强）
    return fmts.empty() ? 0u : fmts.front().fourcc;
}

}  // namespace

// ---------------------------------------------------------------------------
std::string fourcc_to_str(std::uint32_t f) {
    char s[5];
    s[0] = static_cast<char>(f & 0xFF);
    s[1] = static_cast<char>((f >> 8) & 0xFF);
    s[2] = static_cast<char>((f >> 16) & 0xFF);
    s[3] = static_cast<char>((f >> 24) & 0xFF);
    s[4] = '\0';
    // 不可打印的字符换成 '?'。直接把原始字节塞进终端会打出控制字符，
    // 把后面所有的输出都搞乱 —— 排查时最怕这个。
    for (int i = 0; i < 4; ++i) {
        if (s[i] < 32 || s[i] > 126) s[i] = '?';
    }
    return std::string(s);
}

std::uint32_t fourcc_from_str(const std::string& s) {
    if (s.size() != 4) return 0;
    return static_cast<std::uint32_t>(static_cast<unsigned char>(s[0]))
         | (static_cast<std::uint32_t>(static_cast<unsigned char>(s[1])) << 8)
         | (static_cast<std::uint32_t>(static_cast<unsigned char>(s[2])) << 16)
         | (static_cast<std::uint32_t>(static_cast<unsigned char>(s[3])) << 24);
}

std::string CameraFormat::str() const {
    char buf[160];
    if (width > 0) {
        std::snprintf(buf, sizeof(buf), "%-4s %dx%d @%.1f fps", pixel_format.c_str(), width,
                      height, fps());
    } else {
        std::snprintf(buf, sizeof(buf), "%-4s (尺寸未知)", pixel_format.c_str());
    }
    return buf;
}

// ---------------------------------------------------------------------------
std::vector<CameraFormat> V4l2Camera::enumerate(const std::string& device, std::string& err) {
    err.clear();
    const int fd = ::open(device.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (fd < 0) {
        err = device + ": 打不开: " + errno_str();
        return {};
    }
    std::vector<CameraFormat> out = enumerate_fd(fd, err);
    ::close(fd);
    return out;
}

std::vector<std::string> V4l2Camera::list_capture_devices() {
    std::vector<std::string> out;
    // 扫 /dev/video0..63。不用 /dev/v4l/by-id 是为了不依赖 udev 规则 ——
    // 板子上的 by-id 符号链接确实有（usb-SN0002_1080P_USB_Camera_...-index0），
    // 但用编号扫一遍更直接，而且能把那些**只能输出 metadata 的 ISP 节点**筛掉。
    for (int i = 0; i < 64; ++i) {
        char path[64];
        std::snprintf(path, sizeof(path), "/dev/video%d", i);
        const int fd = ::open(path, O_RDWR | O_NONBLOCK, 0);
        if (fd < 0) continue;

        v4l2_capability cap{};
        bool ok = false;
        if (ioctl(fd, VIDIOC_QUERYCAP, &cap) == 0) {
            // ⚠️ 能力位必须这样读：新版驱动用 capabilities 里的
            //    V4L2_CAP_DEVICE_CAPS 标志表示"请看 device_caps 字段"，
            //    直接读 capabilities 会看到一堆被"或"上去的通用位，
            //    于是把只支持 metadata 的节点也当成能采集的。
            const std::uint32_t caps =
                (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
            ok = (caps & V4L2_CAP_VIDEO_CAPTURE) != 0;
        }
        ::close(fd);
        if (ok) out.push_back(path);
    }
    return out;
}

// ---------------------------------------------------------------------------
V4l2Camera::V4l2Camera(CameraOptions opts) : opts_(std::move(opts)), codec_(opts_.jpeg) {
    try {
        open_device();
        configure();
        map_buffers();
        start_stream();
    } catch (...) {
        close_all();
        throw;
    }
}

V4l2Camera::~V4l2Camera() { close_all(); }

void V4l2Camera::open_device() {
    // O_NONBLOCK：DQBUF 在没有帧时立刻返回 EAGAIN 而不是挂住。
    // 配合 poll() 才能做到"超时可控、stop() 之后能立刻退出"。
    // 用阻塞模式的话，stop() 之后要等下一帧到来才能返回 —— 摄像头没插就是永久卡死。
    fd_ = ::open(opts_.device.c_str(), O_RDWR | O_NONBLOCK, 0);
    if (fd_ < 0) {
        throw std::runtime_error(opts_.device + ": 打不开: " + errno_str()
                                 + "（摄像头插好了吗？用 --list-cameras 看看有哪些节点）");
    }

    v4l2_capability cap{};
    if (ioctl(fd_, VIDIOC_QUERYCAP, &cap) < 0) {
        throw_ioctl(VIDIOC_QUERYCAP, opts_.device);
    }
    const std::uint32_t caps =
        (cap.capabilities & V4L2_CAP_DEVICE_CAPS) ? cap.device_caps : cap.capabilities;
    if ((caps & V4L2_CAP_VIDEO_CAPTURE) == 0) {
        throw std::runtime_error(opts_.device + " 不是采集设备（"
                                 + reinterpret_cast<const char*>(cap.card)
                                 + "）。板子上很多 /dev/videoN 是 ISP/MIPI 的参数或"
                                   "metadata 节点，只能用 --list-cameras 挑能采集的。");
    }
    if ((caps & V4L2_CAP_STREAMING) == 0) {
        throw std::runtime_error(opts_.device + " 不支持 streaming I/O（只支持 read/write）");
    }
}

void V4l2Camera::configure() {
    std::string err;
    const std::vector<CameraFormat> supported = enumerate_fd(fd_, err);
    for (const auto& f : supported) {
        std::fprintf(stderr, "[cam] 支持: %s\n", f.str().c_str());
    }

    std::uint32_t want = opts_.fourcc;
    bool exact = false;
    if (want == 0) {
        want = pick_default_fourcc(supported, opts_.width, opts_.height, exact);
        std::fprintf(stderr, "[cam] 未指定格式，自动选 %s\n", fourcc_to_str(want).c_str());
    }

    // ---- S_FMT ----
    v4l2_format fmt{};
    fmt.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    fmt.fmt.pix.width = static_cast<__u32>(opts_.width);
    fmt.fmt.pix.height = static_cast<__u32>(opts_.height);
    fmt.fmt.pix.pixelformat = want;
    fmt.fmt.pix.field = V4L2_FIELD_ANY;
    if (ioctl(fd_, VIDIOC_S_FMT, &fmt) < 0) {
        throw_ioctl(VIDIOC_S_FMT, opts_.device,
                    "要的是 " + fourcc_to_str(want) + " " + std::to_string(opts_.width) + "x"
                        + std::to_string(opts_.height));
    }

    // ---- S_PARM：设帧率 ----
    // ⚠️ 顺序很讲究：UVC 驱动在 S_FMT 时可能会把帧率重置掉，所以帧率必须在
    //    S_FMT **之后**设。而 S_PARM 又可能反过来微调格式，所以最后还要再
    //    G_FMT 读一次。任何一步不回读，拿到的就是"我以为的"而不是"实际的"。
    v4l2_streamparm parm{};
    parm.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    parm.parm.capture.timeperframe.numerator = 1;
    parm.parm.capture.timeperframe.denominator = static_cast<__u32>(opts_.fps);
    if (ioctl(fd_, VIDIOC_S_PARM, &parm) < 0) {
        std::fprintf(stderr, "[cam] [WARN] 设帧率 %d 失败: %s（继续，用驱动默认）\n",
                     opts_.fps, errno_str().c_str());
    }

    // ---- 回读真实格式 ----
    // 这就是参考实现缺的那一步。驱动有权拒绝你要的分辨率并按自己的能力
    // 改一个相近的，而 S_FMT **仍然返回成功**。不回读就会拿错误的宽高去
    // 解读缓冲，表现为画面斜掉或者花屏。
    v4l2_format got{};
    got.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd_, VIDIOC_G_FMT, &got) < 0) {
        throw_ioctl(VIDIOC_G_FMT, opts_.device);
    }

    actual_.width = static_cast<int>(got.fmt.pix.width);
    actual_.height = static_cast<int>(got.fmt.pix.height);
    actual_.fourcc = got.fmt.pix.pixelformat;
    actual_.pixel_format = fourcc_to_str(actual_.fourcc);
    actual_.bytesperline = static_cast<int>(got.fmt.pix.bytesperline);
    actual_.sizeimage = static_cast<int>(got.fmt.pix.sizeimage);

    // 驱动没报 stride（有些驱动对压缩格式就填 0）时按未压缩的宽度兜底。
    // 这一步是给 YUYV 用的；MJPG 的转换路径根本不看它。
    if (actual_.bytesperline <= 0) {
        actual_.bytesperline = actual_.width * 2;
    }

    if (ioctl(fd_, VIDIOC_G_PARM, &parm) == 0
        && parm.parm.capture.timeperframe.numerator > 0) {
        actual_.fps_num = static_cast<int>(parm.parm.capture.timeperframe.denominator);
        actual_.fps_den = static_cast<int>(parm.parm.capture.timeperframe.numerator);
    }

    // 你要的和驱动给的不一样 —— 必须大声说出来。这是排查"帧率不对/画面不对"
    // 时第一个要看的东西，静默接受的话后面全是黑盒。
    if (actual_.width != opts_.width || actual_.height != opts_.height
        || actual_.fourcc != want) {
        std::fprintf(stderr,
                     "[cam] [WARN] 驱动改了你要求的格式！\n"
                     "       要的是 %s %dx%d，实际给的是 %s %dx%d\n",
                     fourcc_to_str(want).c_str(), opts_.width, opts_.height,
                     actual_.pixel_format.c_str(), actual_.width, actual_.height);
    }
    if (actual_.fps() > 0.0 && actual_.fps() < opts_.fps * 0.9) {
        std::fprintf(stderr,
                     "[cam] [WARN] 实际帧率 %.1f 低于要求的 %d。\n"
                     "       YUYV 未压缩，1080p 需要约 124 MB/s，USB2 喂不动会掉到 ~5fps；\n"
                     "       要 1080p30 就得用 MJPG。当前格式是 %s。\n",
                     actual_.fps(), opts_.fps, actual_.pixel_format.c_str());
    }

    if (actual_.fourcc != V4L2_PIX_FMT_MJPEG && actual_.fourcc != V4L2_PIX_FMT_JPEG
        && actual_.fourcc != V4L2_PIX_FMT_YUYV) {
        throw std::runtime_error(
            "不支持的像素格式 " + actual_.pixel_format
            + "：目前只实现了 MJPG（解码）和 YUYV（转换）。"
              "用 --list-cameras 看看设备支持哪些，再用 --cam-fourcc 指定。");
    }
}

void V4l2Camera::map_buffers() {
    v4l2_requestbuffers req{};
    req.count = static_cast<__u32>(std::max(2, opts_.buffer_count));
    req.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    req.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd_, VIDIOC_REQBUFS, &req) < 0) {
        throw_ioctl(VIDIOC_REQBUFS, opts_.device);
    }
    if (req.count < 2) {
        throw std::runtime_error(opts_.device + ": 只拿到 "
                                 + std::to_string(req.count)
                                 + " 个缓冲（至少要 2 个）。内存不够？");
    }
    // req.count 已经被驱动改成**实际**给的数量，用它而不是我们自己要的数量。
    buffers_.resize(req.count);

    for (std::size_t i = 0; i < buffers_.size(); ++i) {
        v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = static_cast<__u32>(i);
        if (ioctl(fd_, VIDIOC_QUERYBUF, &buf) < 0) {
            throw_ioctl(VIDIOC_QUERYBUF, opts_.device);
        }
        buffers_[i].length = buf.length;
        buffers_[i].start =
            ::mmap(nullptr, buf.length, PROT_READ | PROT_WRITE, MAP_SHARED, fd_, buf.m.offset);
        if (buffers_[i].start == MAP_FAILED) {
            buffers_[i].start = nullptr;
            throw std::runtime_error(opts_.device + ": mmap 失败: " + errno_str());
        }
    }
}

void V4l2Camera::start_stream() {
    for (std::size_t i = 0; i < buffers_.size(); ++i) {
        v4l2_buffer buf{};
        buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        buf.memory = V4L2_MEMORY_MMAP;
        buf.index = static_cast<__u32>(i);
        if (ioctl(fd_, VIDIOC_QBUF, &buf) < 0) {
            // EBUSY 在这里的经典含义是"缓冲没全部入队" —— 但这里明明是在入队。
            // 真正的原因通常是 STREAMON 已经在跑了（重复 start）。
            throw_ioctl(VIDIOC_QBUF, opts_.device, "第 " + std::to_string(i) + " 个缓冲");
        }
    }
    v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    if (ioctl(fd_, VIDIOC_STREAMON, &type) < 0) {
        throw_ioctl(VIDIOC_STREAMON, opts_.device,
                    "最常见的原因是还有缓冲没入队，或者设备已被别的进程占用");
    }
    streaming_ = true;
}

void V4l2Camera::close_all() {
    if (fd_ < 0) return;
    if (streaming_) {
        v4l2_buf_type type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        ioctl(fd_, VIDIOC_STREAMOFF, &type);
        streaming_ = false;
    }
    for (auto& b : buffers_) {
        if (b.start != nullptr) {
            ::munmap(b.start, b.length);
            b.start = nullptr;
        }
    }
    buffers_.clear();
    ::close(fd_);
    fd_ = -1;
}

V4l2Camera::Dq V4l2Camera::dequeue(std::size_t& index, std::size_t& bytes_used) {
    // 用 poll 等而不是直接阻塞 DQBUF。理由见 open_device 的注释：
    // 阻塞模式下 stop() 之后要等下一帧才能返回，摄像头没插就是永久卡死。
    pollfd p{};
    p.fd = fd_;
    p.events = POLLIN;
    const int r = ::poll(&p, 1, opts_.timeout_ms);
    if (r < 0) {
        if (errno == EINTR) return Dq::Timeout;   // 被信号打断，让调用方重试
        return Dq::Failed;
    }
    if (r == 0) {
        ++stats_.dequeue_timeouts;
        return Dq::Timeout;   // 单纯没帧，不是错误
    }

    v4l2_buffer buf{};
    buf.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
    buf.memory = V4L2_MEMORY_MMAP;
    if (ioctl(fd_, VIDIOC_DQBUF, &buf) < 0) {
        if (errno == EAGAIN) return Dq::Timeout;
        std::fprintf(stderr, "[cam] VIDIOC_DQBUF 失败: %s\n", errno_str().c_str());
        return Dq::Failed;
    }

    index = buf.index;
    bytes_used = buf.bytesused;

    // V4L2_BUF_FLAG_ERROR：驱动自己标记"这一帧有问题"（通常就是 USB 传输出错）。
    // 这种帧要么是半截的要么是重复的，直接丢掉重新入队 —— 交给解码器的话，
    // MJPG 会解出灰块（截断）或者干脆解失败，两种都不如在这里就丢。
    if ((buf.flags & V4L2_BUF_FLAG_ERROR) != 0) {
        v4l2_buffer q{};
        q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
        q.memory = V4L2_MEMORY_MMAP;
        q.index = static_cast<__u32>(index);
        ioctl(fd_, VIDIOC_QBUF, &q);
        ++stats_.decode_errors;
        return Dq::Timeout;   // 当"这次没拿到"处理，接着等下一帧
    }
    return Dq::Ok;
}

bool V4l2Camera::fill_image(const std::uint8_t* buf, std::size_t bytes_used, Image& out) {
    if (actual_.fourcc == V4L2_PIX_FMT_MJPEG || actual_.fourcc == V4L2_PIX_FMT_JPEG) {
        // ⚠️ 只给 bytesused 个字节，**不能**给缓冲长度。
        //    MJPG 的缓冲长度（sizeimage）通常比这一帧实际的 JPEG 大得多，
        //    多给的部分是上一帧的残留。libjpeg 遇到这种尾巴一般能忍，
        //    但偶尔会报 "extraneous bytes" 甚至解出垃圾 —— 正确的做法
        //    是把这一帧的真实长度告诉它。
        if (bytes_used == 0) {
            ++stats_.decode_errors;
            return false;
        }
        if (!codec_.decode(buf, bytes_used, out)) {
            ++stats_.decode_errors;
            if (stats_.decode_errors <= 3) {   // 只报前几次，别刷屏
                std::fprintf(stderr, "[cam] MJPG 解码失败: %s\n", codec_.last_error().c_str());
            }
            return false;
        }
        // 码流里的尺寸和驱动报的对不上 —— 说明 S_FMT 的账没对上，
        // 或者驱动在流中途改了分辨率。只报一次，不然每帧一行。
        if (!warned_size_mismatch_
            && (out.width != actual_.width || out.height != actual_.height)) {
            warned_size_mismatch_ = true;
            std::fprintf(stderr,
                         "[cam] [WARN] MJPG 码流里的尺寸是 %dx%d，驱动报的是 %dx%d。\n"
                         "       以码流为准，但这个不一致值得查（驱动改过格式？）。\n",
                         out.width, out.height, actual_.width, actual_.height);
        }
        if (out.width != actual_.width || out.height != actual_.height) {
            ++stats_.size_mismatches;
        }
        return true;
    }

    if (actual_.fourcc == V4L2_PIX_FMT_YUYV) {
        out.width = actual_.width;
        out.height = actual_.height;
        out.format = PixelFormat::RGB;
        out.pixels.resize(static_cast<std::size_t>(out.width)
                          * static_cast<std::size_t>(out.height) * 3U);
        // 用驱动回读的 bytesperline，不是 width*2。见 CameraFormat::bytesperline。
        yuyv_to_rgb(buf, out.width, out.height,
                    static_cast<std::size_t>(actual_.bytesperline), out.pixels.data());
        return true;
    }
    return false;
}

// YUYV -> RGB。定义成自由函数以便脱离硬件测试，见 camera.h 的说明。
void yuyv_to_rgb(const std::uint8_t* src, int width, int height, std::size_t src_stride,
                 std::uint8_t* dst) {
    // YUYV（= YUY2）：每 2 个像素 4 个字节，Y0 U Y1 V。
    // U/V 是**两个像素共用**的（4:2:2 色度抽样），所以亮度逐像素算，
    // 色度每两像素算一次 —— 写错了就是画面横着错位一个像素。
    //
    // 关于 stride：src_stride 是每行**字节数**，驱动经常把它对齐到
    // 16 或 32 的倍数，于是大于 width*2。参考实现按 width*2 逐行取，
    // 从第二行起就整体错位 —— 画面是一条条斜的。这里所有寻址都走它。
    for (int y = 0; y < height; ++y) {
        const std::uint8_t* s = src + static_cast<std::size_t>(y) * src_stride;
        std::uint8_t* d = dst + static_cast<std::size_t>(y) * width * 3U;
        int x = 0;
        for (; x + 1 < width; x += 2) {
            const int y0 = s[0];
            const int u = s[1];
            const int y1 = s[2];
            const int v = s[3];
            s += 4;

            // BT.601 视频范围（studio swing）的整数近似。用移位而不是浮点：
            // 30 fps 下 1080p 是每秒 1.6 亿次运算，浮点版本会明显吃 CPU。
            //
            // ⚠️ 关于 `c = max(y,16) - 16` 这个**只裁下界**的写法：
            //    视频范围里 Y=16 是黑、Y=235 是白，[0,16) 是"比黑还黑"。
            //    不裁的话 (y-16) 是负数，亮度项会往反方向拉 —— 暗部偏色。
            //    而 Y>235 的"超白"**故意不裁**：标准允许超白通过。
            //    这个不对称不是笔误。
            //
            //    这是和 OpenCV 逐点对拍**量出来**的结论，不是猜的：
            //      Y 不裁        -> 最大差 19，416 个点差 >1
            //      Y 只裁下界     -> 最大差  1，0 个点差 >1   ← 采用这个
            //      Y 裁到 [16,235] -> 最大差 24，992 个点差 >1
            //    数据见 tests/test_yuyv.cpp（用 cv2 的 COLOR_YUV2RGB_YUYV 做参考）。
            const int e = v - 128;
            const int f = u - 128;
            const int c0 = y0 < 16 ? 0 : y0 - 16;
            const int c1 = y1 < 16 ? 0 : y1 - 16;

            int r0 = (298 * c0 + 409 * e + 128) >> 8;
            int g0 = (298 * c0 - 100 * f - 208 * e + 128) >> 8;
            int b0 = (298 * c0 + 516 * f + 128) >> 8;
            int r1 = (298 * c1 + 409 * e + 128) >> 8;
            int g1 = (298 * c1 - 100 * f - 208 * e + 128) >> 8;
            int b1 = (298 * c1 + 516 * f + 128) >> 8;

            r0 = r0 < 0 ? 0 : (r0 > 255 ? 255 : r0);
            g0 = g0 < 0 ? 0 : (g0 > 255 ? 255 : g0);
            b0 = b0 < 0 ? 0 : (b0 > 255 ? 255 : b0);
            r1 = r1 < 0 ? 0 : (r1 > 255 ? 255 : r1);
            g1 = g1 < 0 ? 0 : (g1 > 255 ? 255 : g1);
            b1 = b1 < 0 ? 0 : (b1 > 255 ? 255 : b1);

            d[0] = static_cast<std::uint8_t>(r0);
            d[1] = static_cast<std::uint8_t>(g0);
            d[2] = static_cast<std::uint8_t>(b0);
            d[3] = static_cast<std::uint8_t>(r1);
            d[4] = static_cast<std::uint8_t>(g1);
            d[5] = static_cast<std::uint8_t>(b1);
            d += 6;
        }
        // 宽度是奇数时最后剩一个像素没有配对的色度值，用左邻的复制。
        // UVC 不会给奇数宽度，但驱动被改到奇数时不至于越界写。
        if (x < width) {
            std::uint8_t* last = d;
            if (x >= 1) {
                last[0] = d[-3];
                last[1] = d[-2];
                last[2] = d[-1];
            } else {
                last[0] = last[1] = last[2] = 0;
            }
        }
    }
}

bool V4l2Camera::next(Image& out) {
    if (stopped_ || fd_ < 0) return false;

    int consecutive_timeouts = 0;
    while (true) {
        if (stopped_) return false;

        std::size_t idx = 0, used = 0;
        const Dq r = dequeue(idx, used);
        if (r == Dq::Failed) return false;
        if (r == Dq::Timeout) {
            if (++consecutive_timeouts >= opts_.max_timeouts) {
                std::fprintf(stderr,
                             "[cam] 连续 %d 次拿不到帧（共 %.1f 秒），判定掉线。"
                             "摄像头还在吗？\n",
                             consecutive_timeouts,
                             consecutive_timeouts * opts_.timeout_ms / 1000.0);
                return false;
            }
            continue;   // 只是这会儿没帧，接着等；**不**当成结束
        }
        consecutive_timeouts = 0;

        // ⚠️ 缓冲**必须**还回去，包括解码失败和抛异常的时候。
        //    漏还一个缓冲不会立刻出事，但驱动能用的缓冲会越来越少，
        //    几次之后就没有空闲缓冲了 —— 表现为"跑几秒之后画面彻底不动了"，
        //    而且那时没有任何报错。所以用一个 RAII 守卫，任何退出路径都还。
        struct Requeue {
            int fd;
            std::size_t index;
            bool armed = true;
            ~Requeue() {
                if (!armed) return;
                v4l2_buffer q{};
                q.type = V4L2_BUF_TYPE_VIDEO_CAPTURE;
                q.memory = V4L2_MEMORY_MMAP;
                q.index = static_cast<__u32>(index);
                if (ioctl(fd, VIDIOC_QBUF, &q) < 0) {
                    std::fprintf(stderr, "[cam] 归还缓冲 %zu 失败: %s\n", index,
                                 std::strerror(errno));
                }
            }
        } guard{fd_, idx};

        // 解码/转换到**拥有型**的 Image。函数返回后这帧和驱动缓冲无关，
        // 可以安全地跨线程传给推理线程（guard 随后把缓冲还给驱动）。
        if (!fill_image(static_cast<const std::uint8_t*>(buffers_[idx].start), used, out)) {
            continue;   // guard 会把缓冲还回去，再取下一帧
        }
        ++stats_.frames;
        return true;
    }
}

void V4l2Camera::stop() { stopped_ = true; }

std::string V4l2Camera::describe() const {
    char buf[320];
    const Stats s = stats_;
    std::snprintf(buf, sizeof(buf),
                  "V4l2Camera %s : %s %dx%d @%.1f fps (%zu 缓冲) | 已取 %llu 帧，"
                  "超时 %llu，解码失败 %llu",
                  opts_.device.c_str(), actual_.pixel_format.c_str(), actual_.width,
                  actual_.height, actual_.fps(), buffers_.size(),
                  (unsigned long long)s.frames, (unsigned long long)s.dequeue_timeouts,
                  (unsigned long long)s.decode_errors);
    return buf;
}

}  // namespace apple
