// =============================================================
// decoder.cpp — 共享解码核心 VideoDecoder 实现
//
// 被 nvidia_decoder（CLI）与 py_nvidia_decoder_bind（pybind11）共用，
// 避免两套程序各自维护一份「打开 RTSP / 选 NVIDIA NVDEC 硬解 / 转换 / 重连」逻辑。
// =============================================================
#include "decoder.h"

#include <algorithm>
#include <cmath>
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

// 按编码类型返回 NVIDIA CUVID 硬解解码器名（FFmpeg nvdec/cuvid，底层 NVDEC）。
// 实际是否存在由 avcodec_find_decoder_by_name() 判定（取决于 FFmpeg 编译选项
// 与驱动），不支持或未编译时返回 nullptr 并回退软解。
const char* nvidia_decoder_name(AVCodecID id) {
    switch (id) {
        case AV_CODEC_ID_H264:       return "h264_cuvid";
        case AV_CODEC_ID_HEVC:       return "hevc_cuvid";
        case AV_CODEC_ID_MPEG4:      return "mpeg4_cuvid";
        case AV_CODEC_ID_MPEG2VIDEO: return "mpeg2_cuvid";
        case AV_CODEC_ID_MPEG1VIDEO: return "mpeg1_cuvid";
        case AV_CODEC_ID_VC1:        return "vc1_cuvid";
        case AV_CODEC_ID_VP8:        return "vp8_cuvid";
        case AV_CODEC_ID_VP9:        return "vp9_cuvid";
#ifdef AV_CODEC_ID_AV1
        case AV_CODEC_ID_AV1:        return "av1_cuvid";
#endif
        case AV_CODEC_ID_MJPEG:      return "mjpeg_cuvid";
        default:                     return nullptr;
    }
}

}  // namespace

VideoDecoder::VideoDecoder() {
    frame_ = av_frame_alloc();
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
    c.channel_id = -1;   // NVDEC 无 channel_id 概念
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
    sparse_tail_ = (tail < 0) ? -1 : tail;
    tail_left_ = 0;
    prev_key_pts_ = AV_NOPTS_VALUE;
}
void VideoDecoder::set_target_fps(double fps) {
    target_fps_ = (fps > 0.0) ? fps : 0.0;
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
    if (trace_) trace_sync_context();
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
    draining_ = false;
    flush_pending_ = false;
    pkt_pending_ = false;
    pending_key_frame_ = 0;
    last_pkt_key_ = false;
    // 稀疏解码运行态复位（配置 keyframe_only_/sparse_tail_/target_fps_ 保留）。
    tail_left_ = 0;
    prev_key_pts_ = AV_NOPTS_VALUE;
    if (trace_) trace_->on_stream_reset();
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
    const char* hw_name = nvidia_decoder_name(par->codec_id);
    if (hw_name) hw = avcodec_find_decoder_by_name(hw_name);
    const bool force_sw = (choice_ == DecoderChoice::Sw);
    const bool force_hw = (choice_ == DecoderChoice::Hw);
    used_hw_ = false;

    // 解码帧型模式：0=全解(I/P/B) 1=仅I/P(丢B) 2=仅关键帧I。
    // 目的：降低 NVDEC 实际解码帧数；低频取帧场景也可用解码层稀疏（decode_mode=2）。
    // 优先级：程序 set_decode_mode() > 环境 PY_VIDEODEC_DECODE_MODE(all|ip|i / 0|1|2)
    //        > 旧开关 PY_VIDEODEC_SKIP_B=1(=ip) > 默认全解。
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
    const AVDiscard discard = (mode == 2) ? AVDISCARD_NONKEY
                            : (mode == 1) ? AVDISCARD_NONREF
                                          : AVDISCARD_NONE;
    if (mode == 1)
        fprintf(stderr, "%s[decode_mode] ip：跳过非参考帧(B)，仅解 I/P\n",
                prefix_.c_str());
    else if (mode == 2)
        fprintf(stderr, "%s[decode_mode] i：仅解关键帧(I)\n", prefix_.c_str());

    // 尝试硬解（auto/hw 且存在对应 CUVID 解码器）
    if (!force_sw && hw) {
        // 并发启动/驱动瞬时资源不足时，先带退避重试几次尽量保持硬解，
        // 多次仍失败才回退软解（auto）或退出（hw）。
        const int max_try = 3;                 // 1 次初始 + 2 次重试
        int ret = -1;
        const AVRational stream_tb = ifmt_->streams[video_idx_]->time_base;
        for (int attempt = 0; attempt < max_try; ++attempt) {
            AVCodecContext* dc = avcodec_alloc_context3(hw);
            avcodec_parameters_to_context(dc, par);
            // cuvid 需要 pkt_timebase 才能正确换算帧 PTS（否则警告 Invalid pkt_timebase）
            dc->pkt_timebase = stream_tb;
            // LOW_DELAY 必须在 avcodec_open2 之前设置才会生效（解码器初始化时读取）
            dc->flags |= AV_CODEC_FLAG_LOW_DELAY;
            if (discard != AVDISCARD_NONE) dc->skip_frame = discard;  // 解码帧型 all/ip/i
            AVDictionary* copts = nullptr;
            // 多卡时按 device_id 指定 NVDEC 使用的 GPU（cuvid 的 gpu 选项，0 起）。
            if (device_id_ >= 0)
                av_dict_set(&copts, "gpu", std::to_string(device_id_).c_str(), 0);
            ret = avcodec_open2(dc, hw, &copts);
            av_dict_free(&copts);
            if (ret == 0) {
                // cuvid 默认协商为 NV12（8bit）/P010/P016（10/12bit）；
                // 极少数版本未指定时兜底 NV12。
                if (dc->pix_fmt == AV_PIX_FMT_NONE) dc->pix_fmt = AV_PIX_FMT_NV12;
                used_hw_ = true;
                dec_ctx_ = dc;
                return 0;
            }
            avcodec_free_context(&dc);
            if (attempt < max_try - 1) {
                const int64_t delay_us = 200000LL << attempt;   // 200/400ms
                fprintf(stderr,
                        "%sNVIDIA 硬解打开失败(%s)，%dms 后重试(%d/%d)...\n",
                        prefix_.c_str(), av_err(ret).c_str(),
                        (int)(delay_us / 1000), attempt + 1, max_try);
                av_usleep(delay_us);
            }
        }
        fprintf(stderr, "%sNVIDIA 硬解打开失败(%s)，重试%d次仍失败，%s\n",
                prefix_.c_str(), av_err(ret).c_str(), max_try - 1,
                force_hw ? "退出" : "回退软解");
        if (force_hw) return -1;
    } else if (force_hw) {
        fprintf(stderr, "%s强制硬解但未找到 NVIDIA CUVID 解码器（%s）\n",
                prefix_.c_str(), hw_name ? hw_name : "无对应编码");
        return -1;
    }

    if (!sw) return -1;
    AVCodecContext* dc = avcodec_alloc_context3(sw);
    avcodec_parameters_to_context(dc, par);
    dc->pkt_timebase = ifmt_->streams[video_idx_]->time_base;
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
    // 会话在 PLAY 时返回 500。FFmpeg 6.x 的 RTSP socket 超时选项是 timeout
    // （stimeout 在 6.x 已移除/告警），这里按主要版本选择。
    av_dict_set(&opts, "rtsp_transport", transport_.c_str(), 0);
    av_dict_set(&opts, "timeout", "5000000", 0);   // 5 秒 socket 超时（微秒）
    int ret = avformat_open_input(&i, input_.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        fprintf(stderr, "%s打开输入失败: %s\n", prefix_.c_str(),
                av_err(ret).c_str());
        return -1;
    }
    // 低延迟：减少解复用器内部缓冲。仅对实时流有意义；本地 mp4/mov 若也设该标志，
    // 解复用器会跳过“按 DTS 排序”的包缓冲，带 B 帧的码流会以 PTS 顺序送出，
    // 硬解因参考帧顺序错乱大量丢帧（实测 50 帧只出 20 帧）。故仅 RTSP 设置。
    if (is_rtsp_) i->flags |= AVFMT_FLAG_NOBUFFER;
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
    // 但海康 openUrl 的 SDP 常【不带分辨率】（codecpar 宽高为 0），
    // 此时必须探测以拿到首帧 SPS 的宽高，否则 CUVID 解码器会因
    // 分辨率 0x0 打不开而误回退软解。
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
        // 1) 先尝试取一帧。NVDEC/CUVID 与软解均可能有内部延迟：包送进去后帧
        //    要稍后才产出。send_packet 内部已消费的包所产出的帧会缓存在
        //    FFmpeg 的 buffer_frame 里，这里取走即可，避免尾帧堆在解码器里丢失。
        int r = avcodec_receive_frame(dec_ctx_, frame_);
        if (r == 0) {
            // 插件不填 key_frame，用“关键包之后取到的第一帧”近似标记。
            last_pkt_key_ = (pending_key_frame_ > 0);
            if (pending_key_frame_ > 0) pending_key_frame_ = 0;
            if (trace_)
                trace_->on_frame_received(frame_->pts, (int)frame_->pict_type,
                                         last_pkt_key_, trace_tb_sec, trace_live);
            return 1;
        }
        if (r == AVERROR_EOF) {            // flush 完成，尾帧已排空
            close_stream();
            return 0;
        }
        if (r != AVERROR(EAGAIN)) {
            // 坏包/解码出错：不直接断流，记录后继续取下一帧（与送包解耦）。
            if (verbose_)
                fprintf(stderr, "%s解码错误: %s\n", prefix_.c_str(),
                        av_err(r).c_str());
        }

        if (draining_) {
            if (!flush_pending_) {         // 已经 flush 且再取不到帧
                close_stream();
                return 0;
            }
            // flush(NULL) 上轮因 EAGAIN 未送出，此时输入已腾空，重试。
            int fr = avcodec_send_packet(dec_ctx_, nullptr);
            if (fr == AVERROR(EAGAIN)) continue;   // 下轮再 receive 后重试
            if (fr < 0 && fr != AVERROR_EOF) {
                if (verbose_)
                    fprintf(stderr, "%sflush 失败: %s\n", prefix_.c_str(),
                            av_err(fr).c_str());
            }
            flush_pending_ = false;
            continue;
        }

        // 2) 供货：优先重发上轮因 EAGAIN 未送出的包，否则读下一个视频包。
        if (!pkt_pending_) {
            double trace_demux_t0 = trace_ ? trace_->now_rel() : 0.0;
            int ret = av_read_frame(ifmt_, pkt_);
            double trace_demux_ms = trace_ ? trace_->now_rel() - trace_demux_t0 : 0.0;
            if (ret == AVERROR_EOF) {
                // 本地文件尾（RTSP 服务端正常收流也可能到此）：不能直接关流，
                // 否则解码器内部尚未产出的帧会全部丢弃。先 flush 解码器
                // （送 NULL 包），再逐帧排空，直到 receive 返回 AVERROR_EOF。
                if (verbose_)
                    fprintf(stderr, "%s解复用 EOF，flush 解码器排空尾帧\n",
                            prefix_.c_str());
                draining_ = true;
                pending_key_frame_ = 0;
                int fr = avcodec_send_packet(dec_ctx_, nullptr);
                // EAGAIN：bsf 里还有包未消费，下轮先 receive 腾空再重发 flush。
                flush_pending_ = (fr == AVERROR(EAGAIN));
                continue;
            }
            if (ret < 0) {
                // 读失败 = 断流：释放解码资源，调用方走 reconnect 或退出
                if (verbose_)
                    fprintf(stderr, "%s读包失败（断流）: %s\n", prefix_.c_str(),
                            av_err(ret).c_str());
                av_packet_unref(pkt_);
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

            // 解复用层稀疏解码：低帧率取帧场景下只放行关键帧及其后 tail 个
            // P 帧，其余包直接丢弃，显著降低 NVDEC 解码负载；每段都从关键帧
            // 起解，参考链完整。
            if (keyframe_only_) {
                const bool k = (pkt_->flags & AV_PKT_FLAG_KEY) != 0;
                if (k) {
                    if (sparse_tail_ < 0) {
                        // 自动：用相邻关键包 PTS 间隔测 GOP，按 target_fps
                        // 算每 GOP 保留帧数 N=ceil(target_fps*GOP)+1，
                        // tail=N-1。首个关键帧尚无 GOP 估计，先只解关键帧。
                        if (pkt_->pts != AV_NOPTS_VALUE &&
                            prev_key_pts_ != AV_NOPTS_VALUE) {
                            const AVRational tb =
                                ifmt_->streams[video_idx_]->time_base;
                            const double gop =
                                (pkt_->pts - prev_key_pts_) * av_q2d(tb);
                            if (gop > 0.0 && gop < 30.0) {
                                int n = (target_fps_ > 0.0)
                                            ? (int)std::ceil(target_fps_ * gop - 1e-6) + 1
                                            : 1;
                                if (n < 1) n = 1;
                                tail_left_ = n - 1;
                            } else {
                                tail_left_ = 0;
                            }
                        } else {
                            tail_left_ = 0;
                        }
                    } else {
                        tail_left_ = sparse_tail_;
                    }
                    if (pkt_->pts != AV_NOPTS_VALUE) prev_key_pts_ = pkt_->pts;
                } else if (tail_left_ > 0) {
                    --tail_left_;
                } else {
                    av_packet_unref(pkt_);   // 稀疏间隔内的非关键包：丢弃
                    if (trace_) trace_->on_sparse_drop();
                    continue;
                }
            }
            pkt_pending_ = true;
        }

        // 3) 送包。EAGAIN 表示解码器输入暂时满（buffer_frame 尚有帧未取走），
        //    必须保留本包、下次先 receive 腾空再重试，否则会丢包（实测快速
        //    读文件时每几十帧丢 1 帧）。
        int64_t trace_send_pts = trace_ ? pkt_->pts : AV_NOPTS_VALUE;
        int sr = avcodec_send_packet(dec_ctx_, pkt_);
        if (sr == AVERROR(EAGAIN)) {
            if (trace_) trace_->on_send_eagain();
            continue;   // 保留 pkt_，下轮重试
        }
        if (sr < 0) {
            if (verbose_)
                fprintf(stderr, "%s送包失败: %s\n", prefix_.c_str(),
                        av_err(sr).c_str());
            pkt_pending_ = false;
            av_packet_unref(pkt_);
            continue;
        }
        if (trace_) trace_->on_packet_sent(trace_send_pts);
        // 关键帧标记只能由关键包置位，不被后续非关键包清零：插件送完关键包后
        // 往往还取不到帧（异步），此时若清零会把该关键帧误标成非关键帧。
        if (pkt_->flags & AV_PKT_FLAG_KEY) pending_key_frame_ = 1;
        pkt_pending_ = false;
        av_packet_unref(pkt_);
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
