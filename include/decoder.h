// =============================================================
// decoder.h — 共享解码核心 VideoDecoder
//
// 基于 FFmpeg 解复用 + VisionSDK VDEC 硬解（失败回退软解）的解码器，被两个程序共用：
//   - ascend_decoder    （CLI：本地文件 / RTSP → JPEG 取帧）
//   - py_ascend_decoder_bind  （pybind11：RTSP → BGR numpy）
//
// 职责：打开输入、选择昇腾硬解（h264_visionsdk / h265_visionsdk）、
// 读取解码帧、按需像素格式 / 分辨率转换、RTSP 断流重连。
// =============================================================
#pragma once

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavformat/avformat.h>
#include <libavutil/imgutils.h>
#include <libavutil/pixdesc.h>
#include <libavutil/pixfmt.h>
#include <libavutil/time.h>
#include <libswscale/swscale.h>
}

#include "log.hpp"

#include <cstddef>
#include <cstdint>
#include <functional>
#include <memory>
#include <string>
#include <vector>

// 解码器选择策略
enum class DecoderChoice {
    Auto,  // 优先昇腾硬解，失败回退软解（默认）
    Hw,    // 强制昇腾硬解，找不到则失败
    Sw,    // 强制软解
};

// 设备侧解码帧视图：仅在 set_device_frame_callback() 的回调执行期间有效，
// 回调返回后设备帧缓冲区即被释放/归还，不可保存指针。
// 内存为设备侧 NV12：y_plane 指向 Y 平面，uv_plane 指向半平面 UV；
// 两者大小分别为 width_stride*height_stride 与 y_bytes/2。
// 下游可在回调内直接用 ACL/MindSpore/VisionSDK 消费该设备地址。
struct DeviceFrameView {
    int device_id = 0;
    int channel_id = -1;
    int width = 0;              // 显示宽（含 VDEC resize 输出尺寸）
    int height = 0;
    int width_stride = 0;       // 设备行 stride
    int height_stride = 0;
    int64_t pts = 0;
    int pict_type = 0;          // AV_PICTURE_TYPE_*
    bool key = false;
    void* y_plane = nullptr;    // 设备地址：Y 平面起点
    void* uv_plane = nullptr;   // 设备地址：UV 半平面起点
    size_t y_bytes = 0;
    size_t uv_bytes = 0;
};
using DeviceFrameCallback = std::function<void(const DeviceFrameView&)>;

class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // ---- 配置（须在 open() 之前设置） ----
    void set_transport(const std::string& t);   // RTSP 传输协议 tcp/udp，默认 tcp
    void set_decoder_choice(DecoderChoice c);   // 默认 Auto
    void set_device_id(int id);                 // 昇腾 device_id，默认 0
    void set_channel_id(int id);                // vdec channel_id（<0=自动分配空闲通道；多路可显式给不同值）
    void set_decode_mode(int mode);             // 解码帧型：0=全解 1=仅I/P(丢B) 2=仅关键帧I；<0=用环境/默认
    // 解复用层稀疏解码：只放行关键帧及其后 tail 个 P 帧，其余包直接丢弃。
    // 用于硬解忽略 skip_frame 的场景（如 VisionSDK VDEC），真正降低 VDEC 负载。
    // tail<0 = 自动（按 target_fps×GOP 计算每 GOP 保留帧数）。
    void set_keyframe_only(bool on, int tail = 0);
    void set_target_fps(double fps);            // 稀疏 tail 自动估算用
    // 可选解码输出尺寸（<=0 表示原尺寸）：满足 VDEC 对齐（宽16/高2，128..4096）时
    // 由 VDEC 硬件 resize 直接输出目标尺寸，减少 D2H 字节；否则由调用方 swscale。
    void set_output_size(int w, int h);
    // 低频取帧：>0 时在 D2H 前按时间戳只保留约 fps 帧（VDEC need_display=false），
    // 其余帧仍参与解码/参考链但不回传主机；<=0 表示全部输出（默认）。
    void set_display_fps(double fps);
    // 可选设备侧 JPEG 编码（VDEC → JPEGE）：开启后硬解帧在设备侧编码为 JPEG，
    // 只回传压缩字节（frame()->data[0]/buf[0]->size，format=AV_PIX_FMT_NONE）。
    // 软解或 JPEGE 初始化失败时自动回退原 host 路径（output_is_jpeg() 为 false）。
    void set_device_jpeg(bool on, int quality = 90);
    bool output_is_jpeg() const { return device_jpeg_active_; }
    // 设备侧帧回调（可选，须在 open() 之前设置）：硬解路径在 VDEC 取帧后直接
    // 以设备帧 NV12 地址调用回调，不执行整帧 D2H；read_frame() 仍返回元数据帧
    // （format=AV_PIX_FMT_NONE、data[0]=nullptr、width/height/pts/pict_type 有效）
    // 用于驱动解码循环。回调在 VDEC worker 线程执行（ACL context 已设置），
    // 不得阻塞或保存 DeviceFrameView 指针；回调抛异常会记一次 get_error 并丢弃该帧。
    // 软解回退或未走硬解时回调不生效，行为保持原 host 路径（device_frame_callback_active() 为 false）。
    void set_device_frame_callback(DeviceFrameCallback cb);
    bool device_frame_callback_active() const { return device_frame_cb_active_; }
    bool keyframe_only() const { return keyframe_only_; }
    void set_verbose(bool v);                   // 打印解码器信息到 stderr
    void set_log_prefix(const char* p);         // stderr 日志前缀（默认空）
    void set_max_reconnect(int n);              // 单次断流最大重连次数，默认 3
    void set_backoff_us(int64_t us);            // 重连初始退避微秒，默认 1000000

    // ---- 打开 / 关闭 ----
    // 打开输入（本地文件 / RTSP）；失败返回 false，err（可选）携带错误描述。
    bool open(const std::string& input, std::string* err = nullptr);
    void close();   // 关闭并释放全部资源（析构自动调用）

    // ---- 解码 ----
    // 读下一帧。返回 1 表示成功（帧在 frame() 中，用后须 av_frame_unref）；
    // 返回 0 表示流结束或断流（内部已释放解码资源，可用 reconnect() 重连）；
    // 返回 -1 表示致命错误。
    int read_frame();
    AVFrame* frame() { return frame_; }
    // 上一次 read_frame() 返回的帧是否来自关键包。VisionSDK VDEC 路径不设置
    // AVFrame.key_frame/pict_type，只能用“关键包后的第一帧”近似判定。
    bool last_packet_key() const { return last_pkt_key_; }

    // 尝试一次断流重连（带退避）。成功返回 true 并复位重连预算。
    // 预算耗尽返回 false（用 reconnect_left() 判断是否还有剩余次数）。
    bool reconnect();
    int reconnect_left() const { return reconnect_left_; }

    // ---- 像素格式转换 ----
    // 将 src 帧转换为 fmt / (req_w, req_h)（req_* <=0 表示用源尺寸偶数化），
    // 结果写入内部 buffer。成功返回 true 并输出 buffer 指针、每行字节数与
    // 实际输出宽高。返回指针在下次 open/convert/reconnect 前有效。
    bool convert(const AVFrame* src, AVPixelFormat fmt, int req_w, int req_h,
                 const uint8_t** data, int* linesize, int* out_w, int* out_h);

    // 与 convert() 相同，但直接写入调用方提供的连续缓冲区（按需 resize/复用），
    // 避免 swscale 结果先落内部临时缓冲、再整帧拷贝到调用方槽位的开销。
    // 成功返回 true，输出每行字节数与实际输出宽高；dst_buf 不足时自动扩容。
    bool convert_into(const AVFrame* src, AVPixelFormat fmt, int req_w, int req_h,
                      std::vector<uint8_t>& dst_buf, int* linesize,
                      int* out_w, int* out_h);

    // ---- 诊断日志（ASCEND_DEC_LOG=off|summary|frames，默认 off）----
    // 控制项：
    //   ASCEND_DEC_LOG           off|summary|frames（默认 off）
    //   ASCEND_DEC_LOG_INTERVAL  summary 周期秒（默认 1.0）
    //   ASCEND_DEC_LOG_SAMPLE    frames 模式每 N 帧输出一条（默认 1）
    //   ASCEND_DEC_LOG_SLOW_MS   慢帧阈值（本地端到端 ms，>0 时未命中采样也强制记录）
    //   ASCEND_DEC_LOG_FILE      输出文件路径（默认 stderr）
    // 关闭时所有接口为 no-op，几乎无开销。
    bool trace_enabled() const;
    // 调用方在每帧处理完成后调用：合并本帧 core 侧与调用方侧耗时/状态。
    void trace_frame_done(const DecodeFrameExtra& extra);
    // Python decode_frame() 返回最新帧时调用：记录槽年龄/消费快照。
    void trace_consumer(int seq_gap, double wait_ms, double slot_age_ms);

    // ---- 元数据 ----
    bool opened() const { return ifmt_ != nullptr; }
    bool is_rtsp() const { return is_rtsp_; }
    bool used_hw() const { return used_hw_; }
    const char* decoder_name() const { return decoder_name_; }
    int src_width() const { return src_w_; }
    int src_height() const { return src_h_; }
    AVPixelFormat src_pix_fmt() const { return src_pix_fmt_; }

private:
    std::string av_err(int err);   // av_strerror 包装
    int open_stream();             // 实际打开（open/reconnect 复用）
    int open_decoder();            // 选择并打开解码器
    bool should_display_packet(const AVPacket* pkt);   // D2H 前按 display_fps 选帧
    void close_stream();           // 释放解码资源（保留网络引用）
    void free_sws();
    bool ensure_sws(const AVFrame* src, AVPixelFormat fmt, int dst_w, int dst_h,
                   int flags);
    void trace_sync_context();

    // 配置
    std::string input_;
    std::string transport_ = "tcp";
    DecoderChoice choice_ = DecoderChoice::Auto;
    int device_id_ = 0;
    int channel_id_ = -1;          // <0 表示自动分配空闲通道
    int decode_mode_ = -1;         // <0 表示用环境 PY_VIDEODEC_DECODE_MODE / 默认全解
    bool verbose_ = false;
    std::unique_ptr<DecodeTrace> trace_;
    int decode_mode_active_ = 0;   // 环境/默认解析后的有效解码帧型

    // 解复用层稀疏解码（见 set_keyframe_only）
    bool keyframe_only_ = false;
    int sparse_tail_ = 0;          // 每关键帧后额外解 P 帧数（<0=自动）
    int tail_left_ = 0;            // 当前关键帧后剩余可解 P 帧数
    int64_t prev_key_pts_ = AV_NOPTS_VALUE;   // 上一个关键包 PTS（测 GOP）
    double target_fps_ = 0.0;      // 目标取帧帧率（自动 tail 用）
    int out_w_ = 0;                // 可选解码输出尺寸（0=原尺寸）
    int out_h_ = 0;
    bool device_jpeg_ = false;     // 请求设备侧 JPEG 编码
    int jpeg_quality_ = 90;
    bool device_jpeg_active_ = false;   // 硬解实际启用了设备侧 JPEG
    DeviceFrameCallback device_frame_cb_;
    bool device_frame_cb_active_ = false;   // 硬解实际启用了设备侧帧回调
    double display_fps_ = 0.0;     // 低频取帧 D2H 前限频（<=0=全部输出）
    int64_t next_display_pts_ = AV_NOPTS_VALUE;   // 下一个应输出帧目标 PTS
    int64_t display_interval_pts_ = 0;            // 输出间隔（stream time_base 单位）
    std::string prefix_;           // stderr 日志前缀
    int max_reconnect_ = 3;
    int reconnect_left_ = 3;
    int64_t backoff_us_ = 1000000;
    int64_t backoff_initial_ = 1000000;

    // 解码资源
    AVFormatContext* ifmt_ = nullptr;
    int video_idx_ = -1;
    AVCodecContext* dec_ctx_ = nullptr;
    AVPacket* pkt_ = nullptr;
    AVFrame* frame_ = nullptr;
    bool is_rtsp_ = false;

    // 异步解码（昇腾 VDEC 有自己的输出队列）状态：
    //   draining_       解复用已 EOF，已向解码器送 flush(NULL)，正在排空尾帧
    //   pending_key_frame_  已送出关键包、尚未取到对应帧
    //   last_pkt_key_   上一次返回帧是否源自关键包（供 only_key_frame）
    bool draining_ = false;
    bool flush_pending_ = false;  // flush(NULL) 因 EAGAIN 未送出，待 receive 腾空后重试
    bool pkt_pending_ = false;    // pkt_ 中有一个未成功送出的包（送包 EAGAIN 时保留重试）
    int pending_key_frame_ = 0;
    bool last_pkt_key_ = false;

    // 转换资源
    struct SwsContext* sws_ = nullptr;
    int sws_src_w_ = 0, sws_src_h_ = 0;
    AVPixelFormat sws_src_fmt_ = AV_PIX_FMT_NONE;
    int sws_dst_w_ = 0, sws_dst_h_ = 0;
    AVPixelFormat sws_dst_fmt_ = AV_PIX_FMT_NONE;
    int sws_flags_ = 0;
    uint8_t* sws_buf_ = nullptr;   // av_malloc，SIMD 对齐
    size_t sws_buf_size_ = 0;

    // 网络引用计数（进程级共享，多实例安全）
    bool net_inited_ = false;

    // 元数据
    bool used_hw_ = false;
    const char* decoder_name_ = "none";
    int src_w_ = 0, src_h_ = 0;
    AVPixelFormat src_pix_fmt_ = AV_PIX_FMT_NONE;
};
