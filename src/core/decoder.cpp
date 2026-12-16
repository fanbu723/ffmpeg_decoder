// =============================================================
// decoder.cpp — 共享解码核心 VideoDecoder 实现
//
// 被 sophon_decoder（CLI）与 py_sophon_decoder_bind（pybind11）共用，
// 避免两套程序各自维护一份「打开 RTSP / 选 bm 硬解 / 转换 / 重连」逻辑。
//
// 平台差异（相对 jetson/nvmpi 版）：
//   - 解码器名 h264_bm / hevc_bm，输出 NV12；
//   - bm 的 AVFrame.key_frame 恒为 1，改用 AVFrame.pict_type==I 判关键帧；
//   - avcodec_find_decoder(id) 默认返回硬解，软解回退必须按名查找；
//   - FFmpeg 4.1.3 的 RTSP socket 超时选项是 stimeout（微秒）。
// =============================================================
#include "decoder.h"

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

#ifdef SOPHON_DEC_HAVE_BMCV
extern "C" {
#include "bmcv_api_ext_c.h"
}
#endif

namespace {

#ifdef SOPHON_DEC_HAVE_BMCV
// bmcv 硬件 CSC 默认开启；SOPHON_DEC_CSC=sws 强制回退 swscale（排障/对比）。
bool csc_bmcv_from_env() {
    const char* s = getenv("SOPHON_DEC_CSC");
    if (!s || !*s) return true;
    return !(strcmp(s, "sws") == 0 || strcmp(s, "sw") == 0 || strcmp(s, "0") == 0);
}
#endif

std::mutex g_net_mtx;
int g_net_refs = 0;

// avformat_network_init/deinit 在多实例（几十路）下做引用计数，避免实例
// 交替创建/销毁时网络初始化计数失衡（FFmpeg 4.x 中实际为 no-op，仍做防御）。
void net_inc() {
    std::lock_guard<std::mutex> lk(g_net_mtx);
    if (g_net_refs++ == 0) avformat_network_init();
}
void net_dec() {
    std::lock_guard<std::mutex> lk(g_net_mtx);
    if (g_net_refs > 0 && --g_net_refs == 0) avformat_network_deinit();
}

// 周期性重建间隔（秒）：默认 0=关闭，SOPHON_DEC_REBUILD_SEC>0 开启。
// bm 硬解持有 VPU 会话与 dma-buf/ion 帧池；实测单进程反复 open/close 无 fd 泄漏，
// 故默认不做周期性重建（重建会丢掉解码管线内约 6 帧），仅作为长跑兜底开关保留。
int64_t rebuild_interval_from_env() {
    const char* s = getenv("SOPHON_DEC_REBUILD_SEC");
    double sec = 0.0;
    if (s && *s) sec = atof(s);
    return sec > 0.0 ? (int64_t)(sec * 1000000.0) : 0;
}

// 按编码类型返回 bm 硬解解码器名（Sophon VPU）；不支持返回 nullptr。
// 说明：FFmpeg 4.1.3-sophon 只提供 h264_bm / hevc_bm（h265_bm 为 hevc 别名）
// 以及 jpeg_bm 解码；mpeg4/mpeg2/vp8/vp9 无硬解，自动回退软解。
// 输出像素格式为 AV_PIX_FMT_NV12。
const char* bm_decoder_name(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264:       return "h264_bm";
        case AV_CODEC_ID_HEVC:       return "hevc_bm";
        default:                     return nullptr;
    }
}

// 软解实现名（FFmpeg 通用名）。本平台 avcodec_find_decoder(id) 会返回硬解，
// 所以软解回退必须显式按名查找，否则会“回退”到同一个 bm 硬解。
const char* sw_decoder_name(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264:       return "h264";
        case AV_CODEC_ID_HEVC:       return "hevc";
        case AV_CODEC_ID_MPEG4:      return "mpeg4";
        case AV_CODEC_ID_MPEG2VIDEO: return "mpeg2video";
        case AV_CODEC_ID_VP8:        return "vp8";
        case AV_CODEC_ID_VP9:        return "vp9";
        default:                     return nullptr;
    }
}


}  // namespace

#ifdef SOPHON_DEC_HAVE_BMCV
// bmcv 上下文：每个解码器实例独立绑定一个 bm handle，避免多路线程互相加锁
// （VPP 调用与 H2D/D2H 拷贝都能并行）。图像对象在源/目标尺寸变化时重建。
struct VideoDecoder::BmcvCtx {
    bm_handle_t handle = nullptr;
    bm_image in{};
    bm_image out{};
    bool in_ok = false;
    bool out_ok = false;
    int src_w = 0, src_h = 0, src_ls0 = 0, src_ls1 = 0;
    int dst_w = 0, dst_h = 0, dst_fmt = -1, dst_ls = 0;
};
#endif


VideoDecoder::VideoDecoder() {
    frame_ = av_frame_alloc();
    rebuild_interval_us_ = rebuild_interval_from_env();
#ifdef SOPHON_DEC_HAVE_BMCV
    csc_bmcv_enabled_ = csc_bmcv_from_env();
#endif
    trace_ = DecodeTrace::create_from_env();
}

VideoDecoder::~VideoDecoder() {
    close();
    av_frame_free(&frame_);
}

bool VideoDecoder::trace_enabled() const { return trace_ != nullptr; }

void VideoDecoder::trace_frame_done(const DecodeFrameExtra& extra) {
    if (trace_) trace_->frame_done(extra);
}

void VideoDecoder::trace_consumer(int seq_gap, double wait_ms, double slot_age_ms) {
    if (trace_) trace_->consumer(seq_gap, wait_ms, slot_age_ms);
}

void VideoDecoder::trace_sync_context() {
    if (!trace_) return;
    DecodeLogContext c;
    c.decoder = decoder_name_ ? decoder_name_ : "none";
    c.src = input_;
    c.prefix = prefix_;
    c.used_hw = used_hw_;
    c.live = is_rtsp_;
    c.core_idx = channel_id_;
    c.decode_mode = keyframe_only_ ? 2 : decode_mode_active_;
    c.target_fps = target_fps_;
    c.sparse_tail = sparse_tail_;
    trace_->set_context(c);
}

void VideoDecoder::set_transport(const std::string& t) { transport_ = t; }
void VideoDecoder::set_decoder_choice(DecoderChoice c) { choice_ = c; }
void VideoDecoder::set_device_id(int id) { device_id_ = id; }
void VideoDecoder::set_channel_id(int id) { channel_id_ = id; }
void VideoDecoder::set_decode_mode(int mode) {
    decode_mode_ = (mode < 0) ? -1 : (mode > 2 ? 2 : mode);
}
void VideoDecoder::set_keyframe_only(bool on, int tail) {
    keyframe_only_ = on;
    // tail<0 表示自动（按 target_fps+GOP 算）；>=0 为显式值
    sparse_tail_ = (tail < 0) ? -1 : tail;
    tail_left_ = 0;
}
void VideoDecoder::set_verbose(bool v) { verbose_ = v; }
void VideoDecoder::set_log_prefix(const char* p) { prefix_ = p ? p : ""; }
void VideoDecoder::set_max_reconnect(int n) {
    max_reconnect_ = std::max(1, n);
    reconnect_left_ = max_reconnect_;
}
void VideoDecoder::set_backoff_us(int64_t us) {
    backoff_initial_ = std::max<int64_t>(0, us);
    backoff_us_ = backoff_initial_;
}

void VideoDecoder::set_rebuild_interval_sec(double sec) {
    rebuild_interval_us_ =
        sec > 0.0 ? (int64_t)(sec * 1000000.0) : 0;
}

std::string VideoDecoder::av_err(int err) {
    char e[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, e, sizeof(e));
    return std::string(e);
}

bool VideoDecoder::open(const std::string& input, std::string* err) {
    close();
    input_ = input;
    is_rtsp_ = (input.rfind("rtsp://", 0) == 0 ||
                input.rfind("rtsps://", 0) == 0);
    if (trace_) trace_sync_context();
    net_inc();
    net_inited_ = true;
    if (open_stream(err) < 0) {
        if (err && err->empty()) err->assign("打开输入失败");
        close();
        return false;
    }
    return true;
}

void VideoDecoder::close() {
    close_stream();
    if (net_inited_) {
        net_dec();
        net_inited_ = false;
    }
    input_.clear();
}

void VideoDecoder::close_stream() {
    free_sws();
    free_bmcv();
    if (dec_ctx_) { avcodec_free_context(&dec_ctx_); dec_ctx_ = nullptr; }
    if (ifmt_) { avformat_close_input(&ifmt_); ifmt_ = nullptr; }
    if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
    video_idx_ = -1;
    used_hw_ = false;
    hw_lies_key_frame_ = false;
    decoder_name_ = "none";
    last_pkt_key_ = false;
    draining_ = false;
    pending_key_frame_ = 0;
    tail_left_ = 0;
    prev_key_pts_ = AV_NOPTS_VALUE;
    last_gop_sec_ = 0.0;
    dec_opened_us_ = 0;
    if (trace_) trace_->on_stream_reset();
}

void VideoDecoder::free_sws_ctx() {
    if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
    sws_src_w_ = sws_src_h_ = 0;
    sws_src_fmt_ = AV_PIX_FMT_NONE;
    sws_dst_w_ = sws_dst_h_ = 0;
    sws_dst_fmt_ = AV_PIX_FMT_NONE;
}

void VideoDecoder::free_sws() {
    free_sws_ctx();
    if (sws_buf_) { av_free(sws_buf_); sws_buf_ = nullptr; }
    sws_buf_size_ = 0;
}

void VideoDecoder::free_bmcv() {
#ifdef SOPHON_DEC_HAVE_BMCV
    if (!bmcv_) return;
    if (bmcv_->in_ok) bm_image_destroy(bmcv_->in);
    if (bmcv_->out_ok) bm_image_destroy(bmcv_->out);
    if (bmcv_->handle) bm_dev_free(bmcv_->handle);
    delete bmcv_;
    bmcv_ = nullptr;
#endif
}

int VideoDecoder::open_decoder(bool rebuilding) {
    AVCodecParameters* par = ifmt_->streams[video_idx_]->codecpar;
    const AVCodec* hw = nullptr;
    // 关键：本平台 avcodec_find_decoder() 返回的就是 bm 硬解，软解必须按名找。
    const char* sw_name = sw_decoder_name(par->codec_id);
    const AVCodec* sw = sw_name ? avcodec_find_decoder_by_name(sw_name) : nullptr;
    const char* hw_name = bm_decoder_name(par->codec_id);
    if (hw_name) hw = avcodec_find_decoder_by_name(hw_name);
    // hevc 有两个 bm 别名（hevc_bm / h265_bm），主名缺失时兜底另一个。
    if (!hw && par->codec_id == AV_CODEC_ID_HEVC)
        hw = avcodec_find_decoder_by_name("h265_bm");
    const bool force_sw = (choice_ == DecoderChoice::Sw);
    const bool force_hw = (choice_ == DecoderChoice::Hw);
    used_hw_ = false;

    // 解码帧型模式：0=全解(I/P/B) 1=仅I/P(丢B) 2=仅关键帧I。
    // 优先级：程序 set_decode_mode() > 环境 PY_VIDEODEC_DECODE_MODE(all|ip|i / 0|1|2)
    //        > 旧开关 PY_VIDEODEC_SKIP_B=1(=ip) > 默认全解。
    // mode=1 仅设 decoder skip_frame（bm 硬解忽略 skip_frame，只对软解回退生效）；
    // mode=2 改为在解复用层丢非关键包（硬/软解都真正减少解码量，见下）。
    // 注：bm 硬解自带 skip_non_idr AVOption（只解 IDR），但它会把非 IDR 的 I 帧也
    // 丢掉且出帧更延迟；本类统一用解复用层稀疏，不启用 skip_non_idr。
    int mode = decode_mode_;
    if (mode < 0) {
        if (const char* s = getenv("PY_VIDEODEC_DECODE_MODE")) {
            std::string v(s);
            if (v == "all") mode = 0;
            else if (v == "ip") mode = 1;
            else if (v == "i") mode = 2;
            else if (v == "0") mode = 0;
            else if (v == "1") mode = 1;
            else if (v == "2") mode = 2;
        }
    }
    if (mode < 0) {
        const char* b = getenv("PY_VIDEODEC_SKIP_B");
        if (b && std::string(b) == "1") mode = 1;   // 兼容旧开关
    }
    decode_mode_active_ = (mode < 0) ? 0 : mode;
    // mode=2：关键帧锚定稀疏解码。bm 硬解忽略 skip_frame，而低频取帧
    // 场景下全量解码是吞吐瓶颈，故改为【解复用层】丢非关键包：socket 仍全速
    // 排空（不积压/不涨延迟），送进解码器的只剩关键帧(+tail 个 P 帧)。
    // tail 可用环境变量 PY_VIDEODEC_SPARSE_TAIL 指定，适配长 GOP 源。
    if (mode == 2) {
        keyframe_only_ = true;
        // 仅在当前还是“只解关键帧”(tail<0=自动 或 0) 时才接受环境变量；
        // 调用方已显式 set_keyframe_only(on, N>=1) 的，不被环境变量覆盖。
        if (sparse_tail_ <= 0) {
            if (const char* t = getenv("PY_VIDEODEC_SPARSE_TAIL")) {
                int n = atoi(t);
                if (n >= 0) sparse_tail_ = n;   // 显式环境变量生效
            }
        }
    }
    const AVDiscard discard = (mode == 2) ? AVDISCARD_NONKEY
                            : (mode == 1) ? AVDISCARD_NONREF
                                          : AVDISCARD_NONE;
    if (!rebuilding && keyframe_only_)
        fprintf(stderr,
                "%s[decode_mode] keyframe-only：每关键帧解 1+tail 帧 (tail=%s)"
                "，解复用层丢弃其余包\n",
                prefix_.c_str(),
                sparse_tail_ < 0 ? "自动(按 target_fps×GOP)" : std::to_string(sparse_tail_).c_str());
    else if (!rebuilding && mode == 1)
        fprintf(stderr, "%s[decode_mode] ip：跳过非参考帧(B)，仅解 I/P\n",
                prefix_.c_str());

    // 尝试硬解（auto/hw 且存在 bm 解码器）
    if (!force_sw && hw) {
        // 高并发多路同时初始化时，VPU 会话可能瞬时不足；带退避重试几次
        // 尽量保持硬解，多次仍失败才回退软解（auto）或退出（hw）。
        const int max_try = 4;                 // 1 次初始 + 3 次重试
        int ret = -1;
        for (int attempt = 0; attempt < max_try; ++attempt) {
            AVCodecContext* dc = avcodec_alloc_context3(hw);
            avcodec_parameters_to_context(dc, par);
            // LOW_DELAY 必须在 avcodec_open2 之前设置才会生效（解码器初始化时读取）
            dc->flags |= AV_CODEC_FLAG_LOW_DELAY;
            // 注：mode=1 的 skip_frame 对 bm 硬解无效（其 AVCodecContext.skip_frame
            // 未实现），只有软解回退路径生效；模式 2 走解复用层稀疏，不依赖它。
            // bm 解码器 AVOptions：
            //   enable_cache=1  —— 关键性能项：默认 0 时输出帧位于非缓存(dma/ion)内存，
            //                     CPU 读一帧 swscale 转 BGR 1080p 需 ~437ms；置 1 后
            //                     输出帧可被 CPU 缓存读取，降到 ~63ms（7x）。可在
            //                     环境变量 SOPHON_DEC_CACHE=0 时关掉以对比。
            //   handle_packet_loss=1 —— 容忍稀疏/丢包后的不连续参考链。
            //   sophon_idx 选择设备（SoC 恒 0），core_idx 选择 VPU 解码核。
            AVDictionary* dec_opts = nullptr;
            av_dict_set(&dec_opts, "enable_cache", "1", 0);
            {
                const char* cache_env = getenv("SOPHON_DEC_CACHE");
                if (cache_env && std::string(cache_env) == "0")
                    av_dict_set(&dec_opts, "enable_cache", "0", 0);
            }
            av_dict_set(&dec_opts, "handle_packet_loss", "1", 0);
            if (device_id_ > 0) {
                char b[16];
                snprintf(b, sizeof(b), "%d", device_id_);
                av_dict_set(&dec_opts, "sophon_idx", b, 0);
            }
            if (channel_id_ >= 0) {
                char b[16];
                snprintf(b, sizeof(b), "%d", channel_id_);
                av_dict_set(&dec_opts, "core_idx", b, 0);
            }
            ret = avcodec_open2(dc, hw, &dec_opts);
            av_dict_free(&dec_opts);
            if (ret == 0) {
                // bm 硬解输出 NV12（不是 YUV420P）
                if (dc->pix_fmt == AV_PIX_FMT_NONE) dc->pix_fmt = AV_PIX_FMT_NV12;
                used_hw_ = true;
                hw_lies_key_frame_ = true;   // bm 把每帧 key_frame 都置 1
                dec_ctx_ = dc;
                dec_opened_us_ = av_gettime();
                return 0;
            }
            avcodec_free_context(&dc);
            if (attempt < max_try - 1) {
                const int64_t delay_us = 250000LL << attempt;   // 250/500/1000ms
                fprintf(stderr,
                        "%sbm 硬解打开失败(%s)，%dms 后重试(%d/%d)...\n",
                        prefix_.c_str(), av_err(ret).c_str(),
                        (int)(delay_us / 1000), attempt + 1, max_try);
                av_usleep(delay_us);
            }
        }
        fprintf(stderr, "%sbm 硬解打开失败(%s)，重试%d次仍失败，%s\n",
                prefix_.c_str(), av_err(ret).c_str(), max_try - 1,
                force_hw ? "退出" : "回退软解");
        if (force_hw) return -1;
    } else if (force_hw) {
        fprintf(stderr, "%s强制硬解但未找到 bm 解码器（%s）\n",
                prefix_.c_str(), hw_name ? hw_name : "该编码无 bm 解码器");
        return -1;
    }

    if (!sw) return -1;
    AVCodecContext* dc = avcodec_alloc_context3(sw);
    avcodec_parameters_to_context(dc, par);
    dc->flags |= AV_CODEC_FLAG_LOW_DELAY;   // 必须在 open2 之前设置才生效
    if (discard != AVDISCARD_NONE) dc->skip_frame = discard;   // 解码帧型 all/ip/i
    int ret = avcodec_open2(dc, sw, nullptr);
    if (ret < 0) {
        fprintf(stderr, "%s软解打开失败: %s\n", prefix_.c_str(),
                av_err(ret).c_str());
        avcodec_free_context(&dc);
        return -1;
    }
    if (dc->pix_fmt == AV_PIX_FMT_NONE) dc->pix_fmt = AV_PIX_FMT_YUV420P;
    hw_lies_key_frame_ = false;
    dec_ctx_ = dc;
    dec_opened_us_ = av_gettime();
    return 0;
}

int VideoDecoder::open_stream(std::string* err) {
    close_stream();   // 释放上一次打开的残留
    AVFormatContext* i = nullptr;
    AVDictionary* opts = nullptr;
    int vidx = -1;

    // RTSP：tcp + 5s socket 超时。关键：不要设置 allowed_media_types ——
    // 保持默认（全部轨），否则海康 openUrl 网关会对"只 SETUP 视频轨"的
    // 会话在 PLAY 时返回 500。
    av_dict_set(&opts, "rtsp_transport", transport_.c_str(), 0);
    // Sophon 自带 FFmpeg 4.1.3：RTSP 的 socket I/O 超时选项是 stimeout（微秒）；
    // 其 timeout 是“listen 模式等待入连接”的超时（秒），设它会进入 listen 模式，
    // 不能拿来当读写超时。FFmpeg 5.0+ 才把 stimeout 改名/合并为 timeout。
#if LIBAVFORMAT_VERSION_MAJOR >= 59
    av_dict_set(&opts, "timeout", "5000000", 0);
#else
    av_dict_set(&opts, "stimeout", "5000000", 0);
#endif
    int ret = avformat_open_input(&i, input_.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        const std::string msg = "打开输入失败: " + av_err(ret);
        fprintf(stderr, "%s%s\n", prefix_.c_str(), msg.c_str());
        if (err) *err = msg;
        return -1;
    }
    // 注意：不要设置 AVFMT_FLAG_NOBUFFER。实测（Jetson nvmpi/BM 异步解码）该标志会让异步
    // capture 管线在解到 40+ 帧后报 NullFrameBuffer 并停止出帧；bm 同样保持默认。
    for (unsigned k = 0; k < i->nb_streams; k++) {
        if (i->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            vidx = (int)k;
            break;
        }
    }
    if (vidx < 0) {
        fprintf(stderr, "%s未找到视频流\n", prefix_.c_str());
        if (err) *err = "未找到视频流";
        avformat_close_input(&i);
        return -1;
    }
    // 是否需要流信息探测：本地文件/其它输入必须（时长/帧率/码率等）。
    // RTSP 的 SDP/fmtp 若已带宽高（sprop-parameter-sets / sprop-vps/sps/pps 被
    // 解析进 codecpar），可直接按 codecpar 打开解码器、无需 find_stream_info 的
    // “软解探测”（该探测用软解解码开头若干包，海康起始包非关键帧会刷屏 PPS/
    // cabac 报错）；但海康 openUrl 的 SDP 常【不带分辨率】（codecpar 宽高为 0），
    // 此时必须探测以拿到首帧 SPS 的宽高，否则 bm 硬解会因分辨率 0x0
    // （Invalid argument）打不开而误回退软解。
    bool need_probe = !is_rtsp_;
    if (!need_probe) {
        const AVCodecParameters* p = i->streams[vidx]->codecpar;
        if (p->width <= 0 || p->height <= 0) need_probe = true;
    }
    if (need_probe) {
        ret = avformat_find_stream_info(i, nullptr);
        if (ret < 0) {
            const std::string msg = "获取流信息失败: " + av_err(ret);
            fprintf(stderr, "%s%s\n", prefix_.c_str(), msg.c_str());
            if (err) *err = msg;
            avformat_close_input(&i);
            return -1;
        }
    }

    ifmt_ = i;
    video_idx_ = vidx;
    if (open_decoder() < 0) {
        if (err) *err = "打开解码器失败（详见 stderr 日志）";
        avformat_close_input(&i);
        ifmt_ = nullptr;
        video_idx_ = -1;
        return -1;
    }
    src_w_ = dec_ctx_->width;
    src_h_ = dec_ctx_->height;
    src_pix_fmt_ = dec_ctx_->pix_fmt;
    decoder_name_ = dec_ctx_->codec ? dec_ctx_->codec->name : "none";
    pkt_ = av_packet_alloc();
    if (!pkt_) {
        close_stream();
        return -1;
    }
    if (verbose_) {
        fprintf(stderr, "%s解码器=%s(%s) 分辨率=%dx%d\n", prefix_.c_str(),
                decoder_name_, used_hw_ ? "hard" : "soft", src_w_, src_h_);
    }
    if (trace_) trace_sync_context();
    return 0;
}

bool VideoDecoder::rebuild_due() const {
    if (rebuild_interval_us_ <= 0 || !used_hw_ || dec_opened_us_ <= 0)
        return false;
    return av_gettime() - dec_opened_us_ >= rebuild_interval_us_;
}

int VideoDecoder::rebuild_decoder() {
    if (verbose_)
        fprintf(stderr, "%s周期性重建解码器（回收 bm VPU/dma-buf）\n",
                prefix_.c_str());
    avcodec_free_context(&dec_ctx_);
    dec_ctx_ = nullptr;
    if (open_decoder(/*rebuilding=*/true) < 0) return -1;
    src_w_ = dec_ctx_->width;
    src_h_ = dec_ctx_->height;
    src_pix_fmt_ = dec_ctx_->pix_fmt;
    decoder_name_ = dec_ctx_->codec ? dec_ctx_->codec->name : "none";
    if (trace_) trace_sync_context();
    return 0;
}

int VideoDecoder::read_frame() {
    if (!ifmt_ || !dec_ctx_) return 0;   // 未打开 / 已断开
    if (trace_) {
        trace_sync_context();
        trace_->begin_read_frame();
    }
    double trace_tb_sec = 0.0;
    bool trace_live = is_rtsp_;
    double trace_demux_acc = 0.0;
    if (trace_) {
        const AVRational tb = ifmt_->streams[video_idx_]->time_base;
        trace_tb_sec = av_q2d(tb);
    }

    for (;;) {
        // 1) 先把解码器里已就绪的帧取完（含 EOF flush 后的尾帧）。
        //    每次调用只返回一帧，保证调用方处理帧的时候不丢帧；解码器内部
        //    队列始终有界，避免 bm 输出缓冲把 send_packet 逼到 EAGAIN。
        for (;;) {
            const int r = avcodec_receive_frame(dec_ctx_, frame_);
            if (r == 0) {
                // 关键帧判定：bm 硬解把 AVFrame.key_frame 全置 1，不可用；
                // 改用 pict_type==I（实测 bm 填得准），“关键包后的首帧”作为兜底。
                if (hw_lies_key_frame_) {
                    last_pkt_key_ =
                        (frame_->pict_type == AV_PICTURE_TYPE_I) ||
                        (frame_->pict_type == AV_PICTURE_TYPE_NONE &&
                         pending_key_frame_ > 0);
                    pending_key_frame_ = 0;
                } else {
                    last_pkt_key_ = (pending_key_frame_ > 0);
                    if (pending_key_frame_ > 0) pending_key_frame_ = 0;
                }
                if (trace_)
                    trace_->on_frame_received(frame_->pts, (int)frame_->pict_type,
                                             last_pkt_key_, trace_tb_sec, trace_live);
                return 1;
            }
            if (r == AVERROR(EAGAIN)) break;   // 需要更多输入
            if (r == AVERROR_EOF) {            // flush 完成
                close_stream();
                return 0;
            }
            // 其它错误（坏包/解码失败）：不直接断流，继续取下一帧
            if (verbose_)
                fprintf(stderr, "%s解码错误: %s\n", prefix_.c_str(),
                        av_err(r).c_str());
        }
        if (draining_) {
            close_stream();
            return 0;
        }

        // 2) 读下一个视频包并送入解码器。
        double trace_demux_t0 = trace_ ? trace_->now_rel() : 0.0;
        int ret = av_read_frame(ifmt_, pkt_);
        double trace_demux_ms = trace_ ? trace_->now_rel() - trace_demux_t0 : 0.0;
        if (ret == AVERROR_EOF) {
            // 本地文件尾：bm 解码器有内部帧延迟（实测约 6 帧），送 NULL flush
            // 前先等一下让 VPU 管线把已提交的包解完，再 flush 把尾帧吐净。
            // RTSP 断流走下面的错误分支，不走这里。
            if (verbose_)
                fprintf(stderr, "%s解复用 EOF，等待解码管线排空后 flush\n",
                        prefix_.c_str());
            draining_ = true;
            pending_key_frame_ = 0;
            av_usleep(100000);   // 100ms，覆盖 bm 输出管线深度
            avcodec_send_packet(dec_ctx_, nullptr);
            continue;
        }
        if (ret < 0) {
            if (verbose_)
                fprintf(stderr, "%s读包失败（断流）: %s\n", prefix_.c_str(),
                        av_err(ret).c_str());
            av_packet_unref(pkt_);
            // 读失败 = 断流：释放解码资源，调用方走 reconnect 或退出
            close_stream();
            return 0;
        }
        if (pkt_->stream_index != video_idx_) {
            av_packet_unref(pkt_);
            if (trace_) trace_demux_acc += trace_demux_ms;
            continue;
        }
        if (trace_) {
            trace_->on_video_packet(pkt_->pts, pkt_->dts, pkt_->size,
                                    (pkt_->flags & AV_PKT_FLAG_KEY) != 0,
                                    trace_demux_acc + trace_demux_ms,
                                    trace_tb_sec, trace_live);
            trace_demux_acc = 0.0;
        }

        const bool pkt_key = (pkt_->flags & AV_PKT_FLAG_KEY) != 0;
        if (keyframe_only_ && pkt_key && getenv("SOPHON_DEC_DEBUG")) {
            const AVRational tb = ifmt_->streams[video_idx_]->time_base;
            fprintf(stderr, "%s[key] pts=%.3f wall=%.3f\n", prefix_.c_str(),
                    pkt_->pts * av_q2d(tb), av_gettime() / 1000000.0);
        }

        // 关键帧锚定稀疏解码：只放行关键帧及其后 tail 个 P 帧，其余包直接丢弃。
        // 因为每次起解都从关键帧开始，参考链完整；解复用仍全速读包，socket 不积压。
        if (keyframe_only_) {
            if (pkt_key) {
                // 自动 tail<0：用关键包 PTS 间隔测 GOP，按 target_fps 算
                // 每 GOP 保留帧数 N=ceil(fps*GOP)，tail=N-1。首个关键帧先按只解
                // 关键帧，第二个关键帧起自动生效（不同 GOP 源无需人工配置）。
                if (sparse_tail_ < 0) {
                    if (pkt_->pts != AV_NOPTS_VALUE && prev_key_pts_ != AV_NOPTS_VALUE) {
                        const AVRational tb = ifmt_->streams[video_idx_]->time_base;
                        const double gop = (pkt_->pts - prev_key_pts_) * av_q2d(tb);
                        if (gop > 0.0 && gop < 30.0) {
                            last_gop_sec_ = gop;
                            // 每 GOP 保留帧数 N = ceil(target_fps*GOP) + 1（余量），
                            // 抵消源端偶发丢包/TCP抖动，保证稳定 >= 目标 fps；
                            // 只解关键帧时（target_fps<=0）N=1。
                            int N = (target_fps_ > 0.0)
                                        ? (int)std::ceil(target_fps_ * gop - 1e-6) + 1
                                        : 1;
                            if (N < 1) N = 1;
                            tail_left_ = N - 1;
                        } else {
                            tail_left_ = 0;
                        }
                    } else {
                        tail_left_ = 0;   // 首个关键帧，尚无 GOP 估计
                    }
                } else {
                    tail_left_ = sparse_tail_;
                }
                if (pkt_->pts != AV_NOPTS_VALUE) prev_key_pts_ = pkt_->pts;
            } else if (tail_left_ > 0) {
                --tail_left_;
            } else {
                av_packet_unref(pkt_);
                if (trace_) trace_->on_sparse_drop();
                continue;
            }
        }

        // 周期性重建解码器：只在关键帧上做。此时解码器队列已排空，重建
        // 不会丢帧；从关键帧重新起解也不会因缺参考帧花屏。
        if (pkt_key && rebuild_due()) {
            if (rebuild_decoder() < 0) {
                av_packet_unref(pkt_);
                close_stream();
                return 0;
            }
        }

        int64_t trace_send_pts = pkt_->pts;
        ret = avcodec_send_packet(dec_ctx_, pkt_);
        av_packet_unref(pkt_);
        if (ret == AVERROR(EAGAIN)) {
            // 理论上不会发生（上面已排空）；保守起见回到 drain 再试。
            if (trace_) trace_->on_send_eagain();
            continue;
        }
        if (ret < 0) {
            if (verbose_)
                fprintf(stderr, "%s送包失败: %s\n", prefix_.c_str(),
                        av_err(ret).c_str());
            continue;
        }
        if (trace_) trace_->on_packet_sent(trace_send_pts);
        // 关键帧标记只能由关键包置位，不能因后续非关键包清零：解码器送完关键包后
        // 往往先返回 EAGAIN，下一轮很快会再读/送一个非关键包，若在此处清零就会把
        // 尚未吐出的关键帧误标成非关键帧。bm 硬解实际用 pict_type，不依赖此标记。
        if (pkt_key) pending_key_frame_ = 1;
    }
}

bool VideoDecoder::reconnect() {
    if (reconnect_left_ <= 0) return false;
    if (trace_) trace_->note_reconnect();
    reconnect_left_--;
    av_usleep(backoff_us_);
    if (open_stream() == 0) {
        reconnect_left_ = max_reconnect_;
        backoff_us_ = backoff_initial_;   // 复位退避
        return true;
    }
    backoff_us_ = std::min<int64_t>(backoff_us_ * 2, 5000000);
    return false;
}

void VideoDecoder::dst_dims(int req_w, int req_h, int* w, int* h) const {
    // req_* <=0 时用源尺寸偶数化；用 src_* 作为基准（重连后可能变化）
    int dw = req_w > 0 ? req_w : (src_w_ & ~1);
    int dh = req_h > 0 ? req_h : (src_h_ & ~1);
    if (dw <= 0) dw = 2;
    if (dh <= 0) dh = 2;
    if (w) *w = dw;
    if (h) *h = dh;
}

bool VideoDecoder::ensure_sws(const AVFrame* src, AVPixelFormat fmt,
                              int dst_w, int dst_h) {
    if (!src) return false;
    const int src_w = src->width, src_h = src->height;
    // 懒创建 sws，src/dst 任一变化时重建（重连后分辨率可能变化）
    if (sws_ && sws_src_w_ == src_w && sws_src_h_ == src_h &&
        sws_src_fmt_ == (AVPixelFormat)src->format &&
        sws_dst_w_ == dst_w && sws_dst_h_ == dst_h && sws_dst_fmt_ == fmt)
        return true;
    // 注意：这里只能重建上下文，不能动 sws_buf_（convert_into 的 dst 可能
    // 就是调用方/上层的转换缓冲，free_sws() 会把它一起释放）。
    free_sws_ctx();
    sws_ = sws_getContext(src_w, src_h, (AVPixelFormat)src->format,
                          dst_w, dst_h, fmt, SWS_BILINEAR,
                          nullptr, nullptr, nullptr);
    if (!sws_) return false;
    sws_src_w_ = src_w; sws_src_h_ = src_h;
    sws_src_fmt_ = (AVPixelFormat)src->format;
    sws_dst_w_ = dst_w; sws_dst_h_ = dst_h;
    sws_dst_fmt_ = fmt;
    return true;
}

size_t VideoDecoder::converted_buffer_size(AVPixelFormat fmt, int req_w,
                                           int req_h) const {
    int dw = 0, dh = 0;
    dst_dims(req_w, req_h, &dw, &dh);
    const int sz = av_image_get_buffer_size(fmt, dw, dh, 32);
    return sz > 0 ? (size_t)sz : 0;
}

bool VideoDecoder::convert_into_bmcv(const AVFrame* src, AVPixelFormat fmt,
                                     int dst_w, int dst_h, uint8_t* dst,
                                     int dst_linesize) {
#ifdef SOPHON_DEC_HAVE_BMCV
    if (!csc_bmcv_enabled_ || csc_bmcv_failed_) return false;
    // 只接管 bm 硬解输出的 NV12 → 24 位 packed RGB/BGR。
    // 其他源格式（软解 YUV420P 等）或目标格式（如 JPEG 用的 YUVJ420P）走 swscale。
    if ((AVPixelFormat)src->format != AV_PIX_FMT_NV12) return false;
    bm_image_format_ext ofmt;
    if (fmt == AV_PIX_FMT_BGR24) ofmt = FORMAT_BGR_PACKED;
    else if (fmt == AV_PIX_FMT_RGB24) ofmt = FORMAT_RGB_PACKED;
    else return false;
    // VPP 要求宽高为偶数、行跨度为每像素字节数的整数倍（BGR/RGB 为 3）。
    const int sw = src->width, sh = src->height;
    const int ls0 = src->linesize[0], ls1 = src->linesize[1];
    if (sw <= 0 || sh <= 0 || (sw & 1) || (sh & 1)) return false;
    if (dst_w <= 0 || dst_h <= 0 || (dst_w & 1) || (dst_h & 1)) return false;
    if (ls0 <= 0 || ls1 <= 0 || !src->data[0] || !src->data[1]) return false;
    if (dst_linesize < dst_w * 3 || (dst_linesize % 3)) return false;

    if (!bmcv_) {
        bmcv_ = new BmcvCtx();
        if (bm_dev_request(&bmcv_->handle, device_id_) != BM_SUCCESS || !bmcv_->handle) {
            delete bmcv_;
            bmcv_ = nullptr;
            csc_bmcv_failed_ = true;
            return false;
        }
    }
    BmcvCtx* c = bmcv_;
    if (!c->in_ok || c->src_w != sw || c->src_h != sh || c->src_ls0 != ls0 ||
        c->src_ls1 != ls1 || c->dst_w != dst_w || c->dst_h != dst_h ||
        c->dst_fmt != (int)fmt || c->dst_ls != dst_linesize) {
        if (c->in_ok) { bm_image_destroy(c->in); c->in_ok = false; }
        if (c->out_ok) { bm_image_destroy(c->out); c->out_ok = false; }
        // 显式传入 FFmpeg 的行跨度，省掉一次 H2D 前的重排拷贝（跨度过小/不
        // 对齐时 bm_image_create 会失败，直接回退 swscale）。
        int istride[2] = {ls0, ls1};
        int ostride[1] = {dst_linesize};
        bm_image in{};
        if (bm_image_create(c->handle, sh, sw, FORMAT_NV12, DATA_TYPE_EXT_1N_BYTE,
                            &in, istride) != BM_SUCCESS) {
            csc_bmcv_failed_ = true;
            return false;
        }
        int got[3] = {0, 0, 0};
        bm_image_get_stride(in, got);
        if (got[0] != ls0 || got[1] != ls1 ||
            bm_image_alloc_dev_mem(in, BMCV_HEAP_ANY) != BM_SUCCESS) {
            bm_image_destroy(in);
            csc_bmcv_failed_ = true;
            return false;
        }
        bm_image out{};
        if (bm_image_create(c->handle, dst_h, dst_w, ofmt, DATA_TYPE_EXT_1N_BYTE,
                            &out, ostride) != BM_SUCCESS) {
            bm_image_destroy(in);
            csc_bmcv_failed_ = true;
            return false;
        }
        int ogot[3] = {0, 0, 0};
        bm_image_get_stride(out, ogot);
        if (ogot[0] != dst_linesize ||
            bm_image_alloc_dev_mem(out, BMCV_HEAP_ANY) != BM_SUCCESS) {
            bm_image_destroy(out);
            bm_image_destroy(in);
            csc_bmcv_failed_ = true;
            return false;
        }
        c->in = in; c->in_ok = true;
        c->out = out; c->out_ok = true;
        c->src_w = sw; c->src_h = sh;
        c->src_ls0 = ls0; c->src_ls1 = ls1;
        c->dst_w = dst_w; c->dst_h = dst_h;
        c->dst_fmt = (int)fmt; c->dst_ls = dst_linesize;
    }

    // 坐标颜色矩阵：与既有 swscale 路径保持一致。本仓库 sws_getContext 未
    // 显式指定 colorspace（等价 SWS_CS_DEFAULT=BT.601），所以这里 u 601；
    // 实测与 swscale 输出均值差约 1.5/255，不影响检测/分析。
    void* ibufs[2] = {src->data[0], src->data[1]};
    void* obufs[1] = {dst};
    if (bm_image_copy_host_to_device(c->in, ibufs) != BM_SUCCESS ||
        bmcv_image_vpp_convert(c->handle, 1, c->in, &c->out, nullptr,
                               BMCV_INTER_LINEAR) != BM_SUCCESS ||
        bm_image_copy_device_to_host(c->out, obufs) != BM_SUCCESS) {
        csc_bmcv_failed_ = true;   // 运行期失败：本次会话永久回退 swscale
        return false;
    }
    return true;
#else
    (void)src; (void)fmt; (void)dst_w; (void)dst_h; (void)dst; (void)dst_linesize;
    return false;
#endif
}

bool VideoDecoder::convert_into(const AVFrame* src, AVPixelFormat fmt,
                                int req_w, int req_h, uint8_t* dst,
                                int* linesize, int* out_w, int* out_h) {
    if (!src || !dst) return false;
    // 丢帧/乱序/重连切换等场景下个别帧格式可能异常，先校验避免崩溃
    if (!av_pix_fmt_desc_get((AVPixelFormat)src->format)) return false;
    if (!av_pix_fmt_desc_get(fmt)) return false;
    int dw = 0, dh = 0;
    dst_dims(req_w, req_h, &dw, &dh);
    // 注意：planar 输出（YUV420P/YUVJ420P/NV12 等）有多个平面，必须按格式计算
    // 总缓冲并按平面排布；bm 硬解源帧为 NV12（Y + interleaved UV 两个平面）。
    uint8_t* dd[4] = {nullptr, nullptr, nullptr, nullptr};
    int dl[4] = {0, 0, 0, 0};
    if (av_image_fill_arrays(dd, dl, dst, fmt, dw, dh, 32) < 0) return false;
    last_cvt_bmcv_ = false;
    // 优先硬件 CSC（VPP 核），CPU 只做 H2D/D2H；不适用则回退 swscale。
    if (convert_into_bmcv(src, fmt, dw, dh, dst, dl[0])) {
        last_cvt_bmcv_ = true;
        if (linesize) *linesize = dl[0];
        if (out_w) *out_w = dw;
        if (out_h) *out_h = dh;
        return true;
    }
    if (!ensure_sws(src, fmt, dw, dh)) return false;
    sws_scale(sws_, src->data, src->linesize, 0, src->height, dd, dl);
    if (linesize) *linesize = dl[0];
    if (out_w) *out_w = dw;
    if (out_h) *out_h = dh;
    return true;
}

bool VideoDecoder::convert(const AVFrame* src, AVPixelFormat fmt,
                           int req_w, int req_h,
                           const uint8_t** data, int* linesize,
                           int* out_w, int* out_h) {
    if (!src) return false;
    const size_t size = converted_buffer_size(fmt, req_w, req_h);
    if (!size) return false;
    if (sws_buf_size_ < size) {
        av_free(sws_buf_);
        sws_buf_ = (uint8_t*)av_malloc(size);   // av_malloc 保证 32 字节对齐
        if (!sws_buf_) { sws_buf_size_ = 0; return false; }
        sws_buf_size_ = size;
    }
    if (!convert_into(src, fmt, req_w, req_h, sws_buf_, linesize, out_w, out_h))
        return false;
    if (data) *data = sws_buf_;
    return true;
}
