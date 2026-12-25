// =============================================================
// vision_sdk_vdec.cpp — VisionSDK DVPP/HiMpi VDEC 硬解实现
//
// 与 VisionSDK mxBase 的 VideoDecoder(DvppWrapperWithHiMpi) 使用同一套
// hi_mpi_vdec_* 调用路径：
//   1. ACL context + hi_mpi_sys_init
//   2. hi_mpi_vdec_create_chn（指定通道被占用时顺序寻找空闲通道）
//   3. 码流经 mp4toannexb 转为 Annex-B 后 H2D，送 hi_mpi_vdec_send_stream
//   4. 后台线程 hi_mpi_vdec_get_frame 取帧，D2H 转成 AVFrame(NV12)
// =============================================================
#include "vision_sdk_vdec.h"

#include <algorithm>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <unistd.h>

namespace {

constexpr int kRefFrameNum = 8;
constexpr int kDisplayFrameNum = 2;
constexpr int kVdecTimeoutMs = 1000;
constexpr int kVdecGetTimeoutMs = 100;
constexpr int kVdecSleepUs = 1000;
constexpr int kWidthAlign = 16;
constexpr int kHeightAlign = 2;
constexpr int kMaxChannelNum = 256;
constexpr int kYuvSizeNum = 3;
constexpr int kYuvSizeDen = 2;

std::mutex g_acl_mtx;
bool g_acl_inited = false;

bool acl_init_once(std::string* err) {
    std::lock_guard<std::mutex> lk(g_acl_mtx);
    if (g_acl_inited) return true;
    aclError ret = aclInit(nullptr);
    if (ret != 0 && ret != ACL_ERROR_REPEAT_INITIALIZE) {
        if (err) *err = "aclInit failed, ret=" + std::to_string(ret);
        return false;
    }
    g_acl_inited = true;
    return true;
}

int align_up(int v, int a) { return ((v + a - 1) / a) * a; }

}  // namespace

VisionSdkVdec::VisionSdkVdec() = default;

VisionSdkVdec::~VisionSdkVdec() { close(); }

bool VisionSdkVdec::set_current_context() {
    if (!context_) return false;
    return aclrtSetCurrentContext(context_) == 0;
}

bool VisionSdkVdec::open(const AVCodecParameters* par, int width, int height,
                         int device_id, int channel_id, int decode_mode,
                         std::string* err) {
    close();
    std::string local_err;
    if (!par) {
        if (err) *err = "codec parameters is null";
        return false;
    }
    if (!acl_init_once(&local_err)) {
        if (err) *err = local_err;
        return false;
    }
    device_id_ = device_id;
    width_ = width;
    height_ = height;
    width_stride_ = align_up(width, kWidthAlign);
    height_stride_ = align_up(height, kHeightAlign);

    if (aclrtSetDevice(device_id_) != 0) {
        if (err) *err = "aclrtSetDevice failed, device=" + std::to_string(device_id_);
        return false;
    }
    if (aclrtCreateContext(&context_, device_id_) != 0 || !context_) {
        if (err) *err = "aclrtCreateContext failed, device=" + std::to_string(device_id_);
        close();
        return false;
    }
    acl_ready_ = true;
    if (!set_current_context()) {
        if (err) *err = "aclrtSetCurrentContext failed";
        close();
        return false;
    }

    if (par->codec_id == AV_CODEC_ID_H264) {
        payload_ = HI_PT_H264;
    } else if (par->codec_id == AV_CODEC_ID_HEVC) {
        payload_ = HI_PT_H265;
    } else {
        if (err) *err = "VisionSDK VDEC only supports H264/H265";
        close();
        return false;
    }

    if (width_ < 128 || height_ < 128 || width_ > 4096 || height_ > 4096) {
        if (err) *err = "invalid resolution for VDEC: " + std::to_string(width_) + "x" + std::to_string(height_);
        close();
        return false;
    }

    // 与 FFmpeg-Ascend 插件一致：将 MP4 的 avcC/hvcC 包转成 Annex-B 送 VDEC。
    const AVBitStreamFilter* bsf = av_bsf_get_by_name(
        par->codec_id == AV_CODEC_ID_H264 ? "h264_mp4toannexb" : "hevc_mp4toannexb");
    if (!bsf) {
        if (err) *err = "bitstream filter not found";
        close();
        return false;
    }
    if (av_bsf_alloc(bsf, &bsf_) < 0) {
        if (err) *err = "av_bsf_alloc failed";
        close();
        return false;
    }
    if (avcodec_parameters_copy(bsf_->par_in, par) < 0 || av_bsf_init(bsf_) < 0) {
        if (err) *err = "bitstream filter init failed";
        close();
        return false;
    }
    if (par->extradata && par->extradata_size > 0) {
        extradata_.assign(par->extradata, par->extradata + par->extradata_size);
    }

    first_packet_ = true;
    flushing_ = false;
    eos_pushed_ = false;
    channel_ = -1;
    recv_started_ = false;
    sys_inited_ = false;

    if (!open_channel(par, width_, height_, channel_id, decode_mode, &local_err)) {
        if (err) *err = local_err;
        close();
        return false;
    }

    opened_ = true;
    running_ = true;
    worker_ = std::thread(&VisionSdkVdec::worker_loop, this);
    return true;
}

bool VisionSdkVdec::open_channel(const AVCodecParameters* par, int width, int height,
                                 int channel_id, int decode_mode, std::string* err) {
    (void)par;
    if (hi_mpi_sys_init() != 0) {
        if (err) *err = "hi_mpi_sys_init failed";
        return false;
    }
    sys_inited_ = true;

    hi_vdec_chn_attr attr{};
    attr.type = payload_;
    attr.mode = HI_VDEC_SEND_MODE_FRAME;
    attr.pic_width = width;
    attr.pic_height = height;
    attr.stream_buf_size = static_cast<hi_u32>(width) * height * kYuvSizeNum / kYuvSizeDen;
    attr.frame_buf_cnt = kRefFrameNum + kDisplayFrameNum + 1;

    hi_pic_buf_attr buf_attr{};
    buf_attr.width = width;
    buf_attr.height = height;
    buf_attr.align = 0;
    buf_attr.bit_width = HI_DATA_BIT_WIDTH_8;
    buf_attr.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    buf_attr.compress_mode = HI_COMPRESS_MODE_NONE;
    attr.frame_buf_size = hi_vdec_get_pic_buf_size(attr.type, &buf_attr);
    attr.video_attr.ref_frame_num = kRefFrameNum;
    attr.video_attr.temporal_mvp_en = HI_TRUE;
    attr.video_attr.tmv_buf_size = hi_vdec_get_tmv_buf_size(attr.type, width, height);

    if (create_channel(attr, channel_id, err) != 0) return false;

    hi_vdec_chn_param chn_param{};
    hi_s32 pr = hi_mpi_vdec_get_chn_param(channel_, &chn_param);
    if (pr != 0) {
        if (err) *err = "hi_mpi_vdec_get_chn_param failed, ret=" + std::to_string(pr);
        return false;
    }
    // 与 VisionSDK DvppWrapperWithHiMpi / FFmpeg-Ascend 插件保持一致：
    // 310P VDEC 只接受 IPB 模式；skip_frame / 稀疏降载在解复用层处理。
    (void)decode_mode;
    chn_param.video_param.dec_mode = HI_VIDEO_DEC_MODE_IPB;
    chn_param.video_param.compress_mode = HI_COMPRESS_MODE_HFBC;
    chn_param.video_param.video_format = HI_VIDEO_FORMAT_TILE_64x16;
    chn_param.display_frame_num = kDisplayFrameNum;
    chn_param.video_param.out_order = HI_VIDEO_OUT_ORDER_DISPLAY;
    pr = hi_mpi_vdec_set_chn_param(channel_, &chn_param);
    if (pr != 0) {
        if (err) *err = "hi_mpi_vdec_set_chn_param failed, ret=" + std::to_string(pr);
        return false;
    }
    pr = hi_mpi_vdec_start_recv_stream(channel_);
    if (pr != 0) {
        if (err) *err = "hi_mpi_vdec_start_recv_stream failed, ret=" + std::to_string(pr);
        return false;
    }
    recv_started_ = true;
    return true;
}

int VisionSdkVdec::create_channel(const hi_vdec_chn_attr& attr, int channel_id, std::string* err) {
    int start = channel_id;
    if (start < 0 || start >= kMaxChannelNum) start = 0;
    hi_s32 last_ret = 0;
    for (int i = 0; i < kMaxChannelNum; ++i) {
        int chn = (start + i) % kMaxChannelNum;
        last_ret = hi_mpi_vdec_create_chn(chn, &attr);
        if (last_ret == 0) {
            if (channel_id >= 0 && chn != channel_id) {
                fprintf(stderr, "[visionsdk] Vdec channel %d 被占用，自动使用空闲通道 %d\n",
                        channel_id, chn);
            }
            channel_ = chn;
            return 0;
        }
        if (static_cast<unsigned int>(last_ret) == HI_ERR_VDEC_EXIST ||
            (static_cast<unsigned int>(last_ret) == HI_ERR_VDEC_INVALID_CHN_ID && i > 0)) {
            continue;
        }
        break;
    }
    if (err) {
        *err = "hi_mpi_vdec_create_chn failed, ret=" + std::to_string(last_ret);
    }
    return -1;
}

int VisionSdkVdec::send_packet(const AVPacket* pkt, std::string* err) {
    if (!opened_ || !set_current_context()) {
        if (err) *err = "VDEC not opened";
        return -1;
    }
    if (!pkt || pkt->size <= 0) return 0;

    AVPacket in_pkt{};
    AVPacket filtered{};
    if (av_packet_ref(&in_pkt, pkt) < 0) {
        if (err) *err = "av_packet_ref failed";
        return -1;
    }
    int ret = av_bsf_send_packet(bsf_, &in_pkt);
    if (ret < 0) {
        av_packet_unref(&in_pkt);
        if (err) *err = "av_bsf_send_packet failed";
        return -1;
    }
    ret = av_bsf_receive_packet(bsf_, &filtered);
    av_packet_unref(&in_pkt);
    if (ret < 0) {
        av_packet_unref(&filtered);
        if (err) *err = "av_bsf_receive_packet failed";
        return -1;
    }
    if (filtered.size <= 0) {
        av_packet_unref(&filtered);
        return 0;
    }

    auto send_one = [&](const uint8_t* data, int size, int64_t pts,
                        bool display, bool eos) -> int {
        hi_vdec_stream stream{};
        hi_vdec_pic_info pic{};
        stream.pts = static_cast<hi_u64>(pts);
        stream.addr = nullptr;
        stream.len = 0;
        stream.end_of_frame = eos ? HI_FALSE : HI_TRUE;
        stream.end_of_stream = eos ? HI_TRUE : HI_FALSE;
        stream.need_display = display ? HI_TRUE : HI_FALSE;

        hi_u8* stream_buf = nullptr;
        void* pic_buf = nullptr;
        if (!eos && data && size > 0) {
            int r = hi_mpi_dvpp_malloc(static_cast<hi_u32>(device_id_),
                                       reinterpret_cast<hi_void**>(&stream_buf),
                                       static_cast<hi_u64>(size));
            if (r != 0) {
                if (err) *err = "hi_mpi_dvpp_malloc stream failed";
                return -1;
            }
            r = aclrtMemcpy(stream_buf, static_cast<size_t>(size), data,
                            static_cast<size_t>(size), ACL_MEMCPY_HOST_TO_DEVICE);
            if (r != 0) {
                hi_mpi_dvpp_free(stream_buf);
                if (err) *err = "aclrtMemcpy H2D failed";
                return -1;
            }
            stream.addr = stream_buf;
            stream.len = static_cast<hi_u32>(size);

            uint32_t pic_size = static_cast<uint32_t>(width_stride_ * height_stride_) *
                                kYuvSizeNum / kYuvSizeDen;
            r = hi_mpi_dvpp_malloc(static_cast<hi_u32>(device_id_), &pic_buf,
                                   static_cast<hi_u64>(pic_size));
            if (r != 0) {
                hi_mpi_dvpp_free(stream_buf);
                if (err) *err = "hi_mpi_dvpp_malloc picture failed";
                return -1;
            }
            pic.width = 0;
            pic.height = 0;
            pic.width_stride = static_cast<hi_u32>(width_stride_);
            pic.height_stride = static_cast<hi_u32>(height_stride_);
            pic.buffer_size = pic_size;
            pic.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
            pic.vir_addr = reinterpret_cast<hi_u64>(pic_buf);
        } else if (!eos) {
            stream.addr = nullptr;
            stream.len = 0;
        }

        hi_s32 r = 0;
        if (eos) {
            pic.vir_addr = 0;
            pic.buffer_size = 0;
            pic.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
        }
        const hi_s32 timeout = eos ? -1 : kVdecTimeoutMs;
        do {
            r = hi_mpi_vdec_send_stream(channel_, &stream, &pic, timeout);
            if (static_cast<unsigned int>(r) == HI_ERR_VDEC_BUF_FULL) usleep(kVdecSleepUs);
        } while (static_cast<unsigned int>(r) == HI_ERR_VDEC_BUF_FULL);
        if (r != 0) {
            if (stream_buf) hi_mpi_dvpp_free(stream_buf);
            if (pic_buf) hi_mpi_dvpp_free(pic_buf);
            if (err) *err = "hi_mpi_vdec_send_stream failed, ret=" + std::to_string(r);
            return -1;
        }
        return 0;
    };

    if (first_packet_) {
        if (!extradata_.empty()) {
            if (send_one(extradata_.data(), static_cast<int>(extradata_.size()),
                         filtered.pts, false, false) != 0) {
                av_packet_unref(&filtered);
                return -1;
            }
        }
        first_packet_ = false;
    }

    int r = send_one(filtered.data, filtered.size, filtered.pts, true, false);
    av_packet_unref(&filtered);
    if (r != 0) return -1;
    return 0;
}

int VisionSdkVdec::flush(std::string* err) {
    if (!opened_ || !set_current_context()) {
        if (err) *err = "VDEC not opened";
        return -1;
    }
    if (flushing_) return 0;

    hi_vdec_stream stream{};
    hi_vdec_pic_info pic{};
    stream.addr = nullptr;
    stream.len = 0;
    stream.end_of_frame = HI_FALSE;
    stream.end_of_stream = HI_TRUE;
    stream.need_display = HI_TRUE;
    pic.vir_addr = 0;
    pic.buffer_size = 0;
    pic.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    hi_s32 r = hi_mpi_vdec_send_stream(channel_, &stream, &pic, -1);
    if (r != 0) {
        if (err) *err = "hi_mpi_vdec_send_stream(EOS) failed, ret=" + std::to_string(r);
        return -1;
    }
    flushing_ = true;
    return 0;
}

void VisionSdkVdec::push_eos() {
    if (eos_pushed_.exchange(true)) return;
    FrameEntry entry;
    entry.eos = true;
    {
        std::lock_guard<std::mutex> lk(queue_mtx_);
        queue_.push_back(entry);
    }
    queue_cv_.notify_all();
}

void VisionSdkVdec::worker_loop() {
    if (!set_current_context()) {
        fprintf(stderr, "[visionsdk] worker aclrtSetCurrentContext failed\n");
        push_eos();
        return;
    }
    while (running_) {
        hi_video_frame_info frame{};
        hi_vdec_stream stream{};
        hi_vdec_supplement_info supp{};
        hi_s32 ret = hi_mpi_vdec_get_frame(channel_, &frame, &supp, &stream, kVdecGetTimeoutMs);
        if (ret != 0) {
            if (flushing_ && static_cast<unsigned int>(ret) == HI_ERR_VDEC_BUF_EMPTY) {
                push_eos();
                break;
            }
            continue;
        }
        if (stream.addr) hi_mpi_dvpp_free(stream.addr);
        const uint32_t dec_result = frame.v_frame.frame_flag;
        if (dec_result != 0 && frame.v_frame.virt_addr[0]) {
            hi_mpi_dvpp_free(frame.v_frame.virt_addr[0]);
        }
        if (dec_result != 0 || frame.v_frame.virt_addr[0] == nullptr ||
            stream.need_display == HI_FALSE) {
            hi_mpi_vdec_release_frame(channel_, &frame);
            continue;
        }

        uint32_t ws = frame.v_frame.width_stride[0];
        uint32_t hs = frame.v_frame.height_stride[0];
        if (ws == 0) ws = frame.v_frame.width;
        if (hs == 0) hs = frame.v_frame.height;

        AVFrame* f = av_frame_alloc();
        bool ok = false;
        if (f && frame.v_frame.pixel_format == HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420 &&
            ws > 0 && hs > 0) {
            f->format = AV_PIX_FMT_NV12;
            f->width = static_cast<int>(ws);
            f->height = static_cast<int>(hs);
            if (av_frame_get_buffer(f, 0) == 0 && f->data[0] && f->data[1] &&
                f->linesize[0] >= static_cast<int>(ws) &&
                f->linesize[1] >= static_cast<int>(ws)) {
                const uint8_t* dev = static_cast<const uint8_t*>(frame.v_frame.virt_addr[0]);
                bool copy_ok = true;
                auto copy_plane = [&](uint8_t* dst, int dst_stride, const uint8_t* src,
                                      uint32_t rows) -> bool {
                    if (dst_stride == static_cast<int>(ws)) {
                        return aclrtMemcpy(dst, static_cast<size_t>(rows) * ws, src,
                                           static_cast<size_t>(rows) * ws,
                                           ACL_MEMCPY_DEVICE_TO_HOST) == 0;
                    }
                    for (uint32_t r = 0; r < rows; ++r) {
                        if (aclrtMemcpy(dst + static_cast<size_t>(r) * dst_stride, ws,
                                        src + static_cast<size_t>(r) * ws, ws,
                                        ACL_MEMCPY_DEVICE_TO_HOST) != 0) {
                            return false;
                        }
                    }
                    return true;
                };
                copy_ok = copy_plane(f->data[0], f->linesize[0], dev, hs);
                if (copy_ok) {
                    const uint8_t* dev_uv = dev + static_cast<size_t>(ws) * hs;
                    copy_ok = copy_plane(f->data[1], f->linesize[1], dev_uv, hs / 2);
                }
                if (copy_ok) {
                    f->pts = static_cast<int64_t>(frame.v_frame.pts);
                    f->pkt_dts = f->pts;
                    f->pkt_pos = -1;
                    f->pkt_size = -1;
                    f->pkt_duration = 0;
                    hi_vdec_frame_type ft = supp.video_supplement_info.frame_type;
                    if (ft == HI_VDEC_FRAME_TYPE_I) {
                        f->key_frame = 1;
                        f->pict_type = AV_PICTURE_TYPE_I;
                    } else if (ft == HI_VDEC_FRAME_TYPE_P) {
                        f->key_frame = 0;
                        f->pict_type = AV_PICTURE_TYPE_P;
                    } else if (ft == HI_VDEC_FRAME_TYPE_B) {
                        f->key_frame = 0;
                        f->pict_type = AV_PICTURE_TYPE_B;
                    } else {
                        f->key_frame = 0;
                        f->pict_type = AV_PICTURE_TYPE_NONE;
                    }
                    FrameEntry entry;
                    entry.frame = f;
                    {
                        std::lock_guard<std::mutex> lk(queue_mtx_);
                        queue_.push_back(entry);
                    }
                    queue_cv_.notify_all();
                    ok = true;
                }
            }
        }
        if (!ok && f) av_frame_free(&f);

        hi_mpi_dvpp_free(frame.v_frame.virt_addr[0]);
        hi_mpi_vdec_release_frame(channel_, &frame);
    }
}

int VisionSdkVdec::receive_frame(AVFrame* out, int wait_ms) {
    if (!out) return 0;
    std::unique_lock<std::mutex> lk(queue_mtx_);
    if (queue_.empty() && wait_ms > 0) {
        queue_cv_.wait_for(lk, std::chrono::milliseconds(wait_ms),
                           [this] { return !queue_.empty(); });
    }
    if (queue_.empty()) return 0;
    FrameEntry entry = queue_.front();
    queue_.pop_front();
    lk.unlock();

    if (entry.eos) {
        if (entry.frame) av_frame_free(&entry.frame);
        return -1;
    }
    if (!entry.frame) return 0;
    av_frame_unref(out);
    av_frame_move_ref(out, entry.frame);
    av_frame_free(&entry.frame);
    return 1;
}

void VisionSdkVdec::clear_queue() {
    std::lock_guard<std::mutex> lk(queue_mtx_);
    for (auto& entry : queue_) {
        if (entry.frame) av_frame_free(&entry.frame);
    }
    queue_.clear();
}

void VisionSdkVdec::close() {
    opened_ = false;
    running_ = false;
    queue_cv_.notify_all();
    if (worker_.joinable()) worker_.join();

    if (acl_ready_ && context_) {
        aclrtSetCurrentContext(context_);
        if (recv_started_ && channel_ >= 0) {
            hi_mpi_vdec_stop_recv_stream(channel_);
            recv_started_ = false;
        }
        if (channel_ >= 0) {
            hi_mpi_vdec_destroy_chn(channel_);
            channel_ = -1;
        }
        if (sys_inited_) {
            hi_mpi_sys_exit();
            sys_inited_ = false;
        }
        aclrtDestroyContext(context_);
        context_ = nullptr;
    } else {
        channel_ = -1;
        recv_started_ = false;
        sys_inited_ = false;
    }
    acl_ready_ = false;

    clear_queue();
    if (bsf_) {
        av_bsf_free(&bsf_);
        bsf_ = nullptr;
    }
    extradata_.clear();
    first_packet_ = true;
    flushing_ = false;
    eos_pushed_ = false;
}
