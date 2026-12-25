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

#include <atomic>
#include <condition_variable>
#include <cstdint>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

class VisionSdkVdec {
public:
    VisionSdkVdec();
    ~VisionSdkVdec();

    VisionSdkVdec(const VisionSdkVdec&) = delete;
    VisionSdkVdec& operator=(const VisionSdkVdec&) = delete;

    // 打开 VDEC 通道并启动取帧线程。par 提供编码/宽高/extradata。
    bool open(const AVCodecParameters* par, int width, int height,
              int device_id, int channel_id, int decode_mode,
              std::string* err = nullptr);
    void close();

    // 送一个解复用后的视频包（内部经 mp4toannexb 转换后送 VDEC）。
    // 返回 0 成功，负值失败。
    int send_packet(const AVPacket* pkt, std::string* err = nullptr);

    // 发送 EOS 让 VDEC 排空尾帧。
    int flush(std::string* err = nullptr);

    // 取一帧。返回 1=成功（out 已填 NV12 AVFrame），0=暂无帧，
    // -1=已到 EOS。wait_ms>0 时在暂无帧时最多等待指定毫秒。
    int receive_frame(AVFrame* out, int wait_ms = 0);

    int channel_id() const { return channel_; }
    bool opened() const { return opened_; }

private:
    struct FrameEntry {
        AVFrame* frame = nullptr;
        bool eos = false;
    };

    bool open_channel(const AVCodecParameters* par, int width, int height,
                      int channel_id, int decode_mode, std::string* err);
    int create_channel(const hi_vdec_chn_attr& attr, int channel_id, std::string* err);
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
    int width_stride_ = 0;
    int height_stride_ = 0;
    bool sys_inited_ = false;
    bool recv_started_ = false;
    bool opened_ = false;
    bool first_packet_ = true;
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
};
