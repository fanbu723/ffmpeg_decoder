// =============================================================
// py_sophon_decoder_bind.cpp — pybind11 模块 py_sophon_decoder：RtspDecoder 实现
//
// 类声明见 py_sophon_decoder_bind.hpp；解码核心见 decoder.h / decoder.cpp。
// API 兼容旧 py_videodec.so：
//   frame = decoder.decode_frame()   # numpy uint8 BGR (H, W, 3)，空帧返回 None
//   decoder.release()
//
// 硬件解码：Sophon VPU（h264_bm / hevc_bm），输出 NV12，由 swscale 转 BGR24。
// 注：bm 硬解把 AVFrame.key_frame 全置 1，关键帧过滤依赖解码核心维护的
//     last_packet_key()（pict_type==I）。
//
// 关键：打开 RTSP 时【不设置 allowed_media_types】（默认建全部轨），
// 解决海康 openUrl 网关"单轨 PLAY 500"问题（见 docs/rtsp_play500/README.md）。
//
// 构建：见 build.sh py。
// =============================================================
#include "py_sophon_decoder_bind.hpp"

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
    decoder_->set_channel_id(channel_id_);   // bm core_idx（>=0 时生效）
    decoder_->set_decode_mode(decode_mode_); // 0=全解 1=仅I/P 2=仅关键帧；<0=环境/默认
    // decode_mode=2 时开启稀疏；sparse_tail>=0 显式值，<0 自动（按 target_fps×GOP）
    if (decode_mode_ == 2) {
        decoder_->set_target_fps(target_fps_);
        decoder_->set_keyframe_only(true, sparse_tail_);
    }
    decoder_->set_verbose(verbose_);
    decoder_->set_log_prefix("[py_sophon_decoder] ");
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
    // deadline 限速（包括稀疏模式）：稳定交付 target_fps，避免稀疏模式关键帧
    // 到达 2~3fps 时超出目标帧率多转（每帧 63ms/1080p，32 路约省一半 CPU）。
    // 实测端到端延迟与不限速基本一致（3228ms vs 3280ms），且抖动更小；
    // 保留 PY_VIDEODEC_PACE_SPARSE=0 作为回退开关（稀疏模式不限速）。
    if (decoder_->keyframe_only()) {
        const char* pace = getenv("PY_VIDEODEC_PACE_SPARSE");
        if (pace && (std::string(pace) == "0" || std::string(pace) == "false"))
            worker_max_fps_ = 0.0;
    }
    if (verbose_) {
        fprintf(stderr,
                "[py_sophon_decoder] 解码器=%s(%s) 分辨率=%dx%d 输出=%dx%d\n",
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
    // deadline 调度：首个新帧立即转换，之后每 1/worker_max_fps_ 最多一轮；
    // 用绝对截止时间避免“固定间隔比较 + 帧到达相位”造成的交付抖动/腰斩。
    const double period = (worker_max_fps_ > 0.0) ? (1.0 / worker_max_fps_) : 0.0;
    const auto period_dur = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(period));
    auto next_deadline = std::chrono::steady_clock::now();
    std::vector<uint8_t> work_buf;   // worker 私有转换缓冲（从池里租用）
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
            // 重连后分辨率可能变化，下次转换按新尺寸重新租缓冲
            next_deadline = std::chrono::steady_clock::now();
            continue;
        }
        const int r = decoder_->read_frame();   // 全速消费，socket 不积压
        if (r != 1) continue;                   // 断流：下轮重连
        const AVFrame* f = decoder_->frame();
        // 关键帧过滤：bm 硬解把 AVFrame.key_frame 全置 1、不可用；统一用解码核心
        // 维护的“关键帧”标志（bm 按 pict_type==I，软解按关键包锚定）。
        const bool frame_is_key = decoder_->last_packet_key();
        bool should = (!only_key_frame_ || frame_is_key);
        // deadline 限速：只按需转码/送槽，避免多路全速 1080p 转 BGR 打满 CPU，
        // 也避免稀疏模式（关键帧到达 2~3fps）超出目标帧率多转。
        if (should && period > 0.0) {
            const auto now = std::chrono::steady_clock::now();
            if (now < next_deadline) {
                should = false;
            } else {
                next_deadline += period_dur;
                // 落后超过一个周期（断流/长时间阻塞）：重新对齐，避免突发补帧
                if (next_deadline < now) next_deadline = now + period_dur;
            }
        }
        if (should) {
            // 按目标输出尺寸从池里租一块缓冲（与解码核心对齐 32 字节计算大小）
            const size_t need = decoder_->converted_buffer_size(
                AV_PIX_FMT_BGR24, output_width_, output_height_);
            if (need == 0) {
                av_frame_unref(decoder_->frame());
                continue;
            }
            if (work_buf.size() < need) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    if (!free_bufs_.empty()) {
                        work_buf.swap(free_bufs_.back());
                        free_bufs_.pop_back();
                    }
                }
                if (work_buf.size() < need) work_buf.resize(need);   // 池中无合适块
            }
            int ls = 0, w = 0, h = 0;
            if (decoder_->convert_into(f, AV_PIX_FMT_BGR24, output_width_,
                                       output_height_, work_buf.data(), &ls, &w, &h)) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    // 槽与 worker 私有缓冲 O(1) 交换（不拷 6MB）
                    latest_bgr_.swap(work_buf);
                    latest_w_ = w;
                    latest_h_ = h;
                    latest_linesize_ = ls;
                    latest_seq_++;
                    cv_.notify_all();
                }
                // 换回来的旧槽内容（可能为空）下次循环继续利用；
                // 若尺寸不匹配，下轮会重新 resize。
            }
        }
        av_frame_unref(decoder_->frame());
    }
}

py::object RtspDecoder::decode_frame() {
    // 返回“最新一帧”：后台线程持续全速消费（socket 不积压），画面接近实时，
    // 低频调用也不会因读取积压旧帧而滞后。等待期间释放 GIL，多路互不阻塞。
    bool empty = false;
    std::vector<uint8_t> out;   // 先从槽 swap 出来，避免锁内拷 6MB
    int w = 0, h = 0, ls = 0;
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
                last_returned_seq_ = latest_seq_;
                w = latest_w_;
                h = latest_h_;
                ls = latest_linesize_;
                out.swap(latest_bgr_);   // O(1)
                if (out.empty()) empty = true;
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
    const size_t row = (size_t)w * 3u;
    const size_t need = row * (size_t)h;
    if (ls <= 0 || (size_t)ls < row || out.size() < (size_t)ls * (size_t)(h - 1) + row)
        return py::none();

    py::array_t<uint8_t> arr(
        {static_cast<py::ssize_t>(h), static_cast<py::ssize_t>(w),
         static_cast<py::ssize_t>(3)});
    uint8_t* dst = arr.mutable_data();
    {
        // 拷贝 1080p BGR 约 6MB：不占 GIL，多路取帧不互相阻塞。
        // linesize 可能大于 w*3（宽非 32 倍数），需按行拷成紧凑 numpy。
        py::gil_scoped_release rel;
        if ((size_t)ls == row) {
            std::memcpy(dst, out.data(), need);
        } else {
            for (int y = 0; y < h; ++y)
                std::memcpy(dst + (size_t)y * row,
                            out.data() + (size_t)y * (size_t)ls, row);
        }
        std::lock_guard<std::mutex> lk(mtx_);
        // 归还缓冲到池（限 1 块：latest + worker 工作缓冲 + 消费者各一块，
        // 多余块直接释放，避免消费者慢时内存持续上涨）。
        if (!out.empty() && free_bufs_.empty())
            free_bufs_.push_back(std::move(out));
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

PYBIND11_MODULE(py_sophon_decoder, m) {
    m.doc() = "Sophon bm 硬解码 py_sophon_decoder 实现（pybind11），替代旧 py_videodec，"
              "修复海康 openUrl 单轨 PLAY 500（不限制 allowed_media_types）";
    m.attr("__version__") = "2.1.0-sophon";

    // 60 路并发时 FFmpeg 的 swscaler 等 WARNING 会刷屏；只保留 ERROR。
    av_log_set_level(AV_LOG_ERROR);

    // 预加载 numpy：pybind11 的 numpy 接口是“首次用到时才 import”的懒初始化。
    // 如果首次 import 发生在后台线程里（多路并发构造/取帧时很常见），CPython 的
    // 导入锁 + GIL 会死锁：多个线程全卡在 numpy/core/multiarray.py 的导入链上，
    // 主线程也拿不到 GIL。在模块导入（通常主线程）时先 import 一次即可规避。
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
             "当前是否 bm 硬解（h264_bm/hevc_bm）")
        .def("decoder_name", &RtspDecoder::decoder_name,
             "当前解码器名（如 hevc_bm / hevc）");
}
