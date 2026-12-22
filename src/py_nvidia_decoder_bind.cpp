// =============================================================
// py_nvidia_decoder_bind.cpp — pybind11 模块 py_videodec：RtspDecoder 实现
//
// 类声明见 py_nvidia_decoder_bind.hpp；解码核心见 decoder.h / decoder.cpp。
// API 兼容旧 py_videodec.so：
// 产物：build/py_videodec.so（import py_videodec）
//   frame = decoder.decode_frame()   # numpy uint8 BGR (H, W, 3)，空帧返回 None
//   decoder.release()
//
// 关键：打开 RTSP 时【不设置 allowed_media_types】（默认建全部轨），
// 解决海康 openUrl 网关"单轨 PLAY 500"问题（见 docs/rtsp_play500/README.md）。
//
// 构建：见 build.sh py（链接带 nvdec/cuvid 的 FFmpeg，如 temp/ffmpeg/build/ffmpeg-nvidia）。
// =============================================================
#include "py_nvidia_decoder_bind.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

namespace {

[[noreturn]] void fail(const std::string& msg) {
    throw std::runtime_error(msg);
}

double ms_between(std::chrono::steady_clock::time_point a,
                  std::chrono::steady_clock::time_point b) {
    return std::chrono::duration<double, std::milli>(b - a).count();
}

int64_t steady_us_now() {
    return (int64_t)std::chrono::duration_cast<std::chrono::microseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

}  // namespace

RtspDecoder::RtspDecoder(const std::string& url,
                         int decoder_type,
                         int timeout_reconnect,
                         double target_fps,
                         int only_key_frame,
                         int device_id,
                         int output_width,
                         int output_height,
                         int channel_id,
                         int decode_mode,
                         int sparse_tail) {
    url_ = url;
    decoder_type_ = decoder_type;
    timeout_reconnect_ = std::max(0, timeout_reconnect);
    target_fps_ = std::max(0.0, target_fps);
    only_key_frame_ = (only_key_frame != 0);
    device_id_ = device_id;
    channel_id_ = channel_id;
    decode_mode_ = decode_mode;
    sparse_tail_ = sparse_tail;
    output_width_ = std::max(0, output_width);
    output_height_ = std::max(0, output_height);
    // 后台转换限速：默认随 target_fps（生产 decoderFps≈1，只需低频帧，避免多路
    // 全速 1080p 转 BGR 打满 CPU 导致延迟随时间爬升）；target_fps=0 时可用环境变量
    // PY_VIDEODEC_WORKER_FPS 手动限速（供探针/验证用）。注意：read_frame 仍全速排空
    // socket，只是“转 BGR/送槽”按该帧率做——最新帧槽始终接近实时且不积压。
    double env_wfps = 0.0;
    if (const char* wf = getenv("PY_VIDEODEC_WORKER_FPS")) env_wfps = atof(wf);
    worker_max_fps_ = (target_fps_ > 0.0) ? target_fps_
                     : (env_wfps > 0.0 ? env_wfps : 0.0);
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
    decoder_->set_device_id(device_id_);     // NVIDIA GPU 序号
    decoder_->set_channel_id(channel_id_);   // 保留 API；NVDEC 忽略
    decoder_->set_decode_mode(decode_mode_); // 0=全解 1=仅I/P 2=仅关键帧；<0=环境/默认
    // decode_mode=2 时开启解复用层稀疏解码：只在解复用层把关键帧及其后 tail 个
    // P 帧送进解码器，其余包直接丢弃，降低 NVDEC 负载；sparse_tail<0=自动。
    if (decode_mode_ == 2) {
        decoder_->set_target_fps(target_fps_);
        decoder_->set_keyframe_only(true, sparse_tail_);
        // 稀疏模式已由“关键帧+tail”限制解码帧数，且帧按 GOP 突发到达；
        // 若再叠加 worker 限速，会把同一突发里的第 2/3 帧也砍掉（GOP≈1s 时
        // 低于 target_fps）。故稀疏模式关闭 worker 限速，由稀疏自然帧率输出。
        worker_max_fps_ = 0.0;
    }
    decoder_->set_verbose(verbose_);
    decoder_->set_log_prefix("[py_videodec] ");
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
                "[py_videodec] 解码器=%s(%s) 分辨率=%dx%d 输出=%dx%d\n",
                decoder_->decoder_name(),
                decoder_->used_hw() ? "hard" : "soft",
                decoder_->src_width(), decoder_->src_height(),
                output_width_ > 0 ? output_width_
                                  : decoder_->src_width() & ~1,
                output_height_ > 0 ? output_height_
                                   : decoder_->src_height() & ~1);
    }

    // 启动后台解码线程：全速 read_frame/convert 并把最新帧放进“最新帧槽”，
    // 使低频取帧（decode_frame）也能拿到实时最新帧（socket 不积压、画面不滞后）。
    {
        std::lock_guard<std::mutex> lk(mtx_);
        running_ = true;
        fatal_ = false;
    }
    worker_ = std::thread(&RtspDecoder::worker_loop, this);
}

RtspDecoder::~RtspDecoder() {
    release();
}

void RtspDecoder::release() {
    {
        std::lock_guard<std::mutex> lk(mtx_);
        if (released_) return;
        released_ = true;
        running_ = false;
        fatal_ = false;
    }
    cv_.notify_all();
    // 等后台线程退出后再 close，避免与 worker 并发释放解码器。
    // 流正常时 worker 阻塞的读最多一个帧间隔即返回；断流时最多 socket 超时(5s)。
    if (worker_.joinable()) worker_.join();
    decoder_->close();
}

void RtspDecoder::worker_loop() {
    const uint8_t* data = nullptr;
    int w = 0, h = 0;
    // 转 BGR/送槽限速（worker_max_fps_>0 时生效；<=0 则每帧都转=旧行为）：
    // 用固定到期时刻（deadline）节拍。到期时刻按固定 1/fps 步进，不再从
    // “上次转换开始”累加，避免转换耗时/取帧量化逐帧把输出间隔推长。
    const bool pacing_enabled = worker_max_fps_ > 0.0;
    const auto pace_interval =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(pacing_enabled ? 1.0 / worker_max_fps_ : 0.0));
    auto next_due = std::chrono::steady_clock::now();
    bool first_paced_frame = true;   // 首个发布帧对齐到期时刻，避免首帧后紧跟补发
    const bool tracing = decoder_->trace_enabled();
    for (;;) {
        {   // 检查是否被要求退出（不持锁调用解码器）
            std::lock_guard<std::mutex> lk(mtx_);
            if (!running_) return;
        }
        if (!decoder_->opened()) {   // 断流/EOF
            if (!decoder_->is_rtsp()) {
                // 本地文件 EOF：不重连，停止 worker；decode_frame 返回 None
                std::lock_guard<std::mutex> lk(mtx_);
                if (!running_) return;
                running_ = false;
                cv_.notify_all();
                return;
            }
            if (!decoder_->reconnect()) {
                // 重连预算耗尽：通知上层抛 RuntimeError
                std::lock_guard<std::mutex> lk(mtx_);
                if (!running_) return;
                fatal_ = true;
                fatal_reason_ = "RTSP 断流且重连失败（多次尝试后仍无法恢复）";
                running_ = false;
                cv_.notify_all();
                return;
            }
            continue;
        }
        const auto loop_t0 = tracing ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
        const int r = decoder_->read_frame();   // 全速消费，socket 不积压
        if (r != 1) continue;                   // 断流：下轮重连
        const AVFrame* f = decoder_->frame();
        // 用解码核心维护的“关键包后的第一帧”标志判定关键帧（兼容不填充 key_frame 的解码器）。
        const bool frame_is_key = decoder_->last_packet_key();
        bool should = (!only_key_frame_ || frame_is_key);
        bool pacing_skip = false;
        bool pacing_late_reset = false;
        bool key_filtered = false;
        if (!should && only_key_frame_) key_filtered = true;
        // 限速：只按需转码/送槽，避免多路全速 1080p 转 BGR 打满 CPU 使
        // “最新帧”落后实时越来越远（延迟爬升）。decode_frame 取到的始终是
        // 最近一次转好的帧，落后有界（≤1/worker_max_fps_）。
        if (should && pacing_enabled) {
            const auto now = std::chrono::steady_clock::now();
            if (!first_paced_frame && now < next_due) {
                should = false;
                pacing_skip = true;
            } else if (first_paced_frame) {
                first_paced_frame = false;
                next_due = now + pace_interval;
            } else {
                next_due += pace_interval;
                if (next_due <= now) {
                    // 落后超过一个周期（如设备/系统停顿）：对齐当前时刻，避免连发补帧。
                    next_due = now + pace_interval;
                    pacing_late_reset = true;
                }
            }
        }
        bool conv_attempted = false;
        double conv_ms = -1.0;
        bool published = false;
        if (should) {
            const auto conv_t0 = tracing ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point{};
            const bool conv_ok = decoder_->convert(f, AV_PIX_FMT_BGR24,
                                                   output_width_, output_height_,
                                                   &data, nullptr, &w, &h);
            conv_attempted = true;
            if (tracing) conv_ms = ms_between(conv_t0, std::chrono::steady_clock::now());
            if (conv_ok) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    latest_bgr_.assign(data, data + (size_t)w * (size_t)h * 3u);
                    latest_w_ = w;
                    latest_h_ = h;
                    latest_publish_us_ = steady_us_now();
                    latest_seq_++;
                    cv_.notify_all();
                }
                published = true;
            }
        }
        av_frame_unref(decoder_->frame());
        if (tracing) {
            DecodeFrameExtra extra;
            extra.loop_ms = ms_between(loop_t0, std::chrono::steady_clock::now());
            if (conv_attempted) {
                extra.conv_ms = conv_ms;
                extra.conv_path = 0;   // swscale
            }
            extra.published = published;
            extra.pacing_skip = pacing_skip;
            extra.pacing_late_reset = pacing_late_reset;
            extra.key_filtered = key_filtered;
            decoder_->trace_frame_done(extra);
        }
    }
}

py::object RtspDecoder::decode_frame() {
    // 返回“最新一帧”：后台线程持续全速消费（socket 不积压），画面接近实时，
    // 低频调用也不会因读取积压旧帧而滞后。等待期间释放 GIL，多路互不阻塞。
    const auto wait_t0 = std::chrono::steady_clock::now();
    bool empty = false;
    std::vector<uint8_t> out;
    int w = 0, h = 0;
    int seq_gap = 0;
    int64_t publish_us = 0;
    {
        py::gil_scoped_release rel;   // 释放 GIL（析构时自动重获）
        std::unique_lock<std::mutex> lk(mtx_);
        if (released_) {
            empty = true;
        } else {
            while (latest_seq_ == last_returned_seq_) {
                if (!running_) {        // worker 已停（release / 重连耗尽）
                    empty = true;
                    break;
                }
                cv_.wait(lk);           // 等新帧；不占 GIL，60 路互不饿死
                if (released_) { empty = true; break; }
            }
            if (!empty) {
                const uint64_t prev_seq = last_returned_seq_;
                last_returned_seq_ = latest_seq_;
                seq_gap = (int)(latest_seq_ - prev_seq);
                publish_us = latest_publish_us_;
                w = latest_w_;
                h = latest_h_;
                out = latest_bgr_;
            }
        }
    }  // 重新获取 GIL

    if (empty) {
        bool fatal = false;
        std::string reason;
        {
            std::lock_guard<std::mutex> lk(mtx_);
            fatal = fatal_;
            reason = fatal_reason_;
        }
        if (fatal) throw std::runtime_error(reason);
        return py::none();
    }
    if (w <= 0 || h <= 0) return py::none();
    {
        const double wait_ms = ms_between(wait_t0, std::chrono::steady_clock::now());
        const double slot_age_ms = publish_us > 0
            ? (double)(steady_us_now() - publish_us) / 1000.0 : -1.0;
        decoder_->trace_consumer(seq_gap, wait_ms, slot_age_ms);
    }

    py::array_t<uint8_t> arr(
        {static_cast<py::ssize_t>(h), static_cast<py::ssize_t>(w),
         static_cast<py::ssize_t>(3)});
    std::memcpy(arr.mutable_data(), out.data(), out.size());
    return arr;
}

bool RtspDecoder::used_hw() {
    std::lock_guard<std::mutex> lk(mtx_);
    return decoder_ ? decoder_->used_hw() : false;
}

std::string RtspDecoder::decoder_name() {
    std::lock_guard<std::mutex> lk(mtx_);
    return decoder_ ? std::string(decoder_->decoder_name()) : std::string("none");
}

PYBIND11_MODULE(py_videodec, m) {
    m.doc() = "NVIDIA NVDEC 硬解码 py_videodec 实现（pybind11），沿用旧 py_videodec 模块名/API，"
              "修复海康 openUrl 单轨 PLAY 500（不限制 allowed_media_types）";
    m.attr("__version__") = "2.1.0";

    // 60 路并发时 FFmpeg 的 swscaler 等 WARNING 会刷屏；只保留 ERROR。
    av_log_set_level(AV_LOG_ERROR);

    // 预加载 numpy：pybind11 的 numpy 接口是“首次用到时才 import”的懒初始化。
    // 如果首次 import 发生在后台线程（多路并发取帧很常见），CPython 导入锁 + GIL
    // 会死锁：多个线程全卡在 numpy 导入链上，主线程也拿不到 GIL。
    // 在模块导入阶段（通常主线程）先 import 一次即可规避。
    py::module_::import("numpy");

    py::class_<RtspDecoder>(m, "RtspDecoder")
        .def(py::init([](const std::string& url,
                         int decoder_type,
                         int timeout_reconnect,
                         double target_fps,
                         int only_key_frame,
                         int device_id,
                         int output_width,
                         int output_height,
                         int channel_id,
                         int decode_mode,
                         int sparse_tail) {
                 return std::unique_ptr<RtspDecoder>(new RtspDecoder(
                     url, decoder_type, timeout_reconnect, target_fps,
                     only_key_frame, device_id, output_width, output_height,
                     channel_id, decode_mode, sparse_tail));
             }),
             py::arg("url"),
             py::arg("decoder_type") = 0,
             py::arg("timeout_reconnect") = 50,
             py::arg("target_fps") = 1.0,
             py::arg("only_key_frame") = 0,
             py::arg("device_id") = 0,
             py::arg("output_width") = 0,
             py::arg("output_height") = 0,
             py::arg("channel_id") = -1,
             py::arg("decode_mode") = -1,
             py::arg("sparse_tail") = -1)
        .def("decode_frame", &RtspDecoder::decode_frame,
             "解码下一帧，返回 BGR uint8 numpy (H,W,3)；空帧返回 None")
        .def("release", &RtspDecoder::release, "释放解码资源")
        .def("used_hw", &RtspDecoder::used_hw,
             "当前是否 NVIDIA 硬解（h264_cuvid/hevc_cuvid 等）")
        .def("decoder_name", &RtspDecoder::decoder_name,
             "当前解码器名（如 hevc_cuvid / hevc）");
}
