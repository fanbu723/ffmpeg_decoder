// =============================================================
// ascend_decoder — 基于 FFmpeg 的昇腾硬解码取帧工具
//
// 使用昇腾硬件解码器（h264_ascend / h265_ascend）解码本地视频或 RTSP 流，
// 按“保存时刻”命名，把画面保存为 JPEG 图片到本地目录。
//
// 用法示例：
//   ascend_decoder -i input.mp4                 # 本地文件，每秒存 1 张
//   ascend_decoder -i rtsp://ip:8554/live -o s  # RTSP 流，存到 s/
//   ascend_decoder -i input.mp4 -f 0 -n 10      # 保存前 10 帧（每帧都存）
//   ascend_decoder -i input.mp4 --hw            # 强制昇腾硬解
// =============================================================
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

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
        "基于 FFmpeg 的昇腾硬解码取帧工具：解码后按保存时间命名保存 JPEG 图片。\n"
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

// 打开输入并初始化 解码器 / 格式转换 / JPEG 编码器
static int open_stream(const std::string& input, const std::string& transport,
                       bool force_hw, int quality, bool verbose,
                       AVFormatContext** ifmt, int* video_idx,
                       AVCodecContext** dec_ctx,
                       struct SwsContext** sws,
                       AVCodecContext** jctx,
                       AVPixelFormat* jfmt) {
    AVFormatContext* i = nullptr;
    AVCodecContext* dc = nullptr;
    AVCodecContext* jc = nullptr;
    struct SwsContext* sc = nullptr;
    AVDictionary* opts = nullptr;
    AVCodecParameters* par = nullptr;
    const AVCodec* hw = nullptr;
    const AVCodec* sw = nullptr;
    const AVCodec* dec = nullptr;
    const AVCodec* jenc = nullptr;
    int vidx = -1, jw = 0, jh = 0;

    av_dict_set(&opts, "rtsp_transport", transport.c_str(), 0);
    av_dict_set(&opts, "stimeout", "5000000", 0);   // 5 秒 socket 超时
    // 注意：不要给 RTSP 输入设 "timeout" 选项，该 FFmpeg 的 RTSP demuxer 会
    // 因此报 "Address already in use" 而无法打开
    int ret = avformat_open_input(&i, input.c_str(), nullptr, &opts);
    av_dict_free(&opts);
    if (ret < 0) {
        char e[128]; av_strerror(ret, e, sizeof(e));
        fprintf(stderr, "打开输入失败: %s\n", e);
        return -1;
    }
    // 低延迟：减少解复用器内部缓冲（类似 ffplay 的 -fflags nobuffer）
    i->flags |= AVFMT_FLAG_NOBUFFER;
    if (avformat_find_stream_info(i, nullptr) < 0) {
        fprintf(stderr, "获取流信息失败\n");
        goto fail_open;
    }
    for (unsigned k = 0; k < i->nb_streams; k++) {
        if (i->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
            vidx = (int)k; break;
        }
    }
    if (vidx < 0) { fprintf(stderr, "未找到视频流\n"); goto fail_open; }

    par = i->streams[vidx]->codecpar;
    // 优先昇腾硬解：h264_ascend / h265_ascend
    if (par->codec_id == AV_CODEC_ID_H264) hw = avcodec_find_decoder_by_name("h264_ascend");
    else if (par->codec_id == AV_CODEC_ID_HEVC) hw = avcodec_find_decoder_by_name("h265_ascend");
    sw = avcodec_find_decoder(par->codec_id);
    if (force_hw) {
        dec = hw;
        if (!dec) {
            fprintf(stderr, "强制硬解但找不到昇腾解码器（h264_ascend/h265_ascend），"
                            "请确认 FFmpeg 已编译昇腾支持\n");
            goto fail_open;
        }
    } else {
        dec = hw ? hw : sw;   // 有硬解用硬解，否则回退软解
    }
    if (!dec) { fprintf(stderr, "找不到可用解码器\n"); goto fail_open; }
    if (verbose) fprintf(stderr, "使用解码器: %s\n", dec->name);

    dc = avcodec_alloc_context3(dec);
    avcodec_parameters_to_context(dc, par);
    if (avcodec_open2(dc, dec, nullptr) < 0) {
        fprintf(stderr, "打开解码器失败\n");
        goto fail_open;
    }
    // 昇腾解码器通常输出 NV12；若未声明像素格式则按 NV12 处理
    if (dc->pix_fmt == AV_PIX_FMT_NONE) {
        dc->pix_fmt = AV_PIX_FMT_NV12;
        fprintf(stderr, "解码器未声明输出格式，按 NV12 处理\n");
    }
    dc->flags |= AV_CODEC_FLAG_LOW_DELAY;   // 低延迟：减少解码器缓冲

    // JPEG 编码器（FFmpeg 内置 mjpeg，无额外依赖）
    jenc = avcodec_find_encoder(AV_CODEC_ID_MJPEG);
    if (!jenc) { fprintf(stderr, "找不到 MJPEG 编码器\n"); goto fail_open; }
    jw = dc->width & ~1;      // JPEG 需要偶数宽高
    jh = dc->height & ~1;
    jc = avcodec_alloc_context3(jenc);
    jc->width = jw;
    jc->height = jh;
    jc->time_base = {1, 25};
    jc->pix_fmt = jenc->pix_fmts ? jenc->pix_fmts[0] : AV_PIX_FMT_YUVJ420P;
    jc->qmin = 2;
    jc->qmax = quality;                 // 1-31，越小越清晰
    if (avcodec_open2(jc, jenc, nullptr) < 0) {
        fprintf(stderr, "打开 JPEG 编码器失败\n");
        goto fail_open;
    }

    sc = sws_getContext(dc->width, dc->height, dc->pix_fmt,
                        jw, jh, jc->pix_fmt,
                        SWS_BILINEAR, nullptr, nullptr, nullptr);
    if (!sc) { fprintf(stderr, "创建格式转换失败\n"); goto fail_open; }

    *ifmt = i;
    *video_idx = vidx;
    *dec_ctx = dc;
    *sws = sc;
    *jctx = jc;
    *jfmt = jc->pix_fmt;
    return 0;

fail_open:
    fprintf(stderr, "初始化失败\n");
    avcodec_free_context(&dc);
    avcodec_free_context(&jc);
    sws_freeContext(sc);
    avformat_close_input(&i);
    return -1;
}

// 把一帧转码成 JPEG 并写入文件
static int save_frame(AVCodecContext* jctx, struct SwsContext* sws,
                      AVFrame* out_frame, const AVFrame* frame,
                      const std::string& outdir, int seq, AVPacket* jpkt) {
    if (av_frame_make_writable(out_frame) < 0) return -1;
    sws_scale(sws, frame->data, frame->linesize, 0, frame->height,
              out_frame->data, out_frame->linesize);
    if (avcodec_send_frame(jctx, out_frame) < 0) return -1;
    int wrote = 0;
    int ret;
    while ((ret = avcodec_receive_packet(jctx, jpkt)) == 0) {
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
        av_packet_unref(jpkt);
    }
    return wrote ? 0 : -1;
}

int main(int argc, char* argv[]) {
    signal(SIGINT, signal_handler);
    signal(SIGTERM, signal_handler);

    // ---------- 参数解析（手动解析，无第三方依赖） ----------
    std::string input, outdir = "captures", transport = "tcp";
    int interval_s = 1, max_saves = 0, quality = 2, reconnect_n = 3;
    bool force_hw = false, verbose = false;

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
        else if (a == "-v") verbose = true;
        else if (a == "-h" || a == "--help") { print_help(argv[0]); return 0; }
        else { fprintf(stderr, "未知参数: %s\n", a.c_str()); print_help(argv[0]); return 1; }
    }
    if (input.empty()) {
        fprintf(stderr, "请用 -i 指定输入视频或 RTSP 地址\n");
        print_help(argv[0]);
        return 1;
    }

    avformat_network_init();

    // ---------- 资源与状态统一在顶部声明 ----------
    AVFormatContext* ifmt = nullptr;
    AVCodecContext* dec_ctx = nullptr;
    struct SwsContext* sws = nullptr;
    AVCodecContext* jctx = nullptr;
    AVFrame* frame = nullptr;
    AVFrame* out_frame = nullptr;
    AVPacket* pkt = nullptr;
    AVPacket* jpkt = nullptr;
    int video_idx = -1;
    AVPixelFormat jfmt = AV_PIX_FMT_NONE;
    int64_t start = 0, last_save = 0, last_progress = 0;
    int64_t decoded = 0, saved = 0;
    int64_t decode_us = 0;              // 累计解码耗时（微秒，仅统计解码调用本身）
    int64_t t_dec0 = 0;                 // 单次解码计时起点
    int sr = 0;                         // avcodec_send_packet 返回值
    int seq = 0, reconnect_left = reconnect_n;
    bool is_rtsp = false, finished = false;

    mkdir_p(outdir);
    fprintf(stderr, "保存目录: %s\n", outdir.c_str());

    if (open_stream(input, transport, force_hw, quality, verbose,
                    &ifmt, &video_idx, &dec_ctx, &sws, &jctx, &jfmt) < 0) {
        return 1;
    }
    fprintf(stderr, "分辨率: %dx%d | 输出格式: JPEG\n", dec_ctx->width, dec_ctx->height);

    pkt = av_packet_alloc();
    jpkt = av_packet_alloc();
    frame = av_frame_alloc();
    out_frame = av_frame_alloc();
    out_frame->format = jfmt;
    out_frame->width = jctx->width;
    out_frame->height = jctx->height;
    if (av_frame_get_buffer(out_frame, 32) < 0) {
        fprintf(stderr, "分配输出帧失败\n");
        goto fail;
    }

    is_rtsp = (input.rfind("rtsp://", 0) == 0 || input.rfind("rtsps://", 0) == 0);
    start = av_gettime();
    {
        char tbuf[32];
        format_time(tbuf, sizeof(tbuf));
        fprintf(stderr, "%s 开始解码（Ctrl+C 停止）...\n", tbuf);
    }

    // ---------- 主循环：读包 → 硬解 → 按间隔存图 ----------
    while (keep_running && !finished) {
        int ret = av_read_frame(ifmt, pkt);
        if (ret < 0) {
            av_packet_unref(pkt);
            if (is_rtsp && reconnect_left > 0 && keep_running) {
                reconnect_left--;
                fprintf(stderr, "\n[重连] 第 %d 次重连...\n",
                        reconnect_n - reconnect_left + 1);
                avcodec_free_context(&dec_ctx); dec_ctx = nullptr;
                sws_freeContext(sws); sws = nullptr;
                avcodec_free_context(&jctx); jctx = nullptr;
                avformat_close_input(&ifmt); ifmt = nullptr;
                if (open_stream(input, transport, force_hw, quality, verbose,
                                &ifmt, &video_idx, &dec_ctx, &sws, &jctx, &jfmt) == 0) {
                    av_frame_free(&out_frame);
                    out_frame = av_frame_alloc();
                    out_frame->format = jfmt;
                    out_frame->width = jctx->width;
                    out_frame->height = jctx->height;
                    if (av_frame_get_buffer(out_frame, 32) < 0) {
                        fprintf(stderr, "重连后分配输出帧失败\n");
                        break;
                    }
                    fprintf(stderr, "重连成功\n");
                    continue;
                }
                fprintf(stderr, "重连失败，退出\n");
            }
            break;
        }
        if (pkt->stream_index != video_idx) { av_packet_unref(pkt); continue; }
        t_dec0 = av_gettime();                  // 记录解码开始时刻
        sr = avcodec_send_packet(dec_ctx, pkt);
        av_packet_unref(pkt);
        if (sr < 0) continue;

        while (avcodec_receive_frame(dec_ctx, frame) == 0) {
            decoded++;
            int64_t now = av_gettime();
            bool need_save = (interval_s <= 0) ||
                             (now - last_save >= (int64_t)interval_s * 1000000);
            if (need_save && (max_saves == 0 || saved < (int64_t)max_saves)) {
                last_save = now;
                if (save_frame(jctx, sws, out_frame, frame, outdir, seq, jpkt) == 0) {
                    saved++;
                    seq++;
                    if (max_saves > 0 && saved >= (int64_t)max_saves) {
                        fprintf(stderr, "\n已保存 %lld 张，达到上限，停止\n",
                                (long long)saved);
                        finished = true;
                        break;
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
        }
        decode_us += av_gettime() - t_dec0;   // 累加本次解码调用耗时
    }

fail:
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
    av_packet_free(&pkt);
    av_packet_free(&jpkt);
    av_frame_free(&frame);
    av_frame_free(&out_frame);
    sws_freeContext(sws);
    avcodec_free_context(&dec_ctx);
    avcodec_free_context(&jctx);
    avformat_close_input(&ifmt);
    avformat_network_deinit();
    return 0;
}
