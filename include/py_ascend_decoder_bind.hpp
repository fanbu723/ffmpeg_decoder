// =============================================================
// py_ascend_decoder_bind.hpp — pybind11 模块 py_ascend_decoder 的 RtspDecoder 声明
//
// 定义 py_ascend_decoder.RtspDecoder（替代旧 py_videodec.so）的类接口；
// 实现见 py_ascend_decoder_bind.cpp，解码核心见 decoder.h / decoder.cpp。
//
// 注意：本头依赖 pybind11（py::object / py::gil_scoped_release），
// 仅由 py_ascend_decoder_bind.cpp 使用，勿被非 pybind 目标 include。
// =============================================================
#pragma once

#include "decoder.h"

#include <pybind11/pybind11.h>
#include <pybind11/numpy.h>

#include <memory>
#include <mutex>
#include <string>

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
                int output_height = 0);
    ~RtspDecoder();

    RtspDecoder(const RtspDecoder&) = delete;
    RtspDecoder& operator=(const RtspDecoder&) = delete;

    void release();
    // 解码下一帧，返回 BGR uint8 numpy (H, W, 3)；无帧/EOF 返回 None。
    py::object decode_frame();

private:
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
    bool released_ = false;
    int max_reconnect_ = 3;         // 单次断流最大重连次数
    int64_t last_frame_time_us_ = 0;
    std::mutex mtx_;                // 保护 decode_frame/release 与状态，防并发释放崩溃
    std::unique_ptr<VideoDecoder> decoder_;   // 共享解码核心
};
