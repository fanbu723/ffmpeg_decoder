// =============================================================
// py_sophon_decoder_bind.cpp — pybind11 模块 py_videodec：RtspDecoder 实现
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
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <stdexcept>
#include <string>
#include <utility>
#include <vector>

#if defined(__linux__)
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <sys/syscall.h>
#include <unistd.h>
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

constexpr double kPhaseGoldenRatio = 0.6180339887498949;

bool env_truthy(const char* name) {
    const char* v = getenv(name);
    if (!v) return false;
    return strcmp(v, "1") == 0 || strcmp(v, "true") == 0 ||
           strcmp(v, "TRUE") == 0;
}

bool env_falsy(const char* name) {
    const char* v = getenv(name);
    if (!v) return false;
    return strcmp(v, "0") == 0 || strcmp(v, "false") == 0 ||
           strcmp(v, "FALSE") == 0;
}

// decode_frame 零拷贝返回的缓冲所有权：Python 数组释放时把 vector 放回共享池。
struct OwnedFrameBuffer {
    std::shared_ptr<FrameBufferPool> pool;
    std::vector<uint8_t> buf;
};

void release_owned_frame_buffer(void* p) {
    auto* owned = static_cast<OwnedFrameBuffer*>(p);
    if (owned->pool) {
        std::lock_guard<std::mutex> lk(owned->pool->mutex);
        if (owned->pool->free_bufs.empty())
            owned->pool->free_bufs.push_back(std::move(owned->buf));
    }
    delete owned;
}

bool parse_int_env(const char* name, int lo, int hi, int* out) {
    const char* v = getenv(name);
    if (!v || !*v) return false;
    char* end = nullptr;
    errno = 0;
    const long n = strtol(v, &end, 10);
    if (errno != 0 || end == v || *end != '\0' || n < lo || n > hi) {
        static std::atomic<bool> warned{false};
        if (!warned.exchange(true))
            fprintf(stderr, "[py_videodec] 忽略无效环境变量 %s=%s（需 %d..%d 整数）\n",
                    name, v, lo, hi);
        return false;
    }
    *out = (int)n;
    return true;
}

bool parse_cpu_group(const std::string& spec, std::vector<int>* out) {
    out->clear();
    size_t i = 0;
    while (i < spec.size()) {
        size_t comma = spec.find(',', i);
        const std::string tok =
            spec.substr(i, comma == std::string::npos ? std::string::npos : comma - i);
        if (tok.empty()) return false;
        char* end = nullptr;
        errno = 0;
        const long a = strtol(tok.c_str(), &end, 10);
        long b = a;
        if (errno != 0 || end == tok.c_str()) return false;
        if (*end == '-') {
            const char* s2 = end + 1;
            errno = 0;
            b = strtol(s2, &end, 10);
            if (errno != 0 || end == s2) return false;
        }
        if (*end != '\0' || a < 0 || b < a || b >= 1024) return false;
        for (long c = a; c <= b; ++c) out->push_back((int)c);
        if (comma == std::string::npos) break;
        i = comma + 1;
    }
    return !out->empty();
}

bool parse_cpu_groups(const char* raw, std::vector<std::vector<int>>* groups) {
    groups->clear();
    const std::string s(raw);
    size_t i = 0;
    while (i <= s.size()) {
        size_t semi = s.find(';', i);
        const std::string part =
            s.substr(i, semi == std::string::npos ? std::string::npos : semi - i);
        std::vector<int> cpus;
        if (!parse_cpu_group(part, &cpus)) return false;
        groups->push_back(std::move(cpus));
        if (semi == std::string::npos) break;
        i = semi + 1;
    }
    return !groups->empty();
}

uint64_t next_worker_id(int channel_id) {
    static std::atomic<uint64_t> seq{0};
    return channel_id >= 0 ? (uint64_t)channel_id
                           : seq.fetch_add(1, std::memory_order_relaxed);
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

    // 可选 worker 调度/发布相位开关（OPT-002/OPT-003，默认关闭；仅 A/B 时开启）
    worker_id_ = next_worker_id(channel_id_);
    worker_thread_name_ = env_truthy("PY_VIDEODEC_WORKER_NAME");
    if (parse_int_env("PY_VIDEODEC_WORKER_NICE", -20, 19, &worker_nice_))
        worker_nice_set_ = true;
    phase_stagger_ = env_truthy("PY_VIDEODEC_PHASE_STAGGER");
    zero_copy_out_ = !env_falsy("PY_VIDEODEC_ZEROCOPY_OUT");
    const char* cpu_raw = getenv("PY_VIDEODEC_WORKER_CPUS");
    if (cpu_raw && *cpu_raw) {
        std::vector<std::vector<int>> groups;
        const char* raw = cpu_raw;
        if (!parse_cpu_groups(raw, &groups)) {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true))
                fprintf(stderr,
                        "[py_videodec] 忽略无效环境变量 PY_VIDEODEC_WORKER_CPUS=%s"
                        "（示例 0-3 或 0-3;4-7 分组）\n", raw);
        } else {
            worker_cpus_ = groups[worker_id_ % groups.size()];
        }
    }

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

void RtspDecoder::configure_worker_thread() {
#if defined(__linux__)
    if (worker_thread_name_) {
        char name[16];
        snprintf(name, sizeof(name), "vdec_%llu", (unsigned long long)worker_id_);
        const int rc = pthread_setname_np(pthread_self(), name);
        if (rc != 0) {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true))
                fprintf(stderr, "[py_videodec] 设置 worker 线程名失败: %s\n",
                        strerror(rc));
        }
    }
    if (worker_nice_set_) {
        if (setpriority(PRIO_PROCESS, (id_t)syscall(SYS_gettid), worker_nice_) != 0) {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true))
                fprintf(stderr, "[py_videodec] 设置 worker nice=%d 失败: %s\n",
                        worker_nice_, strerror(errno));
        }
    }
    if (!worker_cpus_.empty()) {
        cpu_set_t set;
        CPU_ZERO(&set);
        for (int cpu : worker_cpus_) {
            if (cpu >= 0 && cpu < CPU_SETSIZE) CPU_SET(cpu, &set);
        }
        if (sched_setaffinity(0, sizeof(set), &set) != 0) {
            static std::atomic<bool> warned{false};
            if (!warned.exchange(true))
                fprintf(stderr, "[py_videodec] 设置 worker CPU 亲和性失败: %s\n",
                        strerror(errno));
        }
    }
#endif
}

void RtspDecoder::worker_loop() {
    configure_worker_thread();
    // deadline 调度：首个新帧立即转换，之后每 1/worker_max_fps_ 最多一轮；
    // 用绝对截止时间避免“固定间隔比较 + 帧到达相位”造成的交付抖动/腰斩。
    const double period = (worker_max_fps_ > 0.0) ? (1.0 / worker_max_fps_) : 0.0;
    const auto period_dur = std::chrono::duration_cast<std::chrono::steady_clock::duration>(
        std::chrono::duration<double>(period));
    auto next_deadline = std::chrono::steady_clock::now();
    if (period > 0.0 && phase_stagger_) {
        // 黄金比例映射到 [0,1)：相邻 channel_id/序号均匀错开，避免多路同相位发布
        double frac = std::fmod((double)worker_id_ * kPhaseGoldenRatio, 1.0);
        if (frac < 0.0) frac += 1.0;
        next_deadline += std::chrono::duration_cast<std::chrono::steady_clock::duration>(
            std::chrono::duration<double>(period * frac));
    }
    std::vector<uint8_t> work_buf;   // worker 私有转换缓冲（从池里租用）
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
            // 重连后分辨率可能变化，下次转换按新尺寸重新租缓冲
            next_deadline = std::chrono::steady_clock::now();
            continue;
        }
        const auto loop_t0 = tracing ? std::chrono::steady_clock::now()
                                     : std::chrono::steady_clock::time_point{};
        const int r = decoder_->read_frame();   // 全速消费，socket 不积压
        if (r != 1) continue;                   // 断流：下轮重连
        const AVFrame* f = decoder_->frame();
        // 关键帧过滤：bm 硬解把 AVFrame.key_frame 全置 1、不可用；统一用解码核心
        // 维护的“关键帧”标志（bm 按 pict_type==I，软解按关键包锚定）。
        const bool frame_is_key = decoder_->last_packet_key();
        bool should = (!only_key_frame_ || frame_is_key);
        bool pacing_skip = false;
        bool pacing_late_reset = false;
        bool key_filtered = false;
        // deadline 限速：只按需转码/送槽，避免多路全速 1080p 转 BGR 打满 CPU，
        // 也避免稀疏模式（关键帧到达 2~3fps）超出目标帧率多转。
        if (should && period > 0.0) {
            const auto now = std::chrono::steady_clock::now();
            if (now < next_deadline) {
                should = false;
                pacing_skip = true;
            } else {
                next_deadline += period_dur;
                // 落后超过一个周期（断流/长时间阻塞）：重新对齐，避免突发补帧
                if (next_deadline < now) {
                    next_deadline = now + period_dur;
                    pacing_late_reset = true;
                }
            }
        } else if (!should && only_key_frame_) {
            key_filtered = true;
        }
        bool conv_attempted = false;
        double conv_ms = -1.0;
        bool published = false;
        if (should) {
            // 按目标输出尺寸从池里租一块缓冲（与解码核心对齐 32 字节计算大小）
            const size_t need = decoder_->converted_buffer_size(
                AV_PIX_FMT_BGR24, output_width_, output_height_);
            if (need == 0) {
                av_frame_unref(decoder_->frame());
                if (tracing) {
                    DecodeFrameExtra extra;
                    extra.loop_ms = ms_between(loop_t0, std::chrono::steady_clock::now());
                    extra.pacing_skip = pacing_skip;
                    extra.pacing_late_reset = pacing_late_reset;
                    extra.key_filtered = key_filtered;
                    decoder_->trace_frame_done(extra);
                }
                continue;
            }
            if (work_buf.size() < need) {
                {
                    std::lock_guard<std::mutex> lk(frame_pool_->mutex);
                    if (!frame_pool_->free_bufs.empty()) {
                        work_buf.swap(frame_pool_->free_bufs.back());
                        frame_pool_->free_bufs.pop_back();
                    }
                }
                if (work_buf.size() < need) work_buf.resize(need);   // 池中无合适块
            }
            int ls = 0, w = 0, h = 0;
            const auto conv_t0 = tracing ? std::chrono::steady_clock::now()
                                         : std::chrono::steady_clock::time_point{};
            const bool conv_ok = decoder_->convert_into(f, AV_PIX_FMT_BGR24, output_width_,
                                                        output_height_, work_buf.data(), &ls, &w, &h);
            conv_attempted = true;
            if (tracing) conv_ms = ms_between(conv_t0, std::chrono::steady_clock::now());
            if (conv_ok) {
                {
                    std::lock_guard<std::mutex> lk(mtx_);
                    // 槽与 worker 私有缓冲 O(1) 交换（不拷 6MB）
                    latest_bgr_.swap(work_buf);
                    latest_w_ = w;
                    latest_h_ = h;
                    latest_linesize_ = ls;
                    latest_publish_us_ = steady_us_now();
                    latest_seq_++;
                    cv_.notify_all();
                }
                published = true;
                // 换回来的旧槽内容（可能为空）下次循环继续利用；
                // 若尺寸不匹配，下轮会重新 resize。
            }
        }
        av_frame_unref(decoder_->frame());
        if (tracing) {
            DecodeFrameExtra extra;
            extra.loop_ms = ms_between(loop_t0, std::chrono::steady_clock::now());
            if (conv_attempted) {
                extra.conv_ms = conv_ms;
                extra.conv_path = decoder_->last_convert_used_bmcv() ? 1 : 0;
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
    // 返回“最新一帧”：后台线程持续全速解码消费（socket 不积压），画面接近实时，
    // 低频调用也不会因读取积压旧帧而滞后。等待期间释放 GIL，多路互不阻塞。
    const auto wait_t0 = std::chrono::steady_clock::now();
    bool empty = false;
    std::vector<uint8_t> out;   // 先从槽 swap 出来，避免锁内拷 6MB
    int w = 0, h = 0, ls = 0;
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
    {
        const double wait_ms = ms_between(wait_t0, std::chrono::steady_clock::now());
        const double slot_age_ms = publish_us > 0
            ? (double)(steady_us_now() - publish_us) / 1000.0 : -1.0;
        decoder_->trace_consumer(seq_gap, wait_ms, slot_age_ms);
    }

    // 常见 1080p 等行跨度紧凑（ls == w*3）时，直接把池内缓冲包装成 numpy
    // view，由 capsule 在数组释放时归还缓冲，省去每帧 6MB memcpy/分配。
    // linesize 大于 w*3（宽非 32 倍数）时仍走旧路径，保证返回 C 连续数组。
    if (zero_copy_out_ && (size_t)ls == row) {
        std::unique_ptr<OwnedFrameBuffer> owned(
            new OwnedFrameBuffer{frame_pool_, std::move(out)});
        const uint8_t* data = owned->buf.data();
        py::capsule base(owned.get(), "py_videodec_frame_buf",
                         &release_owned_frame_buffer);
        owned.release();   // 生命周期交给 capsule
        return py::array_t<uint8_t>(
            {static_cast<py::ssize_t>(h), static_cast<py::ssize_t>(w),
             static_cast<py::ssize_t>(3)}, data, base);
    }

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
        std::lock_guard<std::mutex> lk(frame_pool_->mutex);
        // 归还缓冲到池（限 1 块：latest + worker 工作缓冲 + 消费者各一块，
        // 多余块直接释放，避免消费者慢时内存持续上涨）。
        if (!out.empty() && frame_pool_->free_bufs.empty())
            frame_pool_->free_bufs.push_back(std::move(out));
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
    m.doc() = "Sophon bm 硬解码 py_videodec 实现（pybind11），替代旧 py_videodec，"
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
