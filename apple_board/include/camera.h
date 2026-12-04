#pragma once

#include <cstdint>
#include <string>
#include <vector>

#include "image.h"
#include "jpeg.h"
#include "pipeline.h"

namespace apple {

// V4L2 fourcc 的字符串形式（"MJPG" / "YUYV" / ...）。V4L2 里 fourcc 是
// 四个字符按小端拼成的 uint32，直接打印是乱码或者数字，得转一下。
std::string fourcc_to_str(std::uint32_t fourcc);
std::uint32_t fourcc_from_str(const std::string& s);

struct CameraFormat {
    int width = 0;
    int height = 0;
    std::uint32_t fourcc = 0;
    int fps_num = 0;   // 帧率是分数，30/1 就是 num=30 den=1
    int fps_den = 1;
    std::string pixel_format;  // "MJPG" / "YUYV"
    std::string description;   // 驱动给的描述文字

    // 每行**字节数**，由 G_FMT 回读得到。**不等于 width * 2**：
    // 驱动经常把它对齐到 16 或 32 的倍数。YUYV 转换必须按这个走，
    // 按 width*2 逐行取会从第二行起整体错位（画面一条条斜）。
    // MJPG 用不到（压缩流没有"行"的概念）。
    int bytesperline = 0;
    // 驱动给这幅图分配的缓冲大小。对 MJPG 来说它**大于**一帧实际的 JPEG，
    // 所以解码时必须用 DQBUF 回来的 bytesused，不能用这个。
    int sizeimage = 0;

    double fps() const { return fps_den > 0 ? double(fps_num) / double(fps_den) : 0.0; }
    std::string str() const;
};

// YUYV（= YUY2）-> RGB。每 2 个像素 4 字节：Y0 U Y1 V，U/V 两像素共用
// （4:2:2 色度抽样）。src_stride 是每行**字节数**，不是 width*2。
//
// 为什么把它从 V4l2Camera 里拎出来做成自由函数：
//   这是**纯字节运算**，和 V4L2 一点关系都没有，但藏在私有方法里就只能
//   插上摄像头才能测 —— 而这段代码在默认配置（MJPG）下**根本不会被执行**，
//   也就是说它是"平时不跑、一跑就错"的那种代码，最容易烂掉。
//   拎出来之后可以用一份 cv2 生成的参考数据在 PC 上直接对拍（见
//   tests/test_yuyv.cpp + tests/gen_yuyv_ref.py）。
void yuyv_to_rgb(const std::uint8_t* src, int width, int height, std::size_t src_stride,
                 std::uint8_t* dst);

struct CameraOptions {
    std::string device = "/dev/video0";
    int width = 1280;
    int height = 720;
    // 0 = 自动挑（优先 MJPG，其次 YUYV）。
    std::uint32_t fourcc = 0;
    int fps = 30;
    int buffer_count = 4;

    // DQBUF 等多久算超时。超时**不**立刻失败 —— 摄像头偶尔卡一下是常事，
    // 连续超时到 max_timeouts 才认定掉线。0 表示一直等（DQBUF 阻塞）。
    int timeout_ms = 1000;
    int max_timeouts = 20;

    JpegCodec::Options jpeg;
};

// USB 摄像头（UVC）采集源，MMAP + DQBUF，输出**RGB**。
//
// 为什么自己写而不是用 OpenCV：
//   板子上没有 OpenCV，而且交叉编译往 sysroot 里拖 OpenCV 会毁掉"只用十几个
//   头文件"这个前提。V4L2 是内核 uapi，头文件就是 /usr/include/linux/videodev2.h。
//
// ⚠️ 关于 UVC 的"版本问题"：**没有**。UVC 是免驱的标准协议，Linux 内核自带
//    uvcvideo 驱动，插上就有 /dev/videoN。真正会坑人的是**格式**，见下面 MJPG。
//
// 两个从参考实现（rk3588-yolo-release-v1.0/camera/v4l2_camera.cpp）带过来、
// 但**必须修掉**的缺陷：
//
//   1) **S_FMT 之后从来不回读实际格式**。驱动有权拒绝你要的分辨率并按自己的能力
//      改一个相近的（UVC 的"best-effort"行为），而 S_FMT 仍然返回成功。
//      不回读就会拿错误的宽高去解读缓冲：画面是斜的，或者干脆花屏。
//      这里 S_FMT 之后**一定**再 G_FMT 一次，用回读的值，不一致就打出来。
//
//   2) **不处理 stride（bytesperline）**。驱动给的每行字节数常常大于 width*2
//      （YUYV 要按 16 或 32 字节对齐），按 width*2 逐行取从第二行就错位。
//      这里所有像素访问都走 bytesperline，并且专门有一个测试盯这件事。
//
// ⚠️ 格式选择：**1080p 想要 30 fps 就必须用 MJPG**。
//    YUYV 是未压缩的，1920*1080*2 字节/帧 * 30 fps = 124 MB/s，USB2 的
//    实际带宽（约 35-40 MB/s）根本喂不动 —— 驱动会自己降到 5 fps 左右。
//    这不是 bug，是带宽的物理限制。MJPG 把每帧压到约 100-200 KB，随便跑。
//    所以默认请求 MJPG；要 YUYV 就得自己接受低帧率或者降分辨率。
class V4l2Camera final : public IFrameSource {
public:
    explicit V4l2Camera(CameraOptions opts);
    ~V4l2Camera() override;

    V4l2Camera(const V4l2Camera&) = delete;
    V4l2Camera& operator=(const V4l2Camera&) = delete;

    // 取一帧。**输出是拥有型的 Image（RGB）**，函数返回时驱动缓冲已经归还，
    // 调用方拿到的内存和摄像头无关，可以安全跨线程传。
    // 出错或已经 stop() 了返回 false。
    bool next(Image& out) override;
    void stop() override;
    std::string describe() const override;

    // S_FMT 之后**回读**到的真实格式。你要的和驱动给的经常不是一回事。
    const CameraFormat& actual_format() const { return actual_; }

    // 采集统计。丢帧/超时都在这儿，排查"画面卡顿"时先看这个。
    struct Stats {
        std::uint64_t frames = 0;       // 成功取到并解码的
        std::uint64_t dequeue_timeouts = 0;
        std::uint64_t decode_errors = 0;   // MJPG 坏了（截断等）
        std::uint64_t size_mismatches = 0; // 码流尺寸和驱动报的不一致
    };
    Stats stats() const { return stats_; }

    // 列出一个设备支持的格式/分辨率/帧率，不打开采集流。
    // 等价于 `v4l2-ctl --list-formats-ext`，但不依赖 v4l-utils。
    // 板子上插好摄像头先跑这个：**确认 MJPG 1080p30 真的在列表里**，
    // 别等跑起来才发现驱动只给了 YUYV 5fps。
    static std::vector<CameraFormat> enumerate(const std::string& device, std::string& err);

    // 扫 /dev/video*，挑出**能采集**的那些（很多节点是 ISP/MIPI 的元数据节点，
    // 打不开或者只能输出 metadata，不加筛选会挑到一个根本不能用的）。
    static std::vector<std::string> list_capture_devices();

private:
    void open_device();
    void configure();
    void map_buffers();
    void start_stream();
    void close_all();

    // 取一帧的结果。**超时和失败必须分开**：超时只是"这会儿还没有帧"，
    // 该接着等；失败才是"设备出问题了"，该收工。合成一个 bool 的话，
    // 摄像头偶尔卡一下就会被当成结束，流水线莫名其妙自己停了。
    enum class Dq { Ok, Timeout, Failed };

    Dq dequeue(std::size_t& index, std::size_t& bytes_used);
    // 按当前格式把一帧缓冲变成拥有型的 RGB Image。失败返回 false（已计数）。
    bool fill_image(const std::uint8_t* buf, std::size_t bytes_used, Image& out);

    CameraOptions opts_;
    CameraFormat actual_;
    JpegCodec codec_;
    Stats stats_;

    int fd_ = -1;
    bool streaming_ = false;
    bool stopped_ = false;
    bool warned_size_mismatch_ = false;

    struct Buffer {
        void* start = nullptr;
        std::size_t length = 0;
    };
    std::vector<Buffer> buffers_;
};

}  // namespace apple
