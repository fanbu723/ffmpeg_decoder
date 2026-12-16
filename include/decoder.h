// =============================================================
// decoder.h — 共享解码核心 VideoDecoder
//
// 基于 FFmpeg 的视频解码器，被两个程序共用：
//   - sophon_decoder              （CLI：本地文件 / RTSP → JPEG 取帧）
//   - py_sophon_decoder_bind      （pybind11：RTSP → BGR numpy）
//
// 职责：打开输入、选择 Sophon VPU 硬解（h264_bm / hevc_bm）、
// 读取解码帧、按需像素格式 / 分辨率转换、RTSP 断流重连。
//
// Sophon（BM1684X / libsophon）平台要点：
//   - 硬解解码器名为 h264_bm / hevc_bm（FFmpeg 4.1.3-sophon）；
//   - bm 硬解输出 AV_PIX_FMT_NV12（不是 YUV420P），swscale 可直接转 BGR/JPEG；
//   - bm 硬解把每一帧 AVFrame.key_frame 都置 1，**不能**用它判断关键帧；
//     本类改用 AVFrame.pict_type==I 或“关键包→首个输出帧”标记；
//   - bm 解码器有内部帧延迟（实测约 6 帧），EOF/断流需送 NULL flush 取尾帧；
//   - avcodec_find_decoder(id) 在本平台默认返回硬解（h264_bm/h265_bm），
//     强制软解必须按名找（h264 / hevc / ...）。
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

#include <cstdint>
#include <memory>
#include <string>

// 解码器选择策略
enum class DecoderChoice {
    Auto,  // 优先 Sophon VPU 硬解（h264_bm/hevc_bm），失败回退软解（默认）
    Hw,    // 强制 bm 硬解，找不到则失败
    Sw,    // 强制软解
};

class VideoDecoder {
public:
    VideoDecoder();
    ~VideoDecoder();

    VideoDecoder(const VideoDecoder&) = delete;
    VideoDecoder& operator=(const VideoDecoder&) = delete;

    // ---- 配置（须在 open() 之前设置） ----
    void set_transport(const std::string& t);   // RTSP 传输协议 tcp/udp，默认 tcp
    void set_decoder_choice(DecoderChoice c);   // 默认 Auto
    void set_device_id(int id);                 // Sophon 设备索引（bm sophon_idx；SoC 恒为 0）
    void set_channel_id(int id);                // VPU 解码核 core_idx（>=0 时生效；1684X 最大 1）
    void set_decode_mode(int mode);             // 解码帧型：0=全解 1=仅I/P(丢B) 2=仅关键帧I；<0=用环境/默认
                                                // 注：mode=2 在解复用层丢非关键包（硬/软解都生效），可配
                                                // set_sparse_tail() 额外解关键帧后的若干 P 帧
    // 关键帧锚定稀疏解码（低频取帧的关键优化）：只在解复用层把关键帧及其后
    // tail 个 P 帧送进解码器，其余包直接丢弃。解复用仍全速读包 → socket 不
    // 积压、延迟不爬升；解码量降为原来的约 1/(GOP*fps/目标帧率)。tail=0 只解关键帧。
    // tail=-1 表示【自动】：运行时测出源 GOP，再按 target_fps 自动算每 GOP 保留帧数
    // N=ceil(target_fps*GOP)+1（末位 +1 为余量），tail=N-1（不同摄像头 GOP 不同也无需人工填）。
    // 须在 open(target_fps) 之前调用；decode_mode=2 时等价于自动开启。
    void set_keyframe_only(bool on, int tail = 0);
    // 稀疏自动模式所需的目标帧率（tail<0 时用）。须在 open() 之前设置。
    void set_target_fps(double fps) { target_fps_ = fps; }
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

    // 零中间拷贝版本：直接写入调用方 buffer（内部不再分配 sws_buf_）。
    // buffer 大小须 >= converted_buffer_size(fmt, req_w, req_h)（按 32 字节对齐计算）。
    // 成功后返回主平面 linesize / 实际输出宽高；linesize 可能大于 req_w*bytes
    // （宽不是 32 倍数时），拷贝到紧凑 numpy/文件时需按行用 linesize。
    size_t converted_buffer_size(AVPixelFormat fmt, int req_w, int req_h) const;
    bool convert_into(const AVFrame* src, AVPixelFormat fmt, int req_w, int req_h,
                      uint8_t* dst, int* linesize, int* out_w, int* out_h);

    // ---- 诊断日志（SOPHON_DEC_LOG=off|summary|frames，默认 off）----
    // 控制项：
    //   SOPHON_DEC_LOG        off|summary|frames（默认 off）
    //   SOPHON_DEC_LOG_INTERVAL  summary 周期秒（默认 1.0）
    //   SOPHON_DEC_LOG_SAMPLE    frames 模式每 N 帧输出一条（默认 1）
    //   SOPHON_DEC_LOG_SLOW_MS   慢帧阈值（本地端到端 ms，>0 时未命中采样也强制记录）
    //   SOPHON_DEC_LOG_FILE      输出文件路径（默认 stderr）
    // 关闭时所有接口为 no-op，几乎无开销。
    bool trace_enabled() const;
    // 调用方在每帧处理完成后调用：合并本帧 core 侧与调用方侧耗时/状态。
    void trace_frame_done(const DecodeFrameExtra& extra);
    // Python decode_frame() 返回最新帧时调用：记录槽年龄/消费快照。
    void trace_consumer(int seq_gap, double wait_ms, double slot_age_ms);
    bool last_convert_used_bmcv() const { return last_cvt_bmcv_; }

    // ---- 元数据 ----
    bool opened() const { return ifmt_ != nullptr; }
    bool is_rtsp() const { return is_rtsp_; }
    bool used_hw() const { return used_hw_; }
    const char* decoder_name() const { return decoder_name_; }
    // 最近一次返回的帧是否为关键帧（I 帧）。
    // bm 硬解把 AVFrame.key_frame 全置 1，不可用；本类用两个来源之一：
    //   - AVFrame.pict_type == AV_PICTURE_TYPE_I（bm 实测准确）；
    //   - “送入关键包后吐出的首个输出帧”标记（兜底，兼容不填 pict_type 的解码器）。
    bool last_packet_key() const { return last_pkt_key_; }
    int src_width() const { return src_w_; }
    int src_height() const { return src_h_; }
    AVPixelFormat src_pix_fmt() const { return src_pix_fmt_; }

    // 周期性重建解码器的间隔（秒）。bm VPU 会话会持有 dma-buf/ion 内存与 /dev/
    // bm-vpp 句柄；长时间单会话若观察到设备内存只增不减，可开启周期性重建兜底
    // （只重建 codec，保留 RTSP 连接，在关键帧上重建）。0 = 关闭。
    // 默认取环境变量 SOPHON_DEC_REBUILD_SEC（默认 0=关闭；实测 bm 开/关无 fd 泄漏）。
    void set_rebuild_interval_sec(double sec);
    int64_t rebuild_interval_us() const { return rebuild_interval_us_; }

private:
    std::string av_err(int err);   // av_strerror 包装
    int open_stream(std::string* err = nullptr);   // 实际打开（open/reconnect 复用）
    int open_decoder(bool rebuilding = false);     // 选择并打开解码器
    void close_stream();           // 释放解码资源（保留网络引用）
    void free_sws_ctx();           // 只释放 sws 上下文（不动转换缓冲）
    void free_sws();               // 释放 sws 上下文 + 转换缓冲
    bool rebuild_due() const;      // 到了周期性重建时间？（仅硬解）
    int rebuild_decoder();         // 关键帧上重建 codec（回收 dma-buf/fd）
    void dst_dims(int req_w, int req_h, int* w, int* h) const;  // 计算输出尺寸
    bool ensure_sws(const AVFrame* src, AVPixelFormat fmt, int dst_w, int dst_h);
    std::unique_ptr<DecodeTrace> trace_;
    void trace_sync_context();
    bool last_cvt_bmcv_ = false;
    int decode_mode_active_ = 0;
    // bmcv 硬件 CSC 路径（NV12 → BGR24/RGB24）。不满足条件或初始化失败返回
    // false，由调用方回退 swscale。dst_linesize 为调用方缓冲的行字节数。
    bool convert_into_bmcv(const AVFrame* src, AVPixelFormat fmt, int dst_w,
                           int dst_h, uint8_t* dst, int dst_linesize);
    void free_bmcv();

    // 配置
    std::string input_;
    std::string transport_ = "tcp";
    DecoderChoice choice_ = DecoderChoice::Auto;
    int device_id_ = 0;
    int channel_id_ = -1;          // <0 表示不设置（插件默认）
    // 上述成员在 open_stream/open_decoder 成功后同步给诊断日志上下文。
    int decode_mode_ = -1;         // <0 表示用环境 PY_VIDEODEC_DECODE_MODE / 默认全解
    bool keyframe_only_ = false;   // 解复用层只放行关键帧(+tail 个 P 帧)
    int sparse_tail_ = 0;          // 每个关键帧后额外解的 P 帧数（-1=自动按 target_fps+GOP 算）
    int tail_left_ = 0;            // 当前关键帧后还可解的 P 帧计数
    double target_fps_ = 0.0;      // 稀疏自动模式的目标帧率（<=0 时自动模式退化为只解关键帧）
    int64_t prev_key_pts_ = AV_NOPTS_VALUE;  // 上一个关键包 PTS（测 GOP 用）
    double last_gop_sec_ = 0.0;    // 最近一次测得的 GOP 秒数
    bool verbose_ = false;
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
    bool last_pkt_key_ = false;
    bool draining_ = false;        // 已送 flush(NULL) 包，正在取尾帧
    int pending_key_frame_ = 0;    // 刚送入关键包：下一帧标记为关键帧
    int64_t dec_opened_us_ = 0;    // 当前解码器打开时刻（周期性重建计时）
    int64_t rebuild_interval_us_ = 0;          // 周期性重建间隔，0=关闭（bm 默认关闭）
    bool hw_lies_key_frame_ = false;  // 硬解按 pict_type 判关键帧（bm 的 key_frame 全 1）

    // 转换资源
    struct SwsContext* sws_ = nullptr;
    int sws_src_w_ = 0, sws_src_h_ = 0;
    AVPixelFormat sws_src_fmt_ = AV_PIX_FMT_NONE;
    int sws_dst_w_ = 0, sws_dst_h_ = 0;
    AVPixelFormat sws_dst_fmt_ = AV_PIX_FMT_NONE;
    uint8_t* sws_buf_ = nullptr;   // av_malloc，SIMD 对齐
    size_t sws_buf_size_ = 0;

    // bmcv 硬件 CSC（NV12 → BGR/RGB，走 VPP 核，CPU 只做 H2D/D2H 拷贝）。
    // 实测 1080p 每帧 7.5ms，而 swscale 为 62ms（约 8 倍）。
    // SOPHON_DEC_CSC=sws 可强制回退 swscale（排障 / 对比用）。
    struct BmcvCtx;
    BmcvCtx* bmcv_ = nullptr;
    bool csc_bmcv_enabled_ = true;
    bool csc_bmcv_failed_ = false;   // 初始化/运行失败后本次会话不再尝试

    // 网络引用计数（进程级共享，多实例安全）
    bool net_inited_ = false;

    // 元数据
    bool used_hw_ = false;
    const char* decoder_name_ = "none";
    int src_w_ = 0, src_h_ = 0;
    AVPixelFormat src_pix_fmt_ = AV_PIX_FMT_NONE;
};
