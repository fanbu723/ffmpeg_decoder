// =============================================================
// py_ascend_decoder_bind.cpp — pybind11 模块 py_ascend_decoder：RtspDecoder 实现
//
// 类声明见 py_ascend_decoder_bind.hpp；解码核心见 decoder.h / decoder.cpp。
// API 兼容旧 py_videodec.so：
//   frame = decoder.decode_frame()   # numpy uint8 BGR (H, W, 3)，空帧返回 None
//   decoder.release()
//
// 关键：打开 RTSP 时【不设置 allowed_media_types】（默认建全部轨），
// 解决海康 openUrl 网关"单轨 PLAY 500"问题（见 docs/rtsp_play500/README.md）。
//
// 构建：见 build.sh py（容器内，链接 /app/ffmpeg-ascend）。
// =============================================================
#include "py_ascend_decoder_bind.hpp"

#include <algorithm>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace {

[[noreturn]] void fail(const std::string& msg) {
    throw std::runtime_error(msg);
}

}  // namespace

RtspDecoder::RtspDecoder(const std::string& url,
                         int decoder_type,
                         int timeout_reconnect,
                         double target_fps,
                         int only_key_frame,
                         int device_id,
                         int output_width,
                         int output_height) {
    url_ = url;
    decoder_type_ = decoder_type;
    timeout_reconnect_ = std::max(0, timeout_reconnect);
    target_fps_ = std::max(0.0, target_fps);
    only_key_frame_ = (only_key_frame != 0);
    device_id_ = device_id;
    output_width_ = std::max(0, output_width);
    output_height_ = std::max(0, output_height);
    const char* choice = getenv("PY_VIDEODEC_DECODER");
    decoder_choice_ = choice ? std::string(choice) : "auto";
    const char* verb = getenv("PY_VIDEODEC_VERBOSE");
    verbose_ = verb && (std::string(verb) == "1" || std::string(verb) == "true");
    // 重连预算：由 timeout_reconnect 推导（50 -> 5 次，退避 1s 起封顶 5s）
    max_reconnect_ = std::max(1, timeout_reconnect_ / 10);

    // 组装共享解码核心（打开/硬解/转换/重连逻辑见 decoder.h / decoder.cpp）
    decoder_ = std::make_unique<VideoDecoder>();
    decoder_->set_transport("tcp");
    if (decoder_choice_ == "hw")
        decoder_->set_decoder_choice(DecoderChoice::Hw);
    else if (decoder_choice_ == "sw")
        decoder_->set_decoder_choice(DecoderChoice::Sw);
    else
        decoder_->set_decoder_choice(DecoderChoice::Auto);
    decoder_->set_device_id(device_id_);
    decoder_->set_verbose(verbose_);
    decoder_->set_log_prefix("[py_ascend_decoder] ");
    decoder_->set_max_reconnect(max_reconnect_);
    decoder_->set_backoff_us(1000000);

    // 构造期释放 GIL：RTSP 打开/解码器初始化可能耗时数秒，60 路并发同时
    // 构造时若持 GIL 会串行排队，导致启动极慢甚至主线程饿死。
    py::gil_scoped_release rel;
    // 初始化失败抛 RuntimeError（与旧 py_videodec 一致）
    std::string err;
    if (!decoder_->open(url_, &err)) {
        fail("InitRtspClientInstance failed, errCode=1");
    }
    if (verbose_) {
        fprintf(stderr,
                "[py_ascend_decoder] 解码器=%s(%s) 分辨率=%dx%d 输出=%dx%d\n",
                decoder_->decoder_name(),
                decoder_->used_hw() ? "hard" : "soft",
                decoder_->src_width(), decoder_->src_height(),
                output_width_ > 0 ? output_width_
                                  : decoder_->src_width() & ~1,
                output_height_ > 0 ? output_height_
                                   : decoder_->src_height() & ~1);
    }
}

RtspDecoder::~RtspDecoder() {
    release();
}

void RtspDecoder::release() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (released_) return;
    released_ = true;
    decoder_->close();
}

py::object RtspDecoder::decode_frame() {
    std::lock_guard<std::mutex> lk(mtx_);
    if (released_) return py::none();

    int w = 0, h = 0;
    const uint8_t* data = nullptr;
    bool got = false;
    std::string fatal;
    {
        py::gil_scoped_release rel;  // 解码期间释放 GIL，避免阻塞其它线程

        // 帧率节流（target_fps > 0）
        if (target_fps_ > 0.0) {
            const int64_t interval_us = (int64_t)(1000000.0 / target_fps_);
            if (last_frame_time_us_ > 0) {
                int64_t wait = interval_us -
                               (av_gettime() - last_frame_time_us_);
                if (wait > 0) av_usleep(wait);
            }
        }

        while (true) {
            if (!decoder_->opened()) {  // 未打开/已断开 -> 重连
                if (!decoder_->reconnect()) {
                    fatal = "RTSP 断流且重连失败（多次尝试后仍无法恢复）";
                    break;
                }
                continue;
            }
            int r = decoder_->read_frame();
            if (r == 1) {
                const AVFrame* f = decoder_->frame();
                const bool use = !only_key_frame_ || f->key_frame;
                if (use && decoder_->convert(f, AV_PIX_FMT_BGR24,
                                             output_width_, output_height_,
                                             &data, nullptr, &w, &h)) {
                    got = true;
                    last_frame_time_us_ = av_gettime();
                }
                av_frame_unref(decoder_->frame());  // 必须释放引用，否则长跑内存泄漏
                if (got) break;
            } else {
                // 读失败 = 流断开：read_frame 已释放资源，下轮循环走重连
                continue;
            }
        }
    }  // 重新获取 GIL

    if (!fatal.empty()) {
        throw std::runtime_error(fatal);
    }
    if (!got || !data) return py::none();

    py::array_t<uint8_t> arr(
        {static_cast<py::ssize_t>(h), static_cast<py::ssize_t>(w),
         static_cast<py::ssize_t>(3)});
    std::memcpy(arr.mutable_data(), data, (size_t)w * (size_t)h * 3u);
    return arr;
}

PYBIND11_MODULE(py_ascend_decoder, m) {
    m.doc() = "昇腾硬解码 py_ascend_decoder 实现（pybind11），替代旧 py_videodec，"
              "修复海康 openUrl 单轨 PLAY 500（不限制 allowed_media_types）";
    m.attr("__version__") = "2.1.0";

    // 60 路并发时 FFmpeg 的 swscaler 等 WARNING 会刷屏；只保留 ERROR。
    av_log_set_level(AV_LOG_ERROR);

    py::class_<RtspDecoder>(m, "RtspDecoder")
        .def(py::init([](const std::string& url,
                         int decoder_type,
                         int timeout_reconnect,
                         double target_fps,
                         int only_key_frame,
                         int device_id,
                         int output_width,
                         int output_height) {
                 return std::unique_ptr<RtspDecoder>(new RtspDecoder(
                     url, decoder_type, timeout_reconnect, target_fps,
                     only_key_frame, device_id, output_width, output_height));
             }),
             py::arg("url"),
             py::arg("decoder_type") = 0,
             py::arg("timeout_reconnect") = 50,
             py::arg("target_fps") = 1.0,
             py::arg("only_key_frame") = 0,
             py::arg("device_id") = 0,
             py::arg("output_width") = 0,
             py::arg("output_height") = 0)
        .def("decode_frame", &RtspDecoder::decode_frame,
             "解码下一帧，返回 BGR uint8 numpy (H,W,3)；空帧返回 None")
        .def("release", &RtspDecoder::release, "释放解码资源");
}
