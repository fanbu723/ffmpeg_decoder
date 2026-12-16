// =============================================================
// sophon_decoder — 基于 FFmpeg 的 Sophon VPU 硬解码取帧工具
//
// 使用 Sophon 硬件解码器（h264_bm / hevc_bm，底层 BM VPU）解码本地视频或
// RTSP 流，按“保存时刻”命名，把画面保存为 JPEG 图片到本地目录。
// JPEG 优先用 Sophon 硬件编码器 jpeg_bm（JPU，非 DMA 输入），不可用时回退软 mjpeg。
//
// 解码核心（打开/硬解/重连/转换）见 decoder.h / decoder.cpp，
// 与 py_videodec 共用；本文件只负责 CLI 参数解析、JPEG 编码与存图。
//
// 用法示例：
//   sophon_decoder -i input.mp4                 # 本地文件，每秒存 1 张
//   sophon_decoder -i rtsp://ip:8554/live -o s  # RTSP 流，存到 s/
//   sophon_decoder -i input.mp4 -f 0 -n 10      # 保存前 10 帧（每帧都存）
//   sophon_decoder -i input.mp4 --hw            # 强制 bm 硬解
// =============================================================
#include "decoder.h"

#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <chrono>
#include <ctime>
#include <csignal>
#include <sys/stat.h>
#include <sys/types.h>

static volatile int keep_running = 1;
void signal_handler(int sig) {
    if (sig == SIGINT || sig == SIGTERM) keep_running = 0;
}

static void print_help(const char* prog) {
    printf(
        "用法: %s -i <输入> [选项]\n"
        "基于 FFmpeg/Sophon VPU 的硬解码取帧工具：解码后按保存时间命名保存 JPEG 图片。\n"
        "\n"
        "必填:\n"
        "  -i <input>      输入：本地视频文件 或 rtsp:// 地址\n"
        "可选:\n"
        "  -o <dir>        图片保存目录（自动创建，默认 captures）\n"
        "  -f <sec>        保存间隔秒数，0 = 每帧都保存（默认 1）\n"
        "  -n <count>      最多保存张数，0 = 不限（默认 0）\n"
        "  -q <1-31>       JPEG 质量，越小越清晰（默认 2）\n"
        "  -t <tcp|udp>    RTSP 传输协议（默认 tcp）\n"
        "  --hw            强制使用 bm 硬件解码器（找不到则报错退出）\n"
        "  --sw            强制软解（用于对比验证）\n"
        "  --device-id <id> Sophon 设备索引（bm sophon_idx，SoC 恒 0）\n"
        "  --core-id <id>  指定 VPU 解码核 core_idx（1684X 最大 1，默认自动）\n"
        "  --key-only      只解关键帧（解复用层丢弃非关键包，省解码/降延迟）\n"
        "  --sparse-tail <n> 每关键帧后额外解的 P 帧数；默认 -1=自动（未给 target_fps 时等价只解关键帧）\n"
        "  -v              详细日志\n"
        "  -h, --help      显示帮助\n",
        prog);
}

static bool mkdir_p(const std::string& path) {
    std::string cur;
    for (size_t i = 0; i <= path.size(); i++) {
        if (i == path.size() || path[i] == '/') {
            if (!cur.empty()) ::mkdir(cur.c_str(), 0755);
            if (i < path.size()) cur += path[i];
        } else {
            cur += path[i];
        }
    }
    return true;
}

// 按保存时刻生成文件名：outdir/YYYYMMDD_HHMMSS_mmm_seq.jpg
static void make_timestamp_name(char* buf, size_t n, const char* dir, int seq) {
    auto now = std::chrono::system_clock::now();
    std::time_t sec = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()) % 1000;
    std::tm* tmv = std::localtime(&sec);
    snprintf(buf, n, "%s/%04d%02d%02d_%02d%02d%02d_%03d_%04d.jpg",
             dir, tmv->tm_year + 1900, tmv->tm_mon + 1, tmv->tm_mday,
             tmv->tm_hour, tmv->tm_min, tmv->tm_sec, (int)ms.count(), seq);
}

// 取当前墙钟时间字符串 HH:MM:SS.mmm
static void format_time(char* buf, size_t n) {
    auto now = std::chrono::system_clock::now();
    std::time_t sec = std::chrono::system_clock::to_time_t(now);
    auto ms = std::chrono::duration_cast<std::chrono::milliseconds>(
                  now.time_since_epoch()) % 1000;
    std::tm* tmv = std::localtime(&sec);
    snprintf(buf, n, "%02d:%02d:%02d.%03d",
             tmv->tm_hour, tmv->tm_min, tmv->tm_sec, (int)ms.count());
}

// ---- CLI 特有：JPEG 编码器（解码核心不关心存图格式） ----
// 注意：重连后分辨率可能变化，必须重新 init_jpeg。
static AVCodecContext* g_jctx = nullptr;
static AVFrame* g_out_frame = nullptr;
static AVPixelFormat g_jfmt = AV_PIX_FMT_NONE;
static int g_jw = 0, g_jh = 0;
static bool g_jhw = false;   // 是否用了 Sophon 硬件 JPEG 编码器 jpeg_bm

static void free_jpeg() {
    avcodec_free_context(&g_jctx);
    av_frame_free(&g_out_frame);
    g_jfmt = AV_PIX_FMT_NONE;
    g_jhw = false;
}

// 按当前解码分辨率初始化 JPEG 编码器与输出帧。
// 优先 Sophon 硬件编码器 jpeg_bm（JPU），失败则回退软 mjpeg。
// 质量参数 quality 为 1-31（越小越清晰，兼容旧 CLI 语义）；
// jpeg_bm 用 qf=0-100（越大越清晰），这里做线性换算。
static int open_jpeg(bool hw, int quality) {
    const AVCodec* jenc =
        hw ? avcodec_find_encoder_by_name("jpeg_bm") : nullptr;
    if (hw && !jenc) return -1;
    if (!jenc) jenc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!jenc) return -1;

    AVDictionary* opts = nullptr;
    AVCodecContext* ctx = avcodec_alloc_context3(jenc);
    ctx->width = g_jw;
    ctx->height = g_jh;
    ctx->time_base = {1, 25};
    if (hw) {
        // 输入是 swscale 输出的 CPU 内存，不是 dma-buf，必须置 0。
        av_dict_set(&opts, "is_dma_buffer", "0", 0);
        int qf = 100 - (quality - 1) * 3;   // 1->100, 31->~10
        if (qf < 1) qf = 1;
        if (qf > 98) qf = 98;
        char b[16];
        snprintf(b, sizeof(b), "%d", qf);
        av_dict_set(&opts, "qf", b, 0);
        ctx->pix_fmt = AV_PIX_FMT_YUVJ420P;   // jpeg_bm 支持的输入格式
    } else {
        ctx->pix_fmt = jenc->pix_fmts ? jenc->pix_fmts[0] : AV_PIX_FMT_YUVJ420P;
        ctx->qmin = 2;
        ctx->qmax = quality;                // 1-31，越小越清晰
    }
    int r = avcodec_open2(ctx, jenc, &opts);
    av_dict_free(&opts);
    if (r < 0) {
        avcodec_free_context(&ctx);
        return -1;
    }
    g_jctx = ctx;
    g_jfmt = ctx->pix_fmt;
    g_jhw = hw;
    return 0;
}

static int init_jpeg(VideoDecoder* dec, int quality) {
    free_jpeg();
    if (quality < 1) quality = 1;
    if (quality > 31) quality = 31;
    g_jw = dec->src_width() & ~1;      // JPEG 需要偶数宽高
    g_jh = dec->src_height() & ~1;
    if (g_jw <= 0) g_jw = 2;
    if (g_jh <= 0) g_jh = 2;

    // 优先硬件 JPEG；失败（无设备/格式不支持）静默回退软件 mjpeg。
    if (open_jpeg(/*hw=*/true, quality) < 0) {
        if (open_jpeg(/*hw=*/false, quality) < 0) {
            fprintf(stderr, "打开 JPEG 编码器失败\n");
            free_jpeg();
            return -1;
        }
    }
    g_out_frame = av_frame_alloc();
    g_out_frame->format = g_jfmt;
    g_out_frame->width = g_jw;
    g_out_frame->height = g_jh;
    // data/linesize 由 save_frame 用 av_image_fill_arrays 指向 decoder 转换缓冲
    return 0;
}

struct SaveTiming {
    double conv_ms = -1.0;
    double encode_ms = -1.0;
    double write_ms = -1.0;
    double save_ms = -1.0;
};

static double ms_since(std::chrono::steady_clock::time_point t0) {
    return std::chrono::duration<double, std::milli>(
               std::chrono::steady_clock::now() - t0)
        .count();
}

// 把一帧转码成 JPEG 并写入文件
static int save_frame(VideoDecoder* dec, const AVFrame* frame,
                      const std::string& outdir, int seq, AVPacket* jpkt,
                      SaveTiming* timing = nullptr) {
    const auto t_save0 = std::chrono::steady_clock::now();
    const uint8_t* data = nullptr;
    int linesize = 0, ow = 0, oh = 0;
    const auto t_conv0 = std::chrono::steady_clock::now();
    if (!dec->convert(frame, g_jfmt, g_jw, g_jh, &data, &linesize, &ow, &oh)) {
        if (timing) timing->save_ms = ms_since(t_save0);
        return -1;
    }
    const double conv_ms = ms_since(t_conv0);
    // 注意：与 decoder.convert() 一致用 32 字节对齐计算 linesize，
    // 否则宽不是 32 倍数时与真实 stride 不一致会导致花屏/越界。
    av_image_fill_arrays(g_out_frame->data, g_out_frame->linesize,
                         const_cast<uint8_t*>(data), g_jfmt, g_jw, g_jh, 32);
    const auto t_send0 = std::chrono::steady_clock::now();
    if (avcodec_send_frame(g_jctx, g_out_frame) < 0) {
        if (timing) {
            timing->conv_ms = conv_ms;
            timing->save_ms = ms_since(t_save0);
        }
        return -1;
    }
    int wrote = 0;
    int ret;
    double enc_ms = ms_since(t_send0), write_ms = 0.0;
    for (;;) {
        const auto t_recv0 = std::chrono::steady_clock::now();
        ret = avcodec_receive_packet(g_jctx, jpkt);
        enc_ms += ms_since(t_recv0);
        if (ret != 0) break;
        const auto t_write0 = std::chrono::steady_clock::now();
        char name[512];
        make_timestamp_name(name, sizeof(name), outdir.c_str(), seq);
        FILE* f = fopen(name, "wb");
        if (f) {
            fwrite(jpkt->data, 1, jpkt->size, f);
            fclose(f);
            wrote++;
            // 打印保存时刻（与推流画面水印同格式 HH:MM:SS.mmm），
            // 与画面里的水印时间对比即可得到端到端延迟
            char tb[32];
            format_time(tb, sizeof(tb));
            fprintf(stderr, "\n[保存] %s → %s\n", tb, name);
        }
        write_ms += ms_since(t_write0);
        av_packet_unref(jpkt);
    }
    if (timing) {
        timing->conv_ms = conv_ms;
        timing->encode_ms = enc_ms;
        timing->write_ms = write_ms;
        timing->save_ms = ms_since(t_save0);
    }
    return wrote ? 0 : -1;
}

int main(int argc, char* argv[]) {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    // ---------- 参数解析（手动解析，无第三方依赖） ----------
    std::string input, outdir = "captures", transport = "tcp";
    int interval_s = 1, max_saves = 0, quality = 2, reconnect_n = 3;
    int device_id = 0;                     // Sophon 设备索引（SoC 恒 0）
    int core_id = -1;                      // VPU 解码核，<0 = 自动
    int sparse_tail = -1;
    bool key_only = false, force_hw = false, force_sw = false, verbose = false;

    for (int i = 1; i < argc; i++) {
        std::string a = argv[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= argc) { fprintf(stderr, "缺少 %s 的参数\n", name); exit(1); }
            return argv[++i];
        };
        if (a == "-i") input = next("-i");
        else if (a == "-o") outdir = next("-o");
        else if (a == "-f") interval_s = atoi(next("-f").c_str());
        else if (a == "-n") max_saves = atoi(next("-n").c_str());
        else if (a == "-q") quality = atoi(next("-q").c_str());
        else if (a == "-t") transport = next("-t");
        else if (a == "--hw") force_hw = true;
        else if (a == "--sw") force_sw = true;
        else if (a == "--device-id") device_id = atoi(next("--device-id").c_str());
        else if (a == "--core-id") core_id = atoi(next("--core-id").c_str());
        else if (a == "--key-only") key_only = true;
        else if (a == "--sparse-tail") sparse_tail = atoi(next("--sparse-tail").c_str());
        else if (a == "-v") verbose = true;
        else if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        else { fprintf(stderr, "未知参数: %s\n", a.c_str()); print_help(argv[0]); return 1; }
    }
    if (input.empty()) {
        fprintf(stderr, "请用 -i 指定输入视频或 RTSP 地址\n");
        print_help(argv[0]);
        return 1;
    }

    // ---------- 解码器：共享核心 VideoDecoder ----------
    VideoDecoder decoder;
    decoder.set_transport(transport);
    decoder.set_decoder_choice(force_sw   ? DecoderChoice::Sw
                               : force_hw ? DecoderChoice::Hw
                                          : DecoderChoice::Auto);
    decoder.set_device_id(device_id);
    decoder.set_channel_id(core_id);
    if (key_only) decoder.set_keyframe_only(true, sparse_tail);
    decoder.set_verbose(verbose);
    decoder.set_max_reconnect(reconnect_n);
    decoder.set_backoff_us(0);   // CLI 原行为：断流立即重连，无退避

    mkdir_p(outdir);
    fprintf(stderr, "保存目录: %s\n", outdir.c_str());

    std::string open_err;
    if (!decoder.open(input, &open_err)) {
        fprintf(stderr, "%s\n", open_err.empty() ? "打开输入失败" : open_err.c_str());
        return 1;
    }
    if (init_jpeg(&decoder, quality) < 0) return 1;
    fprintf(stderr, "分辨率: %dx%d | 解码器: %s(%s) | JPEG: %s\n",
            decoder.src_width(), decoder.src_height(), decoder.decoder_name(),
            decoder.used_hw() ? "hard" : "soft", g_jhw ? "jpeg_bm" : "mjpeg");

    AVPacket* jpkt = av_packet_alloc();
    int64_t start = 0, last_save = 0, last_progress = 0;
    int64_t decoded = 0, saved = 0;
    int64_t decode_us = 0;              // 累计解码耗时（微秒，仅统计解码调用本身）
    int64_t t_dec0 = 0;                 // 单次解码计时起点
    int seq = 0;
    bool finished = false;

    const bool is_rtsp = decoder.is_rtsp();
    const bool tracing = decoder.trace_enabled();
    start = av_gettime();
    {
        char tbuf[32];
        format_time(tbuf, sizeof(tbuf));
        fprintf(stderr, "%s 开始解码（Ctrl+C 停止）...\n", tbuf);
    }

    // ---------- 主循环：读帧 → 硬解 → 按间隔存图 ----------
    while (keep_running && !finished) {
        // 未打开（断流 / EOF）→ 重连或退出
        if (!decoder.opened()) {
            if (!is_rtsp || !keep_running) break;
            free_jpeg();
            fprintf(stderr, "\n[重连] 第 %d 次重连...\n",
                    reconnect_n - decoder.reconnect_left() + 1);
            if (decoder.reconnect()) {
                if (init_jpeg(&decoder, quality) < 0) break;
                fprintf(stderr, "重连成功\n");
                continue;
            }
            if (decoder.reconnect_left() <= 0) {
                fprintf(stderr, "重连失败，退出\n");
                break;
            }
            continue;   // 预算未耗尽，退避后继续尝试
        }

        const auto trace_loop_t0 = tracing ? std::chrono::steady_clock::now()
                                            : std::chrono::steady_clock::time_point{};
        t_dec0 = av_gettime();                  // 记录解码开始时刻
        int r = decoder.read_frame();
        if (r != 1) {   // 断流 / EOF：解码资源已由 read_frame 释放
            free_jpeg();
            continue;
        }
        const AVFrame* frame = decoder.frame();
        decoded++;
        int64_t now = av_gettime();
        SaveTiming st;
        bool saved_this = false;
        bool need_save = (interval_s <= 0) ||
                         (now - last_save >= (int64_t)interval_s * 1000000);
        if (need_save && (max_saves == 0 || saved < (int64_t)max_saves)) {
            last_save = now;
            if (save_frame(&decoder, frame, outdir, seq, jpkt, &st) == 0) {
                saved_this = true;
                saved++;
                seq++;
                if (max_saves > 0 && saved >= (int64_t)max_saves) {
                    fprintf(stderr, "\n已保存 %lld 张，达到上限，停止\n",
                            (long long)saved);
                    finished = true;
                }
            }
        }
        if (now - last_progress >= 1000000) {
            const double dec_ms = decoded ? (double)decode_us / decoded / 1000.0 : 0.0;
            const double dec_fps = decode_us ? (double)decoded * 1000000.0 / decode_us : 0.0;
            char tbuf[32];
            format_time(tbuf, sizeof(tbuf));
            fprintf(stderr,
                    "\r%s [解码中] 已解码 %lld 帧 | 已保存 %lld 张 | 解码耗时 %.1f s | 均帧 %.2f ms | 速率 %.1f fps | 运行 %.1f s   ",
                    tbuf, (long long)decoded, (long long)saved,
                    decode_us / 1e6, dec_ms, dec_fps, (now - start) / 1e6);
            fflush(stderr);
            last_progress = now;
        }
        av_frame_unref(decoder.frame());
        decode_us += av_gettime() - t_dec0;   // 累加本次解码调用耗时
        if (tracing) {
            DecodeFrameExtra extra;
            extra.loop_ms = ms_since(trace_loop_t0);
            extra.conv_ms = st.conv_ms;
            extra.encode_ms = st.encode_ms;
            extra.write_ms = st.write_ms;
            extra.save_ms = st.save_ms;
            if (st.conv_ms >= 0.0)
                extra.conv_path = decoder.last_convert_used_bmcv() ? 1 : 0;
            extra.saved = saved_this;
            decoder.trace_frame_done(extra);
        }
    }

    {
        char tbuf[32];
        format_time(tbuf, sizeof(tbuf));
        const double dec_ms = decoded ? (double)decode_us / decoded / 1000.0 : 0.0;
        const double dec_fps = decode_us ? (double)decoded * 1000000.0 / decode_us : 0.0;
        fprintf(stderr,
                "\n%s [结束] 共解码 %lld 帧，保存 %lld 张图片 | 解码耗时 %.1f s | 均帧 %.2f ms | 速率 %.1f fps\n",
                tbuf, (long long)decoded, (long long)saved,
                decode_us / 1e6, dec_ms, dec_fps);
    }
    av_packet_free(&jpkt);
    free_jpeg();
    return 0;
}
