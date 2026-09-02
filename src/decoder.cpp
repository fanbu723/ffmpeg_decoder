// =============================================================
// decoder.cpp — 共享解码核心 VideoDecoder 实现
//
// 被 ascend_decoder（CLI）与 py_ascend_decoder_bind（pybind11）共用，
// 避免两套程序各自维护一份「打开 RTSP / 选昇腾硬解 / 转换 / 重连」逻辑。
// =============================================================
#include "decoder.h"

#include <algorithm>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>

namespace {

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

// ============================================================
// 包级帧型过滤（decode_mode 真正生效的层）
// ------------------------------------------------------------
// 背景：h264_ascend/h265_ascend 等昇腾插件在 decode() 里把收到的每个包都直接
// hi_mpi_vdec_send_stream 送硬件，从不读取 avctx->skip_frame（已查插件源码确认）。
// 因此仅设 skip_frame 对硬解无效，VDEC 仍解全部 I/P/B → 单卡吞吐超限 → 延迟爬升。
//
// 这里在 read_frame 把包喂给 avcodec_send_packet 之前，按包内 NAL 判定帧型并丢弃：
//   - decode_mode_active_==1 (ip)：只留参考帧(I/P)，丢非参考帧(B)   → VDEC 少解 B
//   - decode_mode_active_==2 (i) ：只留关键帧(I)，丢 P/B             → VDEC 只解关键帧
// 判定依据（无需解析 slice 数据，只读 NAL 头）：
//   H.264: type5=IDR(关键)；type1 的 nal_ref_idc!=0=参考(P/I)、==0=非参考(B)。
//   H.265: IRAP(16-21)=关键帧；偶数 VCL(0/2/4/6/8...)=_N 非参考(B)、奇数=_R 参考。
// 只丢“确定可丢”的帧；SPS/PPS/SEI/AUD 及无法判定的 NAL 一律保留（不破坏解码）。
// 注意：丢包后仍需给后续包正常按 dts 顺序送解码器——插件按包计 dts，VDEC 按收到的
// 帧出图，只丢 B/非参考不会破坏 I/P 参考链，输出 I/P（或仅 I）帧即“少解”。
// ============================================================

// 判定单个 NAL 的帧型。
// 返回：0=非VCL/未知(保留)  1=关键帧(I)  2=参考帧(I/P)  3=非参考帧(B)
static int classify_nal(AVCodecID cid, const uint8_t* nal, int len) {
    if (!nal || len < 1) return 0;
    if (cid == AV_CODEC_ID_H264) {
        const uint8_t h = nal[0];
        const int type = h & 0x1F;
        const int ref_idc = (h >> 5) & 0x3;
        if (type == 5) return 1;                 // IDR
        if (type == 1) return (ref_idc != 0) ? 2 : 3;  // 非IDR slice: 参考P/非参考B
        return 0;                                // SPS/PPS/SEI/AUD 等
    } else if (cid == AV_CODEC_ID_HEVC) {
        if (len < 2) return 0;
        const int type = (nal[0] >> 1) & 0x3F;
        if (type >= 16 && type <= 23) return 1;  // IRAP(BLA/IDR/CRA/RSV)
        if (type <= 9) return ((type & 1) == 1) ? 2 : 3;  // TRAIL/TSA/STSA/RADL/RASL: R/N
        if (type <= 31) return 2;                // 其余保留 VCL：当参考保守保留
        return 0;                                // VPS/SPS/PPS/SEI/AUD 等
    }
    return 0;
}

// 判断某 AVPacket 是否应被丢弃（decode_mode_active_==1 丢 B；==2 丢 P/B）。
// codec: 解码器 codec_id；data/size: 包数据（可能 AnnexB 或长度前缀两种封装）。
// 保守策略：一个包可能含多个 NAL（如 AUD+SPS+PPS+IDR），只要有任一关键帧/参考帧
// 就保留；只有“全部是可丢的 B/非参考”才丢。无法识别的包一律保留。
static bool packet_should_drop(AVCodecID cid, int mode,
                               const uint8_t* data, int size) {
    if (mode != 1 && mode != 2) return false;
    if (cid != AV_CODEC_ID_H264 && cid != AV_CODEC_ID_HEVC) return false;
    if (!data || size < 4) return false;

    bool has_key = false;   // 含关键帧
    bool has_ref = false;   // 含参考帧(I/P)
    bool has_vcl = false;   // 含任何 VCL slice

    // Annex-B（00 00 01 / 00 00 00 01）遍历
    auto is_sc = [&](int p, int* clen) -> bool {
        if (p + 3 <= size && data[p] == 0 && data[p + 1] == 0 && data[p + 2] == 1) {
            *clen = 3;
            return true;
        }
        if (p + 4 <= size && data[p] == 0 && data[p + 1] == 0 &&
            data[p + 2] == 0 && data[p + 3] == 1) {
            *clen = 4;
            return true;
        }
        return false;
    };
    // AVCC（4 字节长度前缀）遍历
    auto walk = [&](const uint8_t* d, int n) {
        int pos = 0;
        while (pos + 4 <= n) {
            const uint32_t len =
                ((uint32_t)d[pos] << 24) | ((uint32_t)d[pos + 1] << 16) |
                ((uint32_t)d[pos + 2] << 8) | (uint32_t)d[pos + 3];
            pos += 4;
            if (len == 0 || pos + (int)len > n) break;
            const int k = classify_nal(cid, d + pos, (int)len);
            if (k == 1) { has_key = true; has_vcl = true; }
            else if (k == 2) { has_ref = true; has_vcl = true; }
            else if (k == 3) has_vcl = true;   // 仅 B
            pos += (int)len;
        }
    };

    // 判定封装：开头是起始码 → AnnexB；否则当作 AVCC 长度前缀
    int cl0 = 0;
    if (is_sc(0, &cl0)) {
        int p = 0;
        while (p + 3 <= size) {
            int clen = 0;
            if (!is_sc(p, &clen)) { p++; continue; }
            const int start = p + clen;
            int end = start;
            while (end + 3 <= size && !is_sc(end, &clen)) end++;
            if (end > start) {
                const int k = classify_nal(cid, data + start, end - start);
                if (k == 1) { has_key = true; has_vcl = true; }
                else if (k == 2) { has_ref = true; has_vcl = true; }
                else if (k == 3) has_vcl = true;
            }
            p = end;
        }
    } else {
        walk(data, size);
    }

    if (!has_vcl) return false;   // 无 VCL（纯参数/SEI/AUD）→ 保留
    if (mode == 2) return !has_key;          // 仅关键帧：非关键(P/B)全丢
    return (has_vcl && !has_key && !has_ref);  // ip：只有纯 B/非参考才丢
}

}  // namespace

VideoDecoder::VideoDecoder() {
    frame_ = av_frame_alloc();
}

VideoDecoder::~VideoDecoder() {
    close();
    av_frame_free(&frame_);
}

void VideoDecoder::set_transport(const std::string& t) { transport_ = t; }
void VideoDecoder::set_decoder_choice(DecoderChoice c) { choice_ = c; }
void VideoDecoder::set_device_id(int id) { device_id_ = id; }
void VideoDecoder::set_channel_id(int id) { channel_id_ = id; }
void VideoDecoder::set_decode_mode(int mode) {
    decode_mode_ = (mode < 0) ? -1 : (mode > 2 ? 2 : mode);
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
    net_inc();
    net_inited_ = true;
    if (open_stream() < 0) {
        if (err) err->assign("打开输入失败");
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
    if (dec_ctx_) { avcodec_free_context(&dec_ctx_); dec_ctx_ = nullptr; }
    if (ifmt_) { avformat_close_input(&ifmt_); ifmt_ = nullptr; }
    if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
    video_idx_ = -1;
    used_hw_ = false;
    decoder_name_ = "none";
}

void VideoDecoder::free_sws() {
    if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
    sws_src_w_ = sws_src_h_ = 0;
    sws_src_fmt_ = AV_PIX_FMT_NONE;
    sws_dst_w_ = sws_dst_h_ = 0;
    sws_dst_fmt_ = AV_PIX_FMT_NONE;
    if (sws_buf_) { av_free(sws_buf_); sws_buf_ = nullptr; }
    sws_buf_size_ = 0;
}

int VideoDecoder::open_decoder() {
    AVCodecParameters* par = ifmt_->streams[video_idx_]->codecpar;
    const AVCodec* hw = nullptr;
    const AVCodec* sw = avcodec_find_decoder(par->codec_id);
    if (par->codec_id == AV_CODEC_ID_H264)
        hw = avcodec_find_decoder_by_name("h264_ascend");
    else if (par->codec_id == AV_CODEC_ID_HEVC)
        hw = avcodec_find_decoder_by_name("h265_ascend");
    const bool force_sw = (choice_ == DecoderChoice::Sw);
    const bool force_hw = (choice_ == DecoderChoice::Hw);
    used_hw_ = false;

    // 解码帧型模式：0=全解(I/P/B) 1=仅I/P(丢B, AVDISCARD_NONREF) 2=仅关键帧I(AVDISCARD_NONKEY)。
    // 目的：降低 VDEC 实际解码帧数，46 路贴卡持续上限(~565fps/卡)时不漂移。
    // 优先级：程序 set_decode_mode() > 环境 PY_VIDEODEC_DECODE_MODE(all|ip|i / 0|1|2)
    //        > 旧开关 PY_VIDEODEC_SKIP_B=1(=ip) > 默认全解。
    // 注：软解路径确定生效；h264_ascend/h265_ascend 是否真采纳需盒子实测，
    // 若不采纳会立刻发现（每路帧数不减），届时改用“送解码器前丢 B 包”。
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
    decode_mode_active_ = (mode < 0) ? 0 : mode;    // 供 read_frame 包级过滤用
    const AVDiscard discard = (mode == 2) ? AVDISCARD_NONKEY
                            : (mode == 1) ? AVDISCARD_NONREF
                                          : AVDISCARD_NONE;
    if (mode == 1)
        fprintf(stderr, "%s[decode_mode] ip：送解码器前丢 B 帧（仅 I/P 送 VDEC）\n",
                prefix_.c_str());
    else if (mode == 2)
        fprintf(stderr, "%s[decode_mode] i：送解码器前丢 P/B（仅关键帧送 VDEC）\n",
                prefix_.c_str());

    // 尝试硬解（auto/hw 且存在 hw 解码器）
    if (!force_sw && hw) {
        // 高并发几十路同时初始化时，DVPP/VDEC 通道可能瞬时不足
        // （HiMpi create vdec channel failed），先带退避重试几次尽量保持硬解，
        // 多次仍失败才回退软解（auto）或退出（hw）。
        const int max_try = 4;                 // 1 次初始 + 3 次重试
        int ret = -1;
        for (int attempt = 0; attempt < max_try; ++attempt) {
            AVCodecContext* dc = avcodec_alloc_context3(hw);
            avcodec_parameters_to_context(dc, par);
            // LOW_DELAY 必须在 avcodec_open2 之前设置才会生效（解码器初始化时读取）
            dc->flags |= AV_CODEC_FLAG_LOW_DELAY;
            if (discard != AVDISCARD_NONE) dc->skip_frame = discard;  // 解码帧型 all/ip/i
            AVDictionary* copts = nullptr;
            av_dict_set(&copts, "device_id", std::to_string(device_id_).c_str(), 0);
            // 关键：显式指定 vdec channel_id。插件默认（不设）会让所有实例共用同一
            // channel id（常见为 0）→ 同一 device 上第 2 路硬解会因通道被占而
            // create 失败(-1610252284)，表现为"每 device 只能 1 路活跃"。
            // 多路并发时给每路分配不同的 channel_id 才能同时硬解（310P3 支持几十路）。
            if (channel_id_ >= 0)
                av_dict_set(&copts, "channel_id", std::to_string(channel_id_).c_str(), 0);
            ret = avcodec_open2(dc, hw, &copts);
            av_dict_free(&copts);
            if (ret == 0) {
                if (dc->pix_fmt == AV_PIX_FMT_NONE) dc->pix_fmt = AV_PIX_FMT_NV12;
                used_hw_ = true;
                dec_ctx_ = dc;
                return 0;
            }
            avcodec_free_context(&dc);
            if (attempt < max_try - 1) {
                const int64_t delay_us = 250000LL << attempt;   // 250/500/1000ms
                fprintf(stderr,
                        "%s昇腾硬解打开失败(%s)，%dms 后重试(%d/%d)...\n",
                        prefix_.c_str(), av_err(ret).c_str(),
                        (int)(delay_us / 1000), attempt + 1, max_try);
                av_usleep(delay_us);
            }
        }
        fprintf(stderr, "%s昇腾硬解打开失败(%s)，重试%d次仍失败，%s\n",
                prefix_.c_str(), av_err(ret).c_str(), max_try - 1,
                force_hw ? "退出" : "回退软解");
        if (force_hw) return -1;
    } else if (force_hw) {
        fprintf(stderr, "%s强制硬解但未找到 h264_ascend/h265_ascend\n",
                prefix_.c_str());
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
    dec_ctx_ = dc;
    return 0;
}

int VideoDecoder::open_stream() {
    close_stream();   // 释放上一次打开的残留
    AVFormatContext* i = nullptr;
    AVDictionary* opts = nullptr;
    int vidx = -1;

    // RTSP：tcp + 5s socket 超时。关键：不要设置 allowed_media_types ——
    // 保持默认（全部轨），否则海康 openUrl 网关会对"只 SETUP 视频轨"的
    // 会话在 PLAY 时返回 500。
    av_dict_set(&opts, "rtsp_transport", transport_.c_str(), 0);
    av_dict_set(&opts, "stimeout", "5000000", 0);   // 5 秒 socket 超时
    int ret = avformat_open_input(&i, input_.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        fprintf(stderr, "%s打开输入失败: %s\n", prefix_.c_str(),
                av_err(ret).c_str());
        return -1;
    }
    i->flags |= AVFMT_FLAG_NOBUFFER;   // 低延迟：减少解复用器内部缓冲
    for (unsigned k = 0; k < i->nb_streams; k++) {
        if (i->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            vidx = (int)k;
            break;
        }
    }
    if (vidx < 0) {
        fprintf(stderr, "%s未找到视频流\n", prefix_.c_str());
        avformat_close_input(&i);
        return -1;
    }
    // 是否需要流信息探测：本地文件/其它输入必须（时长/帧率/码率等）。
    // RTSP 的 SDP/fmtp 若已带宽高（sprop-parameter-sets / sprop-vps/sps/pps 被
    // 解析进 codecpar），可直接按 codecpar 打开解码器、无需 find_stream_info 的
    // “软解探测”（该探测用软解解码开头若干包，海康起始包非关键帧会刷屏 PPS/
    // cabac 报错）；但海康 openUrl 的 SDP 常【不带分辨率】（codecpar 宽高为 0），
    // 此时必须探测以拿到首帧 SPS 的宽高，否则 h264_ascend/h265_ascend 会因
    // 分辨率 0x0（Invalid argument）打不开而误回退软解。
    bool need_probe = !is_rtsp_;
    if (!need_probe) {
        const AVCodecParameters* p = i->streams[vidx]->codecpar;
        if (p->width <= 0 || p->height <= 0) need_probe = true;
    }
    if (need_probe) {
        if (avformat_find_stream_info(i, nullptr) < 0) {
            fprintf(stderr, "%s获取流信息失败\n", prefix_.c_str());
            avformat_close_input(&i);
            return -1;
        }
    }

    ifmt_ = i;
    video_idx_ = vidx;
    if (open_decoder() < 0) {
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
    return 0;
}

int VideoDecoder::read_frame() {
    if (!ifmt_ || !dec_ctx_) return 0;   // 未打开 / 已断开
    while (true) {
        int ret = av_read_frame(ifmt_, pkt_);
        if (ret < 0) {
            av_packet_unref(pkt_);
            // 读失败 = 流断开 / EOF：释放解码资源，调用方走 reconnect 或退出
            close_stream();
            return 0;
        }
        if (pkt_->stream_index != video_idx_) {
            av_packet_unref(pkt_);
            continue;
        }
        // 包级帧型过滤（ip/i 真正生效的层）：h264_ascend/h265_ascend 不读
        // skip_frame，必须在送解码器前直接丢 B / 非关键帧，VDEC 才真正少解。
        if (decode_mode_active_ == 1 || decode_mode_active_ == 2) {
            if (packet_should_drop(dec_ctx_->codec_id, decode_mode_active_,
                                   pkt_->data, pkt_->size)) {
                dropped_pkts_++;
                av_packet_unref(pkt_);
                continue;
            }
        }
        int sr = avcodec_send_packet(dec_ctx_, pkt_);
        av_packet_unref(pkt_);
        if (sr < 0) continue;
        while (avcodec_receive_frame(dec_ctx_, frame_) == 0) {
            return 1;
        }
    }
}

bool VideoDecoder::reconnect() {
    if (reconnect_left_ <= 0) return false;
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

bool VideoDecoder::convert(const AVFrame* src, AVPixelFormat fmt,
                           int req_w, int req_h,
                           const uint8_t** data, int* linesize,
                           int* out_w, int* out_h) {
    if (!src) return false;
    // 丢帧/乱序/重连切换等场景下个别帧格式可能异常，先校验避免 swscale 断言崩溃
    if (!av_pix_fmt_desc_get((AVPixelFormat)src->format)) return false;
    const int src_w = src->width, src_h = src->height;
    int dst_w = req_w > 0 ? req_w : (src_w & ~1);
    int dst_h = req_h > 0 ? req_h : (src_h & ~1);
    if (dst_w <= 0) dst_w = src_w & ~1;
    if (dst_h <= 0) dst_h = src_h & ~1;
    if (dst_w <= 0) dst_w = 2;
    if (dst_h <= 0) dst_h = 2;
    const AVPixFmtDescriptor* desc = av_pix_fmt_desc_get(fmt);
    if (!desc) return false;

    // 懒创建 sws，src/dst 任一变化时重建（重连后分辨率可能变化）
    if (!sws_ || sws_src_w_ != src_w || sws_src_h_ != src_h ||
        sws_src_fmt_ != src->format || sws_dst_w_ != dst_w ||
        sws_dst_h_ != dst_h || sws_dst_fmt_ != fmt) {
        free_sws();
        sws_ = sws_getContext(src_w, src_h, (AVPixelFormat)src->format,
                              dst_w, dst_h, fmt, SWS_BILINEAR,
                              nullptr, nullptr, nullptr);
        if (!sws_) return false;
        sws_src_w_ = src_w; sws_src_h_ = src_h;
        sws_src_fmt_ = (AVPixelFormat)src->format;
        sws_dst_w_ = dst_w; sws_dst_h_ = dst_h;
        sws_dst_fmt_ = fmt;
    }
    // 注意：planar 输出（YUV420P/YUVJ420P 等）有多个平面，必须按格式计算
    // 总缓冲并按平面排布，否则 sws_scale 写 U/V 平面时会越界。
    const size_t size = (size_t)av_image_get_buffer_size(fmt, dst_w, dst_h, 32);
    if (sws_buf_size_ < size) {
        av_free(sws_buf_);
        sws_buf_ = (uint8_t*)av_malloc(size);   // av_malloc 保证 32 字节对齐
        if (!sws_buf_) { sws_buf_size_ = 0; return false; }
        sws_buf_size_ = size;
    }
    uint8_t* dst[4] = {nullptr, nullptr, nullptr, nullptr};
    int dst_ls[4] = {0, 0, 0, 0};
    if (av_image_fill_arrays(dst, dst_ls, sws_buf_, fmt, dst_w, dst_h, 32) < 0)
        return false;
    sws_scale(sws_, src->data, src->linesize, 0, src_h, dst, dst_ls);
    if (data) *data = sws_buf_;
    if (linesize) *linesize = dst_ls[0];
    if (out_w) *out_w = dst_w;
    if (out_h) *out_h = dst_h;
    return true;
}
