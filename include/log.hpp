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
    bool pacing_late_reset = false; // 保留字段（昇腾分支固定间隔限速，恒 false）
    bool key_filtered = false;      // 仅关键帧过滤掉了本帧（Python only_key_frame）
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
                           double tb_sec, bool live);

    // ---- worker / CLI / 消费端 ----
    void frame_done(const DecodeFrameExtra& extra);
    void consumer(int seq_gap, double wait_ms, double slot_age_ms);

private:
    struct Impl;
    explicit DecodeTrace(std::unique_ptr<Impl> impl);
    std::unique_ptr<Impl> impl_;
};
