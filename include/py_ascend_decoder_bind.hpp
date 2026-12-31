// =============================================================
// py_ascend_decoder_bind.hpp — pybind11 模块 py_videodec 的 RtspDecoder 声明
//
// 定义 py_videodec.RtspDecoder 的类接口（产物 py_videodec.so）；
// 实现见 py_ascend_decoder_bind.cpp，解码核心见 decoder.h / decoder.cpp。
//
// 注意：本头依赖 pybind11（py::object / py::gil_scoped_release），
// 仅由 py_ascend_decoder_bind.cpp 使用，勿被非 pybind 目标 include。
// =============================================================
#pragma once

#include "decoder.h"

#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>

#include <condition_variable>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

namespace py = pybind11;

// 昇腾硬解码器 pybind11 封装：RTSP → BGR uint8 numpy (H, W, 3)。
// API 与旧 py_videodec.RtspDecoder 兼容。
class RtspDecoder {
public:
    RtspDecoder(const std::string& url,
                int decoder_type,
                int timeout_reconnect,
                double target_fps,
                int only_key_frame,
                int device_id,
                int output_width = 0,
                int output_height = 0,
                int channel_id = -1,
                int decode_mode = -1,
                int sparse_tail = -1);
    ~RtspDecoder();

    RtspDecoder(const RtspDecoder&) = delete;
    RtspDecoder& operator=(const RtspDecoder&) = delete;

    void release();
    // 返回“最新一帧”（后台线程持续全速解码消费，socket 不积压），
    // BGR uint8 numpy (H, W, 3)；已 release 或首帧前返回 None；重连耗尽抛 RuntimeError。
    py::object decode_frame();

    // ---- 诊断 / 软硬解判断（重连后可能变化）----
    bool used_hw();                    // 当前是否昇腾硬解（h264_visionsdk/h265_visionsdk）
    std::string decoder_name();        // 当前解码器名（如 h265_visionsdk / hevc）

private:
    void worker_loop();   // 后台消费线程：read_frame → convert → 更新最新帧槽

    std::string url_;
    int decoder_type_ = 0;
    int timeout_reconnect_ = 50;
    double target_fps_ = 0.0;
    double worker_max_fps_ = 0.0;  // 后台转 BGR/送槽限速（0=不限速）；随 target_fps 或 PY_VIDEODEC_WORKER_FPS
    bool only_key_frame_ = false;
    int device_id_ = 0;
    int channel_id_ = -1;
    int decode_mode_ = -1;  // 0=全解 1=仅I/P 2=仅关键帧；<0=环境/默认
    int sparse_tail_ = -1;  // decode_mode=2 时每关键帧后额外解 P 帧数（<0=自动）
    bool core_display_fps_ = false;  // true=由解码核心在 D2H 前按 target_fps 选帧
    // 此时硬解路径 worker 不再叠加限速，避免双重限频丢帧
    int output_width_ = 0;
    int output_height_ = 0;
    std::string decoder_choice_ = "auto";  // auto|hw|sw
    bool verbose_ = false;                 // PY_VIDEODEC_VERBOSE=1 打印解码器信息
    bool released_ = false;
    int max_reconnect_ = 3;         // 单次断流最大重连次数
    std::mutex mtx_;                // 保护槽/状态与并发释放
    std::unique_ptr<VideoDecoder> decoder_;   // 共享解码核心（仅 worker 线程访问）

    // ---- 后台解码线程与最新帧槽 ----
    std::thread worker_;
    std::condition_variable cv_;
    bool running_ = false;          // worker 运行标志（mtx_ 保护）
    bool fatal_ = false;            // worker 重连耗尽（mtx_ 保护）
    std::string fatal_reason_;
    uint64_t latest_seq_ = 0;       // 槽更新序号
    uint64_t last_returned_seq_ = 0;// 上次 decode_frame 返回序号
    int64_t latest_publish_us_ = 0; // 槽最近一次发布时间（steady_clock 微秒）
    std::vector<uint8_t> latest_bgr_;
    // worker 独占的写入缓冲：convert_into() 直写后与 latest_bgr_ 交换，
    // 避免 sws_buf_ → latest_bgr_ 的整帧拷贝；解码线程退出时随对象析构。
    std::vector<uint8_t> pending_bgr_;
    int latest_w_ = 0, latest_h_ = 0;
};
