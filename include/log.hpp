// =============================================================
// log.hpp — 诊断日志接口（ASCEND_DEC_LOG=off|summary|frames）
//
// 每个 VideoDecoder 实例独占一个 DecodeTrace；环境变量关闭时
// DecodeTrace::create_from_env() 返回 nullptr，调用点只需 `if (trace_)`，
// 关闭时几乎零开销。实现见 src/log.cpp。
// =============================================================
#pragma once

#include <cstdint>
#include <memory>
#include <string>

// 调用方（worker/CLI）在每帧处理结束时补充给诊断日志的字段。
// 默认值 -1/false 表示本层未做该动作（例如 `target_fps` 跳过转换、未保存等）。
struct DecodeFrameExtra {
    double loop_ms = -1.0;          // worker/主循环本轮总耗时
    double conv_ms = -1.0;          // 像素格式转换耗时（未转换则为 -1）
    double encode_ms = -1.0;        // JPEG 编码耗时（CLI）
    double write_ms = -1.0;         // 落盘耗时（CLI）
    double save_ms = -1.0;          // 保存总耗时（CLI）
    int conv_path = -1;             // -1=未转换, 0=swscale
    bool published = false;         // 是否写入最新帧槽（Python worker）
    bool saved = false;             // 是否保存成功（CLI）
    bool pacing_skip = false;       // 本帧因 worker 限速跳过转换
    bool pacing_late_reset = false; // 落后超过一个周期后重新对齐到期时刻
    bool key_filtered = false;      // 仅关键帧过滤掉了本帧（Python only_key_frame）
};

// 硬解（VisionSDK VDEC）单帧阶段耗时与累计计数快照（由 VisionSdkVdec 产生，
// 解码核心转交日志）。未走硬解或字段不可用时为 -1。计数器为累计值，
// 日志侧按窗口差分。
struct DecodeLogVdecTiming {
    bool valid = false;
    double get_wait_ms = -1.0;      // hi_mpi_vdec_get_frame 等待耗时
    double ready_mono_ms = -1.0;    // worker 产出该帧的 CLOCK_MONOTONIC 毫秒
    double d2h_ms = -1.0;           // D2H 拷贝耗时
    double device_jpeg_ms = -1.0;   // 设备侧 JPEGE 编码/取流耗时
    double worker_iter_ms = -1.0;   // worker 单轮总耗时
    double queue_wait_ms = -1.0;    // worker 产出 -> receive_frame 取走
    int queue_len = -1;             // 产出时输出队列深度
    long long d2h_bytes = -1;       // 回传字节数（NV12 或 JPEG 压缩字节）
    uint64_t send_buf_full_retry = 0;
    uint64_t send_buf_full_wait_us = 0;
    uint64_t send_error = 0;
    uint64_t get_error = 0;
    uint64_t get_empty = 0;
    uint64_t display_skip = 0;
};

// 解码实例上下文（open/reconnect/分辨率变化时由 VideoDecoder 同步）。
struct DecodeLogContext {
    std::string decoder = "none";
    std::string src;                // 原始输入；logger 内部做账号脱敏
    std::string prefix;
    bool used_hw = false;
    bool live = false;
    int channel_id = -1;            // 昇腾 VDEC channel_id（多路排查用）
    int decode_mode = 0;
    double target_fps = 0.0;
    int sparse_tail = -1;
    int device_id = -1;             // 昇腾 device_id
    int src_w = 0;
    int src_h = 0;
    int out_w = 0;                  // 请求的 VDEC 输出尺寸（0=原尺寸）
    int out_h = 0;
    int pix_fmt = -1;               // AVPixelFormat 整型
    bool device_jpeg = false;       // 硬解实际启用设备侧 JPEG
    bool device_callback = false;   // 硬解实际启用设备侧帧回调（无整帧 D2H）
    int jpeg_quality = 0;
    std::string transport;          // tcp / udp
};

class DecodeTrace {
public:
    // 解析 ASCEND_DEC_LOG / INTERVAL / SAMPLE / SLOW_MS / FILE。
    // 关闭时返回 nullptr。
    static std::unique_ptr<DecodeTrace> create_from_env();
    ~DecodeTrace();

    DecodeTrace(const DecodeTrace&) = delete;
    DecodeTrace& operator=(const DecodeTrace&) = delete;

    // ---- 上下文与状态 ----
    void set_context(const DecodeLogContext& c);
    void on_stream_reset();
    void note_reconnect();
    void note_error(const std::string& reason);
    void begin_read_frame();
    double now_rel() const;

    // ---- 解复用侧（由 VideoDecoder::read_frame 调用） ----
    void on_video_packet(int64_t pts, int64_t dts, int pkt_size, bool key,
                         double demux_wait_ms, double tb_sec, bool live);
    void on_sparse_drop();
    void on_send_eagain();
    void on_packet_sent(int64_t pts);

    // ---- 解码输出帧（由 VideoDecoder::read_frame 调用） ----
    void on_frame_received(int64_t frame_pts, int pict_type, bool key,
                           double tb_sec, bool live,
                           const DecodeLogVdecTiming* vdec = nullptr);

    // ---- worker / CLI / 消费端 ----
    void frame_done(const DecodeFrameExtra& extra);
    void consumer(int seq_gap, double wait_ms, double slot_age_ms);

private:
    struct Impl;
    explicit DecodeTrace(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
