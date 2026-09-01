// =============================================================
// py_videodec_bind.cpp — pybind11 封装：实现 py_videodec.RtspDecoder
//
// 用途：替代旧 py_videodec.so（昇腾 FFmpeg 硬解码取帧），API 兼容：
//   decoder = py_videodec.RtspDecoder(url, decoder_type, timeout_reconnect,
//                                     target_fps, only_key_frame, device_id,
//                                     output_width, output_height)
//   frame = decoder.decode_frame()   # numpy uint8 BGR (H, W, 3)，空帧返回 None
//   decoder.release()
//
// 关键：打开 RTSP 时【不设置 allowed_media_types】（默认建全部轨），
// 解决海康 openUrl 网关"单轨 PLAY 500"问题（见 docs/rtsp_play500/README.md）。
//
// 构建：见 build_py.sh（容器内，链接 /app/ffmpeg-ascend）。
// =============================================================
#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>
#include <pybind11/stl.h>

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/log.h>
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <stdexcept>
#include <string>
#include <vector>

namespace py = pybind11;

namespace {

std::string av_err_str(int err) {
    char e[AV_ERROR_MAX_STRING_SIZE] = {0};
    av_strerror(err, e, sizeof(e));
    return std::string(e);
}

[[noreturn]] void fail(const std::string& msg) {
    throw std::runtime_error(msg);
}

bool is_rtsp_url(const std::string& url) {
    return url.rfind("rtsp://", 0) == 0 || url.rfind("rtsps://", 0) == 0;
}

// avformat_network_init/deinit 在多实例（几十路）下做引用计数，避免实例
// 交替创建/销毁时网络初始化计数失衡（FFmpeg 4.x 中实际为 no-op，仍做防御）。
std::mutex g_net_mtx;
int g_net_refs = 0;
void net_init() {
    std::lock_guard<std::mutex> lk(g_net_mtx);
    if (g_net_refs == 0) avformat_network_init();
    g_net_refs++;
}
void net_deinit() {
    std::lock_guard<std::mutex> lk(g_net_mtx);
    if (g_net_refs > 0) {
        g_net_refs--;
        if (g_net_refs == 0) avformat_network_deinit();
    }
}

}  // namespace

class RtspDecoder {
public:
    RtspDecoder(const std::string& url,
                int decoder_type,
                int timeout_reconnect,
                double target_fps,
                int only_key_frame,
                int device_id,
                int output_width = 0,
                int output_height = 0) {
        url_ = url;
        decoder_type_ = decoder_type;
        timeout_reconnect_ = std::max(0, timeout_reconnect);
        target_fps_ = std::max(0.0, target_fps);
        only_key_frame_ = (only_key_frame != 0);
        device_id_ = device_id;
        output_width_ = std::max(0, output_width);
        output_height_ = std::max(0, output_height);
        is_rtsp_ = is_rtsp_url(url_);
        const char* choice = getenv("PY_VIDEODEC_DECODER");
        decoder_choice_ = choice ? std::string(choice) : "auto";
        const char* verb = getenv("PY_VIDEODEC_VERBOSE");
        verbose_ = verb && (std::string(verb) == "1" || std::string(verb) == "true");
        // 重连预算：由 timeout_reconnect 推导（50 -> 5 次，退避 1s 起封顶 5s）
        max_reconnect_ = std::max(1, timeout_reconnect_ / 10);
        reconnect_left_ = max_reconnect_;
        backoff_us_ = 1000000;

        net_init();
        net_inited_ = true;
        last_frame_return_us_ = 0;

        // 构造期释放 GIL：RTSP 打开/解码器初始化可能耗时数秒，60 路并发同时
        // 构造时若持 GIL 会串行排队，导致启动极慢甚至主线程饿死。
        py::gil_scoped_release rel;
        try {
            open_stream_or_fail();  // 初始化失败抛 RuntimeError（与旧 py_videodec 一致）
        } catch (...) {
            net_deinit();
            net_inited_ = false;
            throw;
        }
    }

    ~RtspDecoder() {
        release();
    }

    void release() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (released_) return;
        released_ = true;
        if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
        if (dec_ctx_) { avcodec_free_context(&dec_ctx_); dec_ctx_ = nullptr; }
        if (ifmt_) { avformat_close_input(&ifmt_); ifmt_ = nullptr; }
        if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
        if (frame_) { av_frame_free(&frame_); frame_ = nullptr; }
        bgr_buf_.clear();
        if (net_inited_) { net_deinit(); net_inited_ = false; }
    }

    // 解码下一帧并返回 BGR uint8 numpy (H, W, 3)；无帧/EOF 返回 None。
    // 阻塞语义与旧 py_videodec 一致（producer 线程循环调用）。
    // 断流时内部自动重连（带退避）；重连耗尽抛 RuntimeError，交由上层
    // decoder.py 整体重建解码器（其自身有指数退避重连逻辑）。
    py::object decode_frame() {
        std::lock_guard<std::mutex> lk(mtx_);
        if (released_) return py::none();

        int w = 0, h = 0;
        bool got = false;
        std::string fatal;
        {
            py::gil_scoped_release rel;  // 解码期间释放 GIL，避免阻塞其它线程

            // 帧率节流（target_fps > 0）
            if (target_fps_ > 0.0) {
                const int64_t interval_us = (int64_t)(1000000.0 / target_fps_);
                if (last_frame_return_us_ > 0) {
                    int64_t wait = interval_us -
                                   (av_gettime() - last_frame_return_us_);
                    if (wait > 0) av_usleep(wait);
                }
            }

            while (true) {
                if (!ifmt_) {  // 未打开/已断开 -> 重连
                    if (!reopen_locked()) {
                        fatal = "RTSP 断流且重连失败（多次尝试后仍无法恢复）";
                        break;
                    }
                    continue;
                }
                int ret = av_read_frame(ifmt_, pkt_);
                if (ret < 0) {
                    av_packet_unref(pkt_);
                    // 读失败 = 流断开：释放资源，下轮循环走 reopen_locked 重连
                    close_stream();
                    continue;
                }
                if (pkt_->stream_index != video_idx_) {
                    av_packet_unref(pkt_);
                    continue;
                }
                int sr = avcodec_send_packet(dec_ctx_, pkt_);
                av_packet_unref(pkt_);
                if (sr < 0) continue;

                while (avcodec_receive_frame(dec_ctx_, frame_) == 0) {
                    const bool use = !only_key_frame_ || frame_->key_frame;
                    if (use && convert_to_bgr(frame_) == 0) {
                        w = out_w_;
                        h = out_h_;
                        got = true;
                        last_frame_return_us_ = av_gettime();
                    }
                    av_frame_unref(frame_);  // 必须释放引用，否则长跑内存泄漏
                    if (got) break;
                }
                if (got) break;
            }
        }  // 重新获取 GIL

        if (!fatal.empty()) {
            throw std::runtime_error(fatal);
        }
        if (!got || bgr_buf_.empty()) return py::none();

        py::array_t<uint8_t> arr(
            {static_cast<py::ssize_t>(h), static_cast<py::ssize_t>(w),
             static_cast<py::ssize_t>(3)});
        std::memcpy(arr.mutable_data(), bgr_buf_.data(), bgr_buf_.size());
        return arr;
    }

private:
    // ---- 成员 ----
    std::string url_;
    int decoder_type_ = 0;
    int timeout_reconnect_ = 50;
    double target_fps_ = 0.0;
    bool only_key_frame_ = false;
    int device_id_ = 0;
    int output_width_ = 0;
    int output_height_ = 0;
    std::string decoder_choice_ = "auto";  // auto|hw|sw
    bool verbose_ = false;                 // PY_VIDEODEC_VERBOSE=1 打印解码器信息
    bool is_rtsp_ = false;
    bool net_inited_ = false;
    bool released_ = false;
    int reconnect_left_ = 0;
    int max_reconnect_ = 3;         // 单次断流最大重连次数
    int64_t backoff_us_ = 1000000;  // 重连退避（起 1s，封顶 5s）
    int64_t last_frame_return_us_ = 0;
    std::mutex mtx_;                // 保护 decode_frame/release 与状态，防并发释放崩溃

    AVFormatContext* ifmt_ = nullptr;
    int video_idx_ = -1;
    AVCodecContext* dec_ctx_ = nullptr;
    struct SwsContext* sws_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    int out_w_ = 0;
    int out_h_ = 0;
    std::vector<uint8_t> bgr_buf_;

    // ---- 打开/关闭 ----
    void close_stream() {
        if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
        if (dec_ctx_) { avcodec_free_context(&dec_ctx_); dec_ctx_ = nullptr; }
        if (ifmt_) { avformat_close_input(&ifmt_); ifmt_ = nullptr; }
        if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
        if (frame_) { av_frame_free(&frame_); frame_ = nullptr; }
    }

    // 断流重连（带退避）。成功返回 true 并复位重连预算；耗尽返回 false。
    bool reopen_locked() {
        while (reconnect_left_ > 0) {
            reconnect_left_--;
            av_usleep(backoff_us_);
            if (open_stream() == 0) {
                reconnect_left_ = max_reconnect_;
                backoff_us_ = 1000000;  // 复位退避
                return true;
            }
            backoff_us_ = std::min<int64_t>(backoff_us_ * 2, 5000000);
        }
        return false;
    }

    void open_stream_or_fail() {
        if (open_stream() < 0) {
            fail("InitRtspClientInstance failed, errCode=1");
        }
    }

    // 打开解码器：auto=优先昇腾硬解、失败回退软解；hw=强制硬解；sw=强制软解。
    int open_decoder(AVFormatContext* i, int vidx, bool* used_hw) {
        AVCodecParameters* par = i->streams[vidx]->codecpar;
        const AVCodec* hw = nullptr;
        const AVCodec* sw = avcodec_find_decoder(par->codec_id);
        if (par->codec_id == AV_CODEC_ID_H264) {
            hw = avcodec_find_decoder_by_name("h264_ascend");
        } else if (par->codec_id == AV_CODEC_ID_HEVC) {
            hw = avcodec_find_decoder_by_name("h265_ascend");
        }
        const bool force_sw = (decoder_choice_ == "sw");
        const bool force_hw = (decoder_choice_ == "hw");
        *used_hw = false;

        // 尝试硬解（auto/hw 且存在 hw 解码器）
        if (!force_sw && hw) {
            AVCodecContext* dc = avcodec_alloc_context3(hw);
            avcodec_parameters_to_context(dc, par);
            AVDictionary* copts = nullptr;
            av_dict_set(&copts, "device_id", std::to_string(device_id_).c_str(),
                        0);
            int ret = avcodec_open2(dc, hw, &copts);
            av_dict_free(&copts);
            if (ret == 0) {
                if (dc->pix_fmt == AV_PIX_FMT_NONE) dc->pix_fmt = AV_PIX_FMT_NV12;
                dc->flags |= AV_CODEC_FLAG_LOW_DELAY;
                *used_hw = true;
                dec_ctx_ = dc;
                return 0;
            }
            fprintf(stderr,
                    "[py_videodec] 昇腾硬解打开失败(%s)，%s\n",
                    av_err_str(ret).c_str(),
                    force_hw ? "退出" : "回退软解");
            avcodec_free_context(&dc);
            if (force_hw) return -1;
        } else if (force_hw) {
            fprintf(stderr, "[py_videodec] 强制硬解但未找到 h264_ascend/h265_ascend\n");
            return -1;
        }

        if (!sw) return -1;
        AVCodecContext* dc = avcodec_alloc_context3(sw);
        avcodec_parameters_to_context(dc, par);
        int ret = avcodec_open2(dc, sw, nullptr);
        if (ret < 0) {
            fprintf(stderr, "[py_videodec] 软解打开失败: %s\n",
                    av_err_str(ret).c_str());
            avcodec_free_context(&dc);
            return -1;
        }
        if (dc->pix_fmt == AV_PIX_FMT_NONE) dc->pix_fmt = AV_PIX_FMT_YUV420P;
        dc->flags |= AV_CODEC_FLAG_LOW_DELAY;
        dec_ctx_ = dc;
        return 0;
    }

    int open_stream() {
        close_stream();
        AVFormatContext* i = nullptr;
        struct SwsContext* sc = nullptr;
        AVDictionary* opts = nullptr;
        int vidx = -1;
        bool used_hw = false;

        // 关键：不要设置 allowed_media_types —— 保持默认（全部轨），
        // 否则海康 openUrl 网关会对"只 SETUP 视频轨"的会话在 PLAY 时返回 500。
        av_dict_set(&opts, "rtsp_transport", "tcp", 0);
        av_dict_set(&opts, "stimeout", "5000000", 0);  // 5s socket 超时
        int ret = avformat_open_input(&i, url_.c_str(), nullptr, &opts);
        av_dict_free(&opts);
        if (ret < 0) {
            fprintf(stderr, "[py_videodec] 打开输入失败: %s\n",
                    av_err_str(ret).c_str());
            return -1;
        }
        i->flags |= AVFMT_FLAG_NOBUFFER;  // 低延迟
        if (avformat_find_stream_info(i, nullptr) < 0) {
            fprintf(stderr, "[py_videodec] 获取流信息失败\n");
            avformat_close_input(&i);
            return -1;
        }
        for (unsigned k = 0; k < i->nb_streams; k++) {
            if (i->streams[k]->codecpar->codec_type == AVMEDIA_TYPE_VIDEO) {
                vidx = (int)k;
                break;
            }
        }
        if (vidx < 0) {
            fprintf(stderr, "[py_videodec] 未找到视频流\n");
            avformat_close_input(&i);
            return -1;
        }

        if (open_decoder(i, vidx, &used_hw) < 0) {
            avformat_close_input(&i);
            return -1;
        }
        AVCodecContext* dc = dec_ctx_;

        out_w_ = output_width_ > 0 ? output_width_ : (dc->width & ~1);
        out_h_ = output_height_ > 0 ? output_height_ : (dc->height & ~1);
        if (out_w_ <= 0) out_w_ = dc->width & ~1;
        if (out_h_ <= 0) out_h_ = dc->height & ~1;
        if (out_w_ <= 0) out_w_ = 2;
        if (out_h_ <= 0) out_h_ = 2;

        sc = sws_getContext(dc->width, dc->height, dc->pix_fmt,
                            out_w_, out_h_, AV_PIX_FMT_BGR24,
                            SWS_BILINEAR, nullptr, nullptr, nullptr);
        if (!sc) {
            fprintf(stderr, "[py_videodec] 创建格式转换失败\n");
            close_stream();
            avformat_close_input(&i);
            return -1;
        }

        ifmt_ = i;
        video_idx_ = vidx;
        sws_ = sc;
        pkt_ = av_packet_alloc();
        frame_ = av_frame_alloc();
        bgr_buf_.resize((size_t)out_w_ * (size_t)out_h_ * 3u);
        if (!pkt_ || !frame_) {
            close_stream();
            avformat_close_input(&i);
            return -1;
        }
        if (verbose_) {
            fprintf(stderr, "[py_videodec] 解码器=%s 分辨率=%dx%d 输出=%dx%d\n",
                    used_hw ? "hard(h264/h265_ascend)" : "soft",
                    dc->width, dc->height, out_w_, out_h_);
        }
        return 0;
    }

    // ---- 转换 NV12 -> BGR24 到 bgr_buf_ ----
    int convert_to_bgr(const AVFrame* f) {
        uint8_t* dst[4] = {bgr_buf_.data(), nullptr, nullptr, nullptr};
        int dst_linesize[4] = {out_w_ * 3, 0, 0, 0};
        sws_scale(sws_, f->data, f->linesize, 0, f->height,
                  dst, dst_linesize);
        return 0;
    }
};

PYBIND11_MODULE(py_videodec, m) {
    m.doc() = "昇腾硬解码 py_videodec 替代实现（pybind11），"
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
                         int output_height) {
                 return std::unique_ptr<RtspDecoder>(new RtspDecoder(
                     url, decoder_type, timeout_reconnect, target_fps,
                     only_key_frame, device_id, output_width, output_height));
             }),
             py::arg("url"),
             py::arg("decoder_type") = 0,
             py::arg("timeout_reconnect") = 50,
             py::arg("target_fps") = 1.0,
             py::arg("only_key_frame") = 0,
             py::arg("device_id") = 0,
             py::arg("output_width") = 0,
             py::arg("output_height") = 0)
        .def("decode_frame", &RtspDecoder::decode_frame,
             "解码下一帧，返回 BGR uint8 numpy (H,W,3)；空帧返回 None")
        .def("release", &RtspDecoder::release, "释放解码资源");
}
