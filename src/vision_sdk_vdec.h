// =============================================================
// vision_sdk_vdec.h — 基于 VisionSDK DVPP/HiMpi 的 VDEC 硬解通道
//
// 参考 VisionSDK mxBase 的 VideoDecoder / DvppWrapperWithHiMpi 路径：
//   - 创建/自动分配 VDEC channel
//   - 送 Annex-B 码流（H264/H265）到 VDEC
//   - 后台线程取帧并 D2H 拷贝为 AVFrame(NV12)
//
// 仅作为内部实现，对外的 VideoDecoder / py_videodec 接口保持不变。
// =============================================================
#pragma once

extern "C" {
#include <acl/acl.h>
#include <acl/dvpp/hi_dvpp.h>
#include <libavcodec/avcodec.h>
}

#include "decoder.h"

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <utility>
#include <vector>

// 单帧阶段耗时 + 累计计数（供诊断日志使用）。未硬解或不可用时为 -1/0。
struct VdecFrameTiming {
    double get_wait_ms = -1.0;
    double ready_mono_ms = -1.0;
    double d2h_ms = -1.0;
    double device_jpeg_ms = -1.0;
    double worker_iter_ms = -1.0;
    double queue_wait_ms = -1.0;
    int queue_len = -1;
    int64_t d2h_bytes = -1;
    uint64_t send_buf_full_retry = 0;
    uint64_t send_buf_full_wait_us = 0;
    uint64_t send_error = 0;
    uint64_t get_error = 0;
    uint64_t get_empty = 0;
    uint64_t display_skip = 0;
};

class VisionSdkVdec {
public:
    VisionSdkVdec();
    ~VisionSdkVdec();

    VisionSdkVdec(const VisionSdkVdec&) = delete;
    VisionSdkVdec& operator=(const VisionSdkVdec&) = delete;

    // 设备侧帧回调（须在 open() 前设置；回调在 worker 线程执行）。
    void set_device_frame_callback(DeviceFrameCallback cb);

    // 打开 VDEC 通道并启动取帧线程。par 提供编码/宽高/extradata。
    // out_width/out_height > 0 时启用 VDEC 硬件缩放（需 16/2 对齐且 128..4096）。
    // device_jpeg=true 时在设备侧用 JPEGE 编码为 JPEG，只 D2H 压缩字节
    // （AVFrame::data[0] 为 JPEG，format=AV_PIX_FMT_NONE，pkt_size=字节数）。
    bool open(const AVCodecParameters* par, int width, int height,
              int device_id, int channel_id, int decode_mode,
              int out_width = 0, int out_height = 0,
              bool device_jpeg = false, int jpeg_quality = 90,
              std::string* err = nullptr);
    void close();

    // 送一个解复用后的视频包（内部经 mp4toannexb 转换后送 VDEC）。
    // display=false 时标记 need_display=HI_FALSE：VDEC 仍解码/维护参考链，
    // 但取帧线程跳过该帧 D2H。返回 0 成功，负值失败。
    int send_packet(const AVPacket* pkt, bool display = true,
                    std::string* err = nullptr);

    // 发送 EOS 让 VDEC 排空尾帧。
    int flush(std::string* err = nullptr);

    // 取一帧。返回 1=成功（out 已填 NV12 AVFrame），0=暂无帧，
    // -1=已到 EOS。wait_ms>0 时在暂无帧时最多等待指定毫秒。
    int receive_frame(AVFrame* out, int wait_ms = 0);

    int channel_id() const { return channel_; }
    bool opened() const { return opened_; }
    bool device_jpeg_enabled() const { return device_jpeg_ && venc_chn_ >= 0; }
    // 最近一次 receive_frame() 成功返回帧的阶段耗时/累计计数快照。
    const VdecFrameTiming& last_timing() const { return last_timing_; }

private:
    struct FrameEntry {
        AVFrame* frame = nullptr;
        bool eos = false;
        VdecFrameTiming timing;
    };

    bool open_channel(const AVCodecParameters* par, int width, int height,
                      int channel_id, int decode_mode, std::string* err);
    int create_channel(const hi_vdec_chn_attr& attr, int channel_id, std::string* err);
    bool open_jpeg_encoder(std::string* err);
    void close_jpeg_encoder();
    AVFrame* encode_jpeg_frame(const hi_video_frame_info& src, uint32_t ws,
                               uint32_t hs, uint32_t out_w, uint32_t out_h);
    void worker_loop();
    void push_eos();
    void clear_queue();
    bool set_current_context();

    bool acl_ready_ = false;
    aclrtContext context_ = nullptr;
    int device_id_ = 0;
    int channel_ = -1;
    int width_ = 0;
    int height_ = 0;
    int out_width_ = 0;        // 0 = 不缩放，按输入分辨率输出
    int out_height_ = 0;
    int width_stride_ = 0;     // 输出帧行 stride（按输出尺寸对齐）
    int height_stride_ = 0;
    bool sys_inited_ = false;
    bool recv_started_ = false;
    bool opened_ = false;
    bool first_packet_ = true;
    bool device_jpeg_ = false;
    int jpeg_quality_ = 90;
    DeviceFrameCallback device_frame_cb_;
    int venc_chn_ = -1;
    bool venc_started_ = false;
    hi_payload_type payload_ = HI_PT_H264;
    hi_vdec_stream stream_info_{};
    std::vector<uint8_t> extradata_;
    AVBSFContext* bsf_ = nullptr;

    std::thread worker_;
    std::atomic<bool> running_{false};
    std::atomic<bool> flushing_{false};
    std::atomic<bool> eos_pushed_{false};

    std::mutex queue_mtx_;
    std::condition_variable queue_cv_;
    std::deque<FrameEntry> queue_;

    VdecFrameTiming last_timing_;
    std::atomic<uint64_t> send_buf_full_retry_{0};
    std::atomic<uint64_t> send_buf_full_wait_us_{0};
    std::atomic<uint64_t> send_error_{0};
    std::atomic<uint64_t> get_error_{0};
    std::atomic<uint64_t> get_empty_{0};
    std::atomic<uint64_t> display_skip_{0};
};
