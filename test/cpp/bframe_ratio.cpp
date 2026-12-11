// =============================================================
// bframe_ratio.cpp — 统计视频流（RTSP / 本地文件）的 I/P/B 帧占比
//
// 做法：libavformat 解复用 → 软件解码 → 统计 AVFrame.pict_type。
// 不去解析码流 NAL/Slice Header，避免 H.264/H.265 各自的头字段差异，
// 也不依赖 bm 硬解（硬解不保证回填 pict_type）。
//
// 编译（FF 指向含 include/ 与 lib/ 的 Sophon FFmpeg 目录）：
//   FF=/opt/sophon/sophon-ffmpeg-latest
//   g++ -O2 -std=c++14 test/cpp/bframe_ratio.cpp -I$FF/include
//       -L$FF/lib -lavformat -lavcodec -lavutil
//       -Wl,-rpath,$FF/lib -o /tmp/bframe_ratio
//
// 运行：
//   /tmp/bframe_ratio rtsp://user:pass@host:554/path [秒数=10] [tcp|udp] [--no-decode]
//   --no-decode：只解复用不解码，用于量包到达速率/码率（区分源端慢与本机解码慢）。
// =============================================================
extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/avutil.h>
#include <libavutil/pixdesc.h>
}

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>

namespace {

// C++ 下 av_err2str 宏会取临时数组地址，GCC 报错，这里自己包一层。
std::string err_str(int err) {
    char buf[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, buf, sizeof(buf));
    return std::string(buf);
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "用法: %s <url> [秒数=10] [tcp|udp] [--no-decode]\n", argv[0]);
        return 2;
    }
    const char* url = argv[1];
    const double seconds = (argc > 2) ? atof(argv[2]) : 10.0;
    const char* transport = (argc > 3) ? argv[3] : "tcp";
    bool demux_only = false;
    for (int i = 4; i < argc; ++i)
        if (!strcmp(argv[i], "--no-decode")) demux_only = true;

    av_log_set_level(AV_LOG_ERROR);
    avformat_network_init();

    AVDictionary* opts = nullptr;
    av_dict_set(&opts, "rtsp_transport", transport, 0);
    // Sophon FFmpeg 4.1：RTSP socket 超时选项是 stimeout（微秒）。
    av_dict_set(&opts, "stimeout", "5000000", 0);

    AVFormatContext* fmt = nullptr;
    int ret = avformat_open_input(&fmt, url, nullptr, &opts);
    if (opts) av_dict_free(&opts);
    if (ret < 0) {
        fprintf(stderr, "打开输入失败: %s\n", err_str(ret).c_str());
        return 1;
    }

    ret = avformat_find_stream_info(fmt, nullptr);
    if (ret < 0) {
        fprintf(stderr, "读取流信息失败: %s\n", err_str(ret).c_str());
        avformat_close_input(&fmt);
        return 1;
    }

    int vst = av_find_best_stream(fmt, AVMEDIA_TYPE_VIDEO, -1, -1, nullptr, 0);
    if (vst < 0) {
        fprintf(stderr, "没有视频流\n");
        avformat_close_input(&fmt);
        return 1;
    }
    AVStream* st = fmt->streams[vst];
    AVCodecParameters* par = st->codecpar;

    printf("输入     : %s\n", url);
    printf("编码     : %s (profile %d)\n", avcodec_get_name(par->codec_id), par->profile);
    printf("分辨率   : %dx%d\n", par->width, par->height);
    printf("声明帧率 : %.3f fps\n", av_q2d(st->avg_frame_rate));
    printf("像素格式 : %s\n", av_get_pix_fmt_name((AVPixelFormat)par->format));

    const AVCodec* codec = avcodec_find_decoder(par->codec_id);
    if (!codec) {
        fprintf(stderr, "找不到 %s 解码器\n", avcodec_get_name(par->codec_id));
        avformat_close_input(&fmt);
        return 1;
    }
    AVCodecContext* dec = avcodec_alloc_context3(codec);
    avcodec_parameters_to_context(dec, par);
    dec->thread_count = 0;  // 自动多线程：1080p 软解单线程可能跟不上 25fps，导致统计失真
    ret = avcodec_open2(dec, codec, nullptr);
    if (ret < 0) {
        fprintf(stderr, "打开解码器失败: %s\n", err_str(ret).c_str());
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        return 1;
    }

    AVPacket* pkt = av_packet_alloc();
    AVFrame* frm = av_frame_alloc();
    auto cleanup = [&]() {
        av_frame_free(&frm);
        av_packet_free(&pkt);
        avcodec_free_context(&dec);
        avformat_close_input(&fmt);
        avformat_network_deinit();
    };
    long long n_i = 0, n_p = 0, n_b = 0, n_other = 0, n_keys = 0, n_pkts = 0;
    long long n_reorder = 0, max_reorder = 0;
    long long n_ts = 0, first_ts = AV_NOPTS_VALUE, last_ts = AV_NOPTS_VALUE;
    long long prev_ts = AV_NOPTS_VALUE, n_gaps = 0, n_missing = 0;
    long long pkt_first_pts = AV_NOPTS_VALUE, pkt_last_pts = AV_NOPTS_VALUE;
    long long pkt_bytes = 0;
    const double declared_fps = av_q2d(st->avg_frame_rate);
    AVRational tb = st->time_base;

    auto drain = [&]() {
        while (true) {
            int r = avcodec_receive_frame(dec, frm);
            if (r == AVERROR(EAGAIN) || r == AVERROR_EOF) break;
            if (r < 0) {
                fprintf(stderr, "解码错误: %s\n", err_str(r).c_str());
                break;
            }
            switch (frm->pict_type) {
                case AV_PICTURE_TYPE_I: ++n_i; break;
                case AV_PICTURE_TYPE_P: ++n_p; break;
                case AV_PICTURE_TYPE_B: ++n_b; break;
                default: ++n_other; break;
            }
            // FFmpeg 4.1/6.0 都有 AVFrame.key_frame；flags 里的 AV_FRAME_FLAG_KEY
            // 是 6.1 才加的；本仓库锁定 4.1，直接用 key_frame 即可。
            if (frm->key_frame) ++n_keys;
            const long long ts = frm->best_effort_timestamp;
            if (ts != AV_NOPTS_VALUE) {
                if (first_ts == AV_NOPTS_VALUE) first_ts = ts;
                last_ts = ts;
                ++n_ts;
                // 时间轴空洞：相对声明帧率，间隔超过 1.5 帧就算丢了帧。
                if (prev_ts != AV_NOPTS_VALUE && declared_fps > 0 && ts > prev_ts) {
                    const double dt = (ts - prev_ts) * av_q2d(tb);
                    const long long miss =
                        llround(dt * declared_fps) - 1;
                    if (miss >= 1) { ++n_gaps; n_missing += miss; }
                }
                prev_ts = ts;
            }
            av_frame_unref(frm);
        }
    };

    const auto t0 = std::chrono::steady_clock::now();
    const auto deadline = t0 + std::chrono::duration<double>(seconds);
    while (std::chrono::steady_clock::now() < deadline) {
        ret = av_read_frame(fmt, pkt);
        if (ret == AVERROR(EAGAIN)) continue;
        if (ret < 0) {
            if (ret != AVERROR_EOF)
                fprintf(stderr, "读流结束/错误: %s\n", err_str(ret).c_str());
            break;
        }
        if (pkt->stream_index != vst) {
            av_packet_unref(pkt);
            continue;
        }
        ++n_pkts;
        pkt_bytes += pkt->size;
        // 与解码无关的交叉验证：有 B 帧时解码顺序 ≠ 显示顺序，PTS 与 DTS 会错开。
        if (pkt->pts != AV_NOPTS_VALUE && pkt->dts != AV_NOPTS_VALUE &&
            pkt->pts != pkt->dts) {
            ++n_reorder;
            const long long d = llabs((long long)(pkt->pts - pkt->dts));
            if (d > max_reorder) max_reorder = d;
        }
        if (pkt->pts != AV_NOPTS_VALUE) {
            if (pkt_first_pts == AV_NOPTS_VALUE) pkt_first_pts = pkt->pts;
            pkt_last_pts = pkt->pts;
        }
        if (demux_only) {
            av_packet_unref(pkt);
            continue;
        }
        ret = avcodec_send_packet(dec, pkt);
        av_packet_unref(pkt);
        if (ret < 0 && ret != AVERROR(EAGAIN))
            fprintf(stderr, "送包失败: %s\n", err_str(ret).c_str());
        drain();
    }
    // flush
    if (!demux_only) {
        avcodec_send_packet(dec, nullptr);
        drain();
    }
    const double elapsed =
        std::chrono::duration<double>(std::chrono::steady_clock::now() - t0).count();

    if (demux_only) {
        const double pkt_dur = (pkt_last_pts > pkt_first_pts)
                                   ? (pkt_last_pts - pkt_first_pts) * av_q2d(tb)
                                   : 0.0;
        printf("\n---- 仅解复用（不解码）----\n");
        printf("视频包   : %lld  (%.2f 包/s 到达)\n", n_pkts,
               elapsed > 0 ? n_pkts / elapsed : 0.0);
        printf("码率     : %.2f Mbps\n",
               elapsed > 0 ? pkt_bytes * 8.0 / elapsed / 1e6 : 0.0);
        if (pkt_dur > 0)
            printf("PTS 跨度 : %.3f s => 时间轴 %.2f fps\n", pkt_dur,
                   (n_pkts - 1) / pkt_dur);
        cleanup();
        return 0;
    }

    const long long total = n_i + n_p + n_b + n_other;
    auto pct = [total](long long n) { return total ? 100.0 * n / total : 0.0; };

    printf("\n---- 统计（墙钟 %.2fs，%lld 个视频包）----\n", elapsed, n_pkts);
    printf("解码帧数 : %lld  (%.2f fps)\n", total, elapsed > 0 ? total / elapsed : 0.0);
    printf("  I 帧   : %6lld  %6.2f%%\n", n_i, pct(n_i));
    printf("  P 帧   : %6lld  %6.2f%%\n", n_p, pct(n_p));
    printf("  B 帧   : %6lld  %6.2f%%\n", n_b, pct(n_b));
    if (n_other) printf("  其它   : %6lld  %6.2f%%\n", n_other, pct(n_other));
    printf("关键帧   : %lld\n", n_keys);
    // 用媒体时间轴（PTS 跨度）核对声明帧率，区分“源就这么多帧”与“接收端丢了”。
    double stream_fps = 0.0;
    if (n_ts > 1 && last_ts > first_ts) {
        const double dur = (last_ts - first_ts) * av_q2d(tb);
        stream_fps = (n_ts - 1) / dur;
        printf("PTS 跨度 : %.3f s，按时间轴实际 %.2f fps（%lld 帧带 PTS）\n",
               dur, stream_fps, n_ts);
        printf("时间轴空洞: %lld 处，约 %lld 帧缺失（按声明帧率算）\n",
               n_gaps, n_missing);
    }
    if (n_keys > 0) {
        const double gop = (double)total / n_keys;
        printf("平均 GOP : %.1f 帧", gop);
        if (stream_fps > 0) printf("（约 %.2f s）", gop / stream_fps);
        printf("\n");
    }
    printf("时间戳重排: %lld 个包 PTS≠DTS（最大偏差 %lld 个时间基 ≈ %.0f ms）\n",
           n_reorder, max_reorder, max_reorder * 1000.0 * av_q2d(tb));
    printf("           仅对带容器时间基的文件（mp4 等）有意义；RTSP 下 PTS/DTS 同源，恒相等\n");
    printf("\nB 帧占比 : %.2f%%  => %s\n", pct(n_b),
           n_b ? "含 B 帧" : "无 B 帧（纯 I/P）");

    cleanup();
    return 0;
}
