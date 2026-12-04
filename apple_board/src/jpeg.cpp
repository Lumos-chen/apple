#include "jpeg.h"

#include <csetjmp>
#include <cstdio>
#include <cstdlib>
#include <cstring>

extern "C" {
#include <jpeglib.h>
// jerror.h 必须**单独**包含。jpeglib.h 里那句 `#include "jerror.h"` 是包在
// `#ifdef JPEG_INTERNALS` 里的（jpeglib.h 第 1116-1124 行），而 JPEG_INTERNALS
// 是给库内部用的，应用定义它会把私有结构体全拖进来。所以下载码（JWRN_JPEG_EOF）
// 只能自己 `#include <jerror.h>` 拿 —— jerror.h 开头就写了它就是给应用用的。
// 这也是交叉编译 sysroot 里必须带上 jerror.h 的原因。
#include <jerror.h>
}

namespace apple {
namespace {

// libjpeg 的错误处理是 **longjmp 式**的：内部出错时调 error_exit()，正常
// 情况下那个函数直接 exit() 掉整个进程。摄像头偶尔吐一帧坏 MJPG 是常态，
// 不能让它把 30 fps 的流水线带走。所以必须挂自己的 error_mgr 把控制权抢回来。
struct ErrorMgr {
    jpeg_error_mgr pub;  // **必须放第一个**：libjpeg 手里只有 jpeg_error_mgr*，
                         // 靠"结构体首地址相同"强转回 ErrorMgr。挪了位置就崩。
    std::jmp_buf jump;
    char msg[JMSG_LENGTH_MAX];
    int eof_warning = 0;  // 见 on_emit
};

void on_error(j_common_ptr cinfo) {
    auto* e = reinterpret_cast<ErrorMgr*>(cinfo->err);
    e->msg[0] = '\0';
    (*cinfo->err->format_message)(cinfo, e->msg);
    std::longjmp(e->jump, 1);
}

// 默认的 emit_message 会把 warning 刷到 stderr。分辨率不是 8 的倍数、
// 或者码流尾部带填充时 libjpeg 每帧都报，30 fps 下能把终端刷爆、
// 也会把流水线自己的统计行淹掉。所以这里**不打印**。
//
// 但"不打印"不等于"不当回事"。**必须**挑出 JWRN_JPEG_EOF
// （"Premature end of JPEG file"）单独处理：
//   码流被截断时 libjpeg **不报错**，它只是发一个 warning，然后把缺的那部分
//   全部填成灰色，正常返回。也就是说帧"解成功"了，但画面下半截是灰块。
//   摄像头在 MJPEG 尾包被丢弃、或 USB 丢包时就是这个样子。
//   实测确认过：喂一个截掉 2/3 的码流，不加这个判断的话 decode() 返回 true。
//   所以截断必须当失败 —— 宁可丢这一帧，也不能把灰块当画面推出去。
//
// 其余 warning 是良性的（JWRN_EXTRANEOUS_DATA = 段后有多余字节，
// 摄像头在 MJPEG 尾上补对齐字节时很常见）。那些也当失败的话会变成
// "每帧都丢"，比不判还糟。所以只认这一个。
void on_emit(j_common_ptr cinfo, int msg_level) {
    if (msg_level >= 0) return;   // >= 0 是 trace/调试级输出，不是 warning
    auto* e = reinterpret_cast<ErrorMgr*>(cinfo->err);
    if (cinfo->err->msg_code == JWRN_JPEG_EOF) {
        e->eof_warning = 1;
    }
}

}  // namespace

bool JpegCodec::probe(const std::uint8_t* data, std::size_t size, int& w, int& h,
                      int& components) {
    err_.clear();
    w = h = components = 0;
    if (data == nullptr || size == 0) {
        err_ = "空的 JPEG";
        return false;
    }

    jpeg_decompress_struct cinfo{};
    ErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = on_error;
    jerr.pub.emit_message = on_emit;
    jerr.msg[0] = '\0';

    if (setjmp(jerr.jump) != 0) {
        // longjmp 跳过了所有析构，cleanup 得自己写。这里只有一个对象要毁。
        jpeg_destroy_decompress(&cinfo);
        err_ = jerr.msg[0] ? jerr.msg : "libjpeg 报错（无消息）";
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    // read_header 只解析到 SOF，不解 DCT —— 所以"只看头"确实不付解码代价。
    jpeg_read_header(&cinfo, TRUE);
    w = static_cast<int>(cinfo.image_width);
    h = static_cast<int>(cinfo.image_height);
    components = cinfo.num_components;  // 码流里的分量数（1=灰度, 3=YUV/YCC）

    jpeg_destroy_decompress(&cinfo);
    return true;
}

bool JpegCodec::decode(const std::uint8_t* data, std::size_t size, Image& out) {
    err_.clear();
    if (data == nullptr || size == 0) {
        err_ = "空的 JPEG";
        return false;
    }

    jpeg_decompress_struct cinfo{};
    ErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = on_error;
    jerr.pub.emit_message = on_emit;
    jerr.msg[0] = '\0';

    if (setjmp(jerr.jump) != 0) {
        jpeg_destroy_decompress(&cinfo);
        err_ = jerr.msg[0] ? jerr.msg : "libjpeg 报错（无消息）";
        return false;
    }

    jpeg_create_decompress(&cinfo);
    jpeg_mem_src(&cinfo, data, static_cast<unsigned long>(size));
    jpeg_read_header(&cinfo, TRUE);

    // JCS_RGB：libjpeg 内部做 YCbCr->RGB，直接吐 RGB。
    //
    // 为什么不用 JCS_EXT_BGR 少一次交换：那是 libjpeg-turbo 的**扩展**，
    // 标准 libjpeg 没有，会把代码绑死在某一个实现上。而这里本来就不需要
    // 交换 —— 流水线的 letterbox(output_format=RGB) 要的就是 RGB，
    // 摄像头给 RGB 正好一路零转换（见 jpeg.h 的说明）。
    cinfo.out_color_space = JCS_RGB;
    cinfo.dct_method = opts_.fast_dct ? JDCT_FASTEST : JDCT_ISLOW;
    jpeg_start_decompress(&cinfo);

    const int w = static_cast<int>(cinfo.output_width);
    const int h = static_cast<int>(cinfo.output_height);
    if (w <= 0 || h <= 0) {
        jpeg_destroy_decompress(&cinfo);
        err_ = "JPEG 解出来尺寸是 0";
        return false;
    }
    // out_color_space 设成 JCS_RGB 之后 output_components 一定是 3，
    // 哪怕源是灰度图（libjpeg 会补成三通道）。这里断言一下，免得哪天真
    // 变了却在下面按 3 通道写而没人发现。
    if (cinfo.output_components != 3) {
        jpeg_destroy_decompress(&cinfo);
        err_ = "JPEG 输出分量数不是 3（是 "
             + std::to_string(cinfo.output_components) + "）";
        return false;
    }

    out.width = w;
    out.height = h;
    out.format = PixelFormat::RGB;
    out.pixels.resize(static_cast<std::size_t>(w) * static_cast<std::size_t>(h) * 3U);

    while (cinfo.output_scanline < cinfo.output_height) {
        JSAMPROW row = reinterpret_cast<JSAMPROW>(
            out.pixels.data() + static_cast<std::size_t>(cinfo.output_scanline) * w * 3U);
        jpeg_read_scanlines(&cinfo, &row, 1);
    }

    jpeg_finish_decompress(&cinfo);

    // 截断的码流是在**这里**才判为失败的 —— 上面那几步都不会报错，
    // 缺的部分已经被 libjpeg 填成灰了（见 on_emit 的说明）。
    // 放在 finish 之后：finish 自己也可能触发这个 warning。
    if (jerr.eof_warning) {
        jpeg_destroy_decompress(&cinfo);
        err_ = "码流被截断（Premature end of JPEG file）：下半部分是灰块，丢掉";
        return false;
    }

    jpeg_destroy_decompress(&cinfo);
    return true;
}

bool JpegCodec::encode(const ImageView& src, std::vector<std::uint8_t>& out) {
    err_.clear();
    out.clear();
    if (src.empty()) {
        err_ = "要编码的图是空的";
        return false;
    }
    if (src.format != PixelFormat::RGB) {
        err_ = "JpegCodec::encode 只吃 RGB（现在给的是非 RGB）";
        return false;
    }

    // 这个结构定义在 setjmp **之前**，而且取过地址（&eb.p 传给了 libjpeg）。
    // 取过地址的局部变量必须落在内存里，不会被优化进寄存器 —— 所以
    // longjmp 之后 eb.p 仍然可读，错误路径上能把它 free 掉，不会每帧泄漏。
    // （普通局部变量在 longjmp 之后的值是未定义的，这个区别很重要。）
    struct EncBuf {
        unsigned char* p = nullptr;
        unsigned long n = 0;
    } eb;

    jpeg_compress_struct cinfo{};
    ErrorMgr jerr{};
    cinfo.err = jpeg_std_error(&jerr.pub);
    jerr.pub.error_exit = on_error;
    jerr.pub.emit_message = on_emit;
    jerr.msg[0] = '\0';

    if (setjmp(jerr.jump) != 0) {
        if (eb.p != nullptr) std::free(eb.p);
        jpeg_destroy_compress(&cinfo);
        err_ = jerr.msg[0] ? jerr.msg : "libjpeg 报错（无消息）";
        return false;
    }

    jpeg_create_compress(&cinfo);
    jpeg_mem_dest(&cinfo, &eb.p, &eb.n);

    cinfo.image_width = static_cast<JDIMENSION>(src.width);
    cinfo.image_height = static_cast<JDIMENSION>(src.height);
    cinfo.input_components = 3;
    cinfo.in_color_space = JCS_RGB;
    jpeg_set_defaults(&cinfo);
    jpeg_set_quality(&cinfo, opts_.quality, TRUE);

    // 摄像头给的 stride 可能带 padding（V4L2 的 bytesperline），
    // 而 libjpeg 只认紧凑行 —— 所以按 src.row(y) 逐行进，不能整块 memcpy。
    jpeg_start_compress(&cinfo, TRUE);
    while (cinfo.next_scanline < cinfo.image_height) {
        JSAMPROW row = reinterpret_cast<JSAMPROW>(
            const_cast<std::uint8_t*>(src.row(static_cast<int>(cinfo.next_scanline))));
        jpeg_write_scanlines(&cinfo, &row, 1);
    }
    jpeg_finish_compress(&cinfo);

    out.assign(eb.p, eb.p + eb.n);
    std::free(eb.p);
    jpeg_destroy_compress(&cinfo);
    return true;
}

}  // namespace apple
