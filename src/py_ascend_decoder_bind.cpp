// =============================================================
// py_ascend_decoder_bind.cpp — pybind11 模块 py_videodec：RtspDecoder 实现
//
// 类声明见 py_ascend_decoder_bind.hpp；解码核心见 decoder.h / decoder.cpp。
// API 兼容旧 py_videodec.so：
// 产物：build/py_videodec.so（import py_videodec）
//   frame = decoder.decode_frame()   # numpy uint8 BGR (H, W, 3)，空帧返回 None
//   decoder.release()
//
// 关键：打开 RTSP 时【不设置 allowed_media_types】（默认建全部轨），
// 解决海康 openUrl 网关"单轨 PLAY 500"问题（见 docs/rtsp_play500/README.md）。
//
// 构建：见 build.sh py（容器内，需 CANN/VisionSDK）。
// =============================================================
#include "py_ascend_decoder_bind.hpp"

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>

#ifdef PY_VIDEODEC_HAVE_OPENCV
#include <opencv2/core.hpp>
#include <opencv2/imgproc.hpp>
#endif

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

#ifdef PY_VIDEODEC_HAVE_OPENCV
bool opencv_disabled() {
    const char* v = getenv("PY_VIDEODEC_OPENCV");
    return v && (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 ||
                 strcmp(v, "off") == 0);
}

void init_opencv_threads() {
    static std::once_flag once;
    std::call_once(once, []() {
        int threads = 1;   // 默认单线程：多路/多进程并发时避免每个进程 64 线程过订阅
        if (const char* s = getenv("PY_VIDEODEC_OPENCV_THREADS")) {
            const int v = atoi(s);
            if (v > 0) threads = v;
        }
        cv::setNumThreads(threads);
    });
}

// 仅处理与 swscale 输出尺寸相同的连续 NV12 → BGR24；其余格式/尺寸返回 false 走
// VideoDecoder::convert_into() 的 swscale 路径。
bool convert_bgr_opencv(const AVFrame* f, int req_w, int req_h,
                        std::vector<uint8_t>& dst, int* out_w, int* out_h) {
    if (!f || opencv_disabled() || f->format != AV_PIX_FMT_NV12) return false;
    int dst_w = req_w > 0 ? req_w : (f->width & ~1);
    int dst_h = req_h > 0 ? req_h : (f->height & ~1);
    if (dst_w <= 0) dst_w = f->width & ~1;
    if (dst_h <= 0) dst_h = f->height & ~1;
    if (dst_w <= 0 || dst_h <= 0) return false;
    if (dst_w != f->width || dst_h != f->height) return false;
    if ((f->width & 1) || (f->height & 1)) return false;
    const int ls = f->linesize[0];
    if (ls < f->width || f->linesize[1] != ls) return false;
    if (!f->data[0] || !f->data[1]) return false;
    if (f->data[1] != f->data[0] + (size_t)ls * (size_t)f->height) return false;

    init_opencv_threads();
    const size_t bytes = (size_t)dst_w * (size_t)dst_h * 3u;
    if (dst.size() < bytes) dst.resize(bytes);
    cv::Mat nv12(f->height * 3 / 2, f->width, CV_8UC1,
                 const_cast<uint8_t*>(f->data[0]), (size_t)ls);
    cv::Mat bgr(dst_h, dst_w, CV_8UC3, dst.data());
    cv::cvtColor(nv12, bgr, cv::COLOR_YUV2BGR_NV12);
    if (out_w) *out_w = dst_w;
    if (out_h) *out_h = dst_h;
    return true;
}
#endif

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
    // 后台转换限速：默认随 target_fps（生产 decoderFps≈1，只需低频帧，避免 46 路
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
    decoder_->set_device_id(device_id_);
    decoder_->set_channel_id(channel_id_);   // <0 时不设（自动分配空闲通道）；多路可给每路不同值
    decoder_->set_decode_mode(decode_mode_); // 0=全解 1=仅I/P 2=仅关键帧；<0=环境/默认
    // 可选输出尺寸：满足 VDEC 对齐时由硬件 resize 直接输出，减少 D2H 字节；
    // 不满足对齐时自动退回原分辨率 + swscale（与旧行为一致）。
    decoder_->set_output_size(output_width_, output_height_);
    // decode_mode=2 时开启解复用层稀疏解码。VisionSDK VDEC 固定 IPB、忽略 skip_frame，
    // 纯靠 skip_frame 对硬解无效；稀疏解码真正降低 VDEC 负载。sparse_tail<0=自动。
    if (decode_mode_ == 2) {
        decoder_->set_target_fps(target_fps_);
        decoder_->set_keyframe_only(true, sparse_tail_);
        // 稀疏模式已由“关键帧+tail”限制解码帧数，且帧按 GOP 突发到达；
        // 若再叠加 worker 限速，会把同一突发里的第 2/3 帧也砍掉（实测
        // GOP≈1s 时低于 target_fps，仅 ~1fps）。故稀疏模式关闭 worker 限速，
        // 由稀疏自然帧率（≈ceil(target_fps×GOP)+1 每 GOP）输出。
        worker_max_fps_ = 0.0;
    } else if (target_fps_ > 0.0 && !only_key_frame_) {
        // OPT-115：硬解路径在 D2H 前按 target_fps 选帧（need_display=false 不
        // 回传），避免低频业务仍搬运全部帧；软解路径继续由 worker 限速。
        decoder_->set_display_fps(target_fps_);
        core_display_fps_ = true;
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
    // 转 BGR/送槽限速（worker_max_fps_>0 时生效；<=0 则每帧都转=旧行为）：
    // 用固定到期时刻（deadline）节拍。到期时刻按固定 1/fps 步进，不再从
    // “上次转换开始”累加，避免转换耗时/取帧量化逐帧把输出间隔推长。
    const auto pace_interval =
        std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(worker_max_fps_ > 0.0 ? 1.0 / worker_max_fps_ : 0.0));
    auto next_due = std::chrono::steady_clock::now();
    bool first_paced_frame = true;   // 首个发布帧对齐到期时刻，避免首帧后紧跟补发
    const bool tracing = decoder_->trace_enabled();
    for (;;) {
        {   // 检查是否被要求退出（不持锁调用解码器）
            std::lock_guard<std::mutex> lk(mtx_);
            if (!running_) return;
        }
        if (!decoder_->opened()) {   // 断流 -> 重连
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
        // VisionSDK VDEC 路径不设置 AVFrame.key_frame，改用解码核心维护的“关键包后的第一帧”标志。
        const bool frame_is_key = decoder_->last_packet_key();
        bool should = (!only_key_frame_ || frame_is_key);
        bool pacing_skip = false;
        bool pacing_late_reset = false;
        bool key_filtered = false;
        if (!should && only_key_frame_) key_filtered = true;
        // 限速：只按需转码/送槽，避免多路全速 1080p 转 BGR 打满 CPU 使
        // “最新帧”落后实时越来越远（延迟爬升）。decode_frame 取到的始终是
        // 最近一次转好的帧，落后有界（≤1/worker_max_fps_）。
        // 硬解路径若已由解码核心在 D2H 前按 target_fps 选帧，则不再双重限速，
        // 否则两套节拍叠加会在 jitter 下把帧砍成 ~target/2。
        const bool core_handles_fps = core_display_fps_ && decoder_->used_hw();
        const bool pacing_enabled = worker_max_fps_ > 0.0 && !core_handles_fps;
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
            int ow = 0, oh = 0;
            const auto conv_t0 = tracing ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point{};
            const bool conv_ok = [&]() -> bool {
#ifdef PY_VIDEODEC_HAVE_OPENCV
                if (convert_bgr_opencv(f, output_width_, output_height_,
                                       pending_bgr_, &ow, &oh)) {
                    return true;
                }
#endif
                return decoder_->convert_into(
                    f, AV_PIX_FMT_BGR24, output_width_, output_height_,
                    pending_bgr_, nullptr, &ow, &oh);
            }();
            conv_attempted = true;
            if (tracing) conv_ms = ms_between(conv_t0, std::chrono::steady_clock::now());
            if (conv_ok && ow > 0 && oh > 0 &&
                pending_bgr_.size() >= (size_t)ow * (size_t)oh * 3u) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    // 交换指针/容量，不整帧拷贝：pending_bgr_ 接收上一帧 latest 缓冲，
                    // 下一帧 convert_into() 继续复用它的容量。
                    latest_bgr_.swap(pending_bgr_);
                    latest_w_ = ow;
                    latest_h_ = oh;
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
    // 低频调用也不会因读取积压旧帧而滞后。
    // 槽位采用 swap + 直接 memcpy 到 numpy：避免旧实现的 latest_bgr_ 二次整帧拷贝。
    // 三段式：整帧 memcpy 全程不持 GIL（否则多路 Python 线程互相卡死），
    // 持锁只做元数据校验与拷贝，不把 numpy 分配夹在锁内。
    const auto wait_t0 = std::chrono::steady_clock::now();
    bool empty = false;
    py::array_t<uint8_t> arr;
    int w = 0, h = 0;
    int seq_gap = 0;
    int64_t publish_us = 0;
    for (;;) {
        // 1) 释放 GIL 等新帧，并取当前槽尺寸（供下一步分配 numpy 数组）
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
            }
            if (!empty) {
                w = latest_w_;
                h = latest_h_;
            }
        }  // 重新获取 GIL
        if (empty) break;
        if (w <= 0 || h <= 0) { empty = true; break; }
        const size_t bytes = (size_t)w * (size_t)h * 3u;

        // 2) 持 GIL 分配输出数组（不持锁）
        arr = py::array_t<uint8_t>(
            {static_cast<py::ssize_t>(h), static_cast<py::ssize_t>(w),
             static_cast<py::ssize_t>(3)});

        // 3) 释放 GIL 整帧拷贝：不占 GIL，也让 worker 发布不必等 Python 侧
        bool copied = false;
        {
            py::gil_scoped_release rel;
            std::lock_guard<std::mutex> lk(mtx_);
            if (released_) {
                empty = true;
            } else if (latest_seq_ != last_returned_seq_ &&
                       latest_w_ == w && latest_h_ == h) {
                if (latest_bgr_.size() < bytes) {
                    empty = true;           // 槽数据不完整，按旧行为不下发
                } else {
                    const uint64_t prev_seq = last_returned_seq_;
                    last_returned_seq_ = latest_seq_;
                    seq_gap = (int)(latest_seq_ - prev_seq);
                    publish_us = latest_publish_us_;
                    std::memcpy(arr.mutable_data(), latest_bgr_.data(), bytes);
                    copied = true;
                }
            }
            // 其余情况（并发消费者抢先取走 / 尺寸在两步之间变化）重试：
            // 回到第 1 步重新取尺寸，不会丢帧也不会忙等（等帧条件仍生效）。
        }
        if (empty || copied) break;
    }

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
    {
        const double wait_ms = ms_between(wait_t0, std::chrono::steady_clock::now());
        const double slot_age_ms = publish_us > 0
            ? (double)(steady_us_now() - publish_us) / 1000.0 : -1.0;
        decoder_->trace_consumer(seq_gap, wait_ms, slot_age_ms);
    }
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
    m.doc() = "昇腾硬解码 py_videodec 实现（pybind11），沿用旧 py_videodec 模块名/API，"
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
             "当前是否昇腾硬解（h264_visionsdk/h265_visionsdk）")
        .def("decoder_name", &RtspDecoder::decoder_name,
             "当前解码器名（如 h265_visionsdk / hevc）");
}
