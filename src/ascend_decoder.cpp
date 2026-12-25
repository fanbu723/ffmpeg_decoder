// =============================================================
// ascend_decoder — 基于 FFmpeg 解复用 + VisionSDK VDEC 硬解的取帧工具
//
// 使用 VisionSDK DVPP VDEC 硬解（h264_visionsdk / h265_visionsdk）解码本地视频或 RTSP 流，
// 按“保存时刻”命名，把画面保存为 JPEG 图片到本地目录。
//
// 解码核心（打开/硬解/重连/转换）见 decoder.h / decoder.cpp，
// 与 py_videodec 共用；本文件只负责 CLI 参数解析、JPEG 编码与存图。
//
// 用法示例：
//   ascend_decoder -i input.mp4                 # 本地文件，每秒存 1 张
//   ascend_decoder -i rtsp://ip:8554/live -o s  # RTSP 流，存到 s/
//   ascend_decoder -i input.mp4 -f 0 -n 10      # 保存前 10 帧（每帧都存）
//   ascend_decoder -i input.mp4 --hw            # 强制昇腾硬解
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
        "昇腾硬解码取帧工具（VisionSDK DVPP VDEC）：解码后按保存时间命名保存 JPEG 图片。\n"
        "\n"
        "必填:\n"
        "  -i <input>      输入：本地视频文件 或 rtsp:// 地址\n"
        "可选:\n"
        "  -o <dir>        图片保存目录（自动创建，默认 captures）\n"
        "  -f <sec>        保存间隔秒数，0 = 每帧都保存（默认 1）\n"
        "  -n <count>      最多保存张数，0 = 不限（默认 0）\n"
        "  -q <1-31>       JPEG 质量，越小越清晰（默认 2）\n"
        "  -t <tcp|udp>    RTSP 传输协议（默认 tcp）\n"
        "  --hw            强制使用昇腾硬件解码器（找不到则报错退出）\n"
        "  --sw            强制软件解码\n"
        "  --device-id <id> 昇腾解码设备号（默认 0，多卡时指定用哪块 NPU）\n"
        "  --resize <WxH> 输出尺寸（宽 16/高 2 对齐，范围 128..4096；硬解由 VDEC resize，\n"
        "                 软解由 swscale；默认原尺寸）\n"
        "  --decode-fps <fps> 低频取帧：硬解在 D2H 前只保留约 fps 帧（<=0=全部，默认 0）\n"
        "  --device-jpeg    设备侧 JPEGE 直接编码 JPEG，只回传压缩字节（需硬解；失败回退）\n"
        "  --jpeg-quality <1-99> 设备侧 JPEG 质量，越大越清晰（默认 90）\n"
        "  --decode-mode <0|1|2> 解码帧型：0=全解 1=仅I/P(软解) 2=稀疏(关键帧+tail)\n"
        "  --sparse-tail <n> decode-mode=2 时每关键帧后额外解 n 个 P 帧（-1=按 target 自动）\n"
        "  --keyframe-only  只解关键帧（等价 decode-mode=2 --sparse-tail 0）\n"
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

static void free_jpeg() {
    avcodec_free_context(&g_jctx);
    av_frame_free(&g_out_frame);
    g_jfmt = AV_PIX_FMT_NONE;
}

// 按当前解码分辨率（或指定的输出尺寸）初始化 JPEG 编码器与输出帧
static int init_jpeg(VideoDecoder* dec, int quality, int req_w, int req_h) {
    free_jpeg();
    const AVCodec* jenc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!jenc) { fprintf(stderr, "找不到 MJPEG 编码器\n"); return -1; }
    g_jw = (req_w > 0 ? req_w : dec->src_width()) & ~1;   // JPEG 需要偶数宽高
    g_jh = (req_h > 0 ? req_h : dec->src_height()) & ~1;
    if (g_jw <= 0) g_jw = 2;
    if (g_jh <= 0) g_jh = 2;
    g_jctx = avcodec_alloc_context3(jenc);
    g_jctx->width = g_jw;
    g_jctx->height = g_jh;
    g_jctx->time_base = {1, 25};
    g_jctx->pix_fmt = jenc->pix_fmts ? jenc->pix_fmts[0] : AV_PIX_FMT_YUVJ420P;
    g_jctx->qmin = 2;
    g_jctx->qmax = quality;                 // 1-31，越小越清晰
    if (avcodec_open2(g_jctx, jenc, nullptr) < 0) {
        fprintf(stderr, "打开 JPEG 编码器失败\n");
        free_jpeg();
        return -1;
    }
    g_jfmt = g_jctx->pix_fmt;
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

// 把一帧转码成 JPEG（或直接写出设备侧 JPEG）并写入文件
static int save_frame(VideoDecoder* dec, const AVFrame* frame,
                      const std::string& outdir, int seq, AVPacket* jpkt,
                      bool device_jpeg, SaveTiming* timing = nullptr) {
    const auto t_save0 = std::chrono::steady_clock::now();
    if (device_jpeg) {
        const uint8_t* jdata = frame->data[0];
        const size_t jsize = (frame->buf[0] && frame->buf[0]->size > 0)
                                 ? frame->buf[0]->size
                                 : (frame->pkt_size > 0 ? (size_t)frame->pkt_size : 0);
        if (!jdata || jsize == 0) {
            if (timing) timing->save_ms = ms_since(t_save0);
            return -1;
        }
        const auto t_write0 = std::chrono::steady_clock::now();
        char name[512];
        make_timestamp_name(name, sizeof(name), outdir.c_str(), seq);
        FILE* f = fopen(name, "wb");
        int wrote = 0;
        if (f) {
            if (fwrite(jdata, 1, jsize, f) == jsize) wrote = 1;
            fclose(f);
        }
        const double write_ms = ms_since(t_write0);
        if (wrote) {
            char tb[32];
            format_time(tb, sizeof(tb));
            fprintf(stderr, "\n[保存] %s → %s (device jpeg %zu bytes)\n",
                    tb, name, jsize);
        }
        if (timing) {
            timing->conv_ms = 0.0;
            timing->encode_ms = 0.0;
            timing->write_ms = write_ms;
            timing->save_ms = ms_since(t_save0);
        }
        return wrote ? 0 : -1;
    }
    const uint8_t* data = nullptr;
    int linesize = 0, ow = 0, oh = 0;
    const auto t_conv0 = std::chrono::steady_clock::now();
    if (!dec->convert(frame, g_jfmt, g_jw, g_jh, &data, &linesize, &ow, &oh)) {
        if (timing) timing->save_ms = ms_since(t_save0);
        return -1;
    }
    const double conv_ms = ms_since(t_conv0);
    av_image_fill_arrays(g_out_frame->data, g_out_frame->linesize,
                         const_cast<uint8_t*>(data), g_jfmt, g_jw, g_jh, 1);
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
    int device_id = 0;                     // 昇腾解码设备号（默认 0）
    int decode_mode = -1;                  // 解码帧型：0/1/2；-1=默认
    int sparse_tail = -1;                  // 稀疏解码每关键帧后额外解 P 帧数
    int resize_w = 0, resize_h = 0;        // 可选输出尺寸（0=原尺寸）
    double decode_fps = 0.0;               // 硬解 D2H 前限频（<=0=全部）
    bool device_jpeg = false;              // 设备侧 JPEGE 输出
    int jpeg_quality = 90;                 // 设备侧 JPEG 质量
    bool force_hw = false, force_sw = false, keyframe_only = false;
    bool verbose = false;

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
        else if (a == "--resize") {
            std::string spec = next("--resize");
            int w = 0, h = 0;
            char extra = 0;
            if (sscanf(spec.c_str(), "%dx%d%c", &w, &h, &extra) != 2 ||
                w < 128 || h < 128 || w > 4096 || h > 4096 ||
                (w % 16) != 0 || (h % 2) != 0) {
                fprintf(stderr, "--resize 参数非法: %s（需 WxH，宽 16 对齐、高 2 对齐，范围 128..4096）\n",
                        spec.c_str());
                return 1;
            }
            resize_w = w;
            resize_h = h;
        }
        else if (a == "--decode-fps") decode_fps = atof(next("--decode-fps").c_str());
        else if (a == "--device-jpeg") device_jpeg = true;
        else if (a == "--jpeg-quality") {
            jpeg_quality = atoi(next("--jpeg-quality").c_str());
            if (jpeg_quality < 1 || jpeg_quality > 99) {
                fprintf(stderr, "--jpeg-quality 需在 1..99\n");
                return 1;
            }
        }
        else if (a == "--decode-mode") decode_mode = atoi(next("--decode-mode").c_str());
        else if (a == "--sparse-tail") sparse_tail = atoi(next("--sparse-tail").c_str());
        else if (a == "--keyframe-only") keyframe_only = true;
        else if (a == "-v") verbose = true;
        else if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        else { fprintf(stderr, "未知参数: %s\n", a.c_str()); print_help(argv[0]); return 1; }
    }
    if (input.empty()) {
        fprintf(stderr, "请用 -i 指定输入视频或 RTSP 地址\n");
        print_help(argv[0]);
        return 1;
    }
    if (device_jpeg && force_sw) {
        fprintf(stderr, "--device-jpeg 需要硬解，不能与 --sw 同时使用\n");
        return 1;
    }

    // ---------- 解码器：共享核心 VideoDecoder ----------
    VideoDecoder decoder;
    decoder.set_transport(transport);
    decoder.set_decoder_choice(force_hw   ? DecoderChoice::Hw
                               : force_sw ? DecoderChoice::Sw
                                          : DecoderChoice::Auto);
    decoder.set_device_id(device_id);
    decoder.set_output_size(resize_w, resize_h);
    decoder.set_display_fps(decode_fps);
    decoder.set_device_jpeg(device_jpeg, jpeg_quality);
    decoder.set_decode_mode(decode_mode);
    // decode-mode=2 / --keyframe-only：开启解复用层稀疏解码（硬解忽略 skip_frame）。
    if (keyframe_only || decode_mode == 2)
        decoder.set_keyframe_only(true, keyframe_only ? 0 : sparse_tail);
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
    fprintf(stderr, "分辨率: %dx%d | 输出格式: JPEG%s\n",
            decoder.src_width(), decoder.src_height(),
            decoder.output_is_jpeg() ? "(device JPEGE)" : "");
    if (device_jpeg && !decoder.output_is_jpeg()) {
        fprintf(stderr, "[warn] 设备侧 JPEGE 未启用，回退 FFmpeg MJPEG 编码\n");
    }
    if (!decoder.output_is_jpeg() &&
        init_jpeg(&decoder, quality, resize_w, resize_h) < 0) return 1;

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
                if (!decoder.output_is_jpeg() &&
                    init_jpeg(&decoder, quality, resize_w, resize_h) < 0) break;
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
            const bool dev_jpeg = decoder.output_is_jpeg();
            if (!dev_jpeg && !g_jctx &&
                init_jpeg(&decoder, quality, resize_w, resize_h) < 0) break;
            if (save_frame(&decoder, frame, outdir, seq, jpkt, dev_jpeg, &st) == 0) {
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
            if (st.conv_ms >= 0.0) extra.conv_path = 0;   // swscale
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
