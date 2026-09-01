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
#include <libavutil/opt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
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

        avformat_network_init();
        net_inited_ = true;
        last_frame_return_us_ = 0;
        reconnect_left_ = 3;

        open_stream_or_fail();  // 初始化失败抛 RuntimeError（与旧 py_videodec 一致）
    }

    ~RtspDecoder() {
        release();
    }

    void release() {
        if (released_) return;
        released_ = true;
        if (sws_) { sws_freeContext(sws_); sws_ = nullptr; }
        if (dec_ctx_) { avcodec_free_context(&dec_ctx_); dec_ctx_ = nullptr; }
        if (ifmt_) { avformat_close_input(&ifmt_); ifmt_ = nullptr; }
        if (pkt_) { av_packet_free(&pkt_); pkt_ = nullptr; }
        if (frame_) { av_frame_free(&frame_); frame_ = nullptr; }
        bgr_buf_.clear();
        if (net_inited_) { avformat_network_deinit(); net_inited_ = false; }
    }

    // 解码下一帧并返回 BGR uint8 numpy (H, W, 3)；无帧/EOF 返回 None。
    // 阻塞语义与旧 py_videodec 一致（producer 线程循环调用）。
    py::object decode_frame() {
        if (released_) return py::none();

        int w = 0, h = 0;
        bool got = false;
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
                int ret = av_read_frame(ifmt_, pkt_);
                if (ret < 0) {
                    av_packet_unref(pkt_);
                    if (is_rtsp_ && reconnect_left_ > 0) {
                        reconnect_left_--;
                        close_stream();
                        if (open_stream() == 0) {
                            if (target_fps_ > 0.0) av_usleep(100000);  // 避免重连风暴
                            continue;
                        }
                    }
                    break;  // 无可读帧 -> None
                }
                if (pkt_->stream_index != video_idx_) {
                    av_packet_unref(pkt_);
                    continue;
                }
                int sr = avcodec_send_packet(dec_ctx_, pkt_);
                av_packet_unref(pkt_);
                if (sr < 0) continue;

                while (avcodec_receive_frame(dec_ctx_, frame_) == 0) {
                    if (only_key_frame_ && !frame_->key_frame) continue;
                    if (convert_to_bgr(frame_) < 0) continue;
                    w = out_w_;
                    h = out_h_;
                    got = true;
                    last_frame_return_us_ = av_gettime();
                    break;
                }
                if (got) break;
            }
        }  // 重新获取 GIL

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
    bool is_rtsp_ = false;
    bool net_inited_ = false;
    bool released_ = false;
    int reconnect_left_ = 0;
    int64_t last_frame_return_us_ = 0;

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
        fprintf(stderr, "[py_videodec] 解码器=%s 分辨率=%dx%d 输出=%dx%d\n",
                used_hw ? "hard(h264/h265_ascend)" : "soft",
                dc->width, dc->height, out_w_, out_h_);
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
    m.attr("__version__") = "2.0.0";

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
