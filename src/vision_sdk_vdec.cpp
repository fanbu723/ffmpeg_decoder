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
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <vector>
#include <unistd.h>

#include <libavutil/buffer.h>
#include <libavutil/mem.h>

namespace {

constexpr int kRefFrameNum = 8;
constexpr int kDisplayFrameNum = 2;
constexpr int kVdecTimeoutMs = 1000;
constexpr int kVdecGetTimeoutMs = 100;
constexpr int kVdecSleepUs = 1000;
constexpr int kFlushIdleMs = 200;   // EOS 后无新帧持续这么久才判定排空结束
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

bool env_disabled(const char* name) {
    const char* v = getenv(name);
    return v && (strcmp(v, "0") == 0 || strcmp(v, "false") == 0 ||
                 strcmp(v, "off") == 0);
}

double mono_ms() {
    using namespace std::chrono;
    return duration_cast<duration<double, std::milli>>(
               steady_clock::now().time_since_epoch())
        .count();
}

// ---- pinned host buffer 池 ----
// 每帧 aclrtMallocHost/aclrtFreeHost 约 3.8us；池化后稳态零分配。
// 上限按字节限制（默认 64MB，PY_VIDEODEC_PINNED_POOL_MB 可调，0=不复用），
// 避免多路常驻时 pinned 内存无限增长。
struct PinnedPoolEntry {
    void* ptr = nullptr;
    size_t bytes = 0;
    int device = 0;
};

std::mutex g_pinned_mtx;
std::vector<PinnedPoolEntry> g_pinned_pool;
size_t g_pinned_pool_bytes = 0;

size_t pinned_pool_limit() {
    const char* s = getenv("PY_VIDEODEC_PINNED_POOL_MB");
    long mb = s ? atol(s) : 64;
    if (mb < 0) mb = 0;
    return static_cast<size_t>(mb) * 1024 * 1024;
}

void* acquire_pinned(int device, size_t bytes) {
    {
        std::lock_guard<std::mutex> lk(g_pinned_mtx);
        for (auto it = g_pinned_pool.begin(); it != g_pinned_pool.end(); ++it) {
            if (it->device == device && it->bytes >= bytes) {
                void* p = it->ptr;
                g_pinned_pool_bytes -= it->bytes;
                g_pinned_pool.erase(it);
                return p;
            }
        }
    }
    void* host = nullptr;
    if (aclrtMallocHost(&host, bytes) == 0 && host) return host;
    return nullptr;
}

void release_pinned(int device, void* ptr, size_t bytes) {
    if (!ptr) return;
    const size_t limit = pinned_pool_limit();
    if (limit > 0) {
        std::lock_guard<std::mutex> lk(g_pinned_mtx);
        if (g_pinned_pool_bytes + bytes <= limit && g_pinned_pool.size() < 512) {
            g_pinned_pool.push_back({ptr, bytes, device});
            g_pinned_pool_bytes += bytes;
            return;
        }
    }
    // 超出池上限或关闭池：直接释放。实测 context 销毁后 aclrtFreeHost 仍返回 0，
    // 但正常路径会在 context 有效时释放。
    aclrtFreeHost(ptr);
}

struct PinnedHostRef {
    void* host = nullptr;
    size_t bytes = 0;
    int device = 0;
};

// AVFrame 的 pinned host buffer 释放回调：av_frame_unref/free 时归还缓冲池。
void free_pinned_host_buffer(void* opaque, uint8_t* data) {
    (void)data;
    PinnedHostRef* ref = static_cast<PinnedHostRef*>(opaque);
    if (!ref) return;
    release_pinned(ref->device, ref->host, ref->bytes);
    delete ref;
}

}  // namespace

VisionSdkVdec::VisionSdkVdec() = default;

VisionSdkVdec::~VisionSdkVdec() { close(); }

void VisionSdkVdec::set_device_frame_callback(DeviceFrameCallback cb) {
    device_frame_cb_ = std::move(cb);
}

bool VisionSdkVdec::set_current_context() {
    if (!context_) return false;
    return aclrtSetCurrentContext(context_) == 0;
}

bool VisionSdkVdec::open(const AVCodecParameters* par, int width, int height,
                         int device_id, int channel_id, int decode_mode,
                         int out_width, int out_height,
                         bool device_jpeg, int jpeg_quality,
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
    out_width_ = out_width;
    out_height_ = out_height;
    if (out_width_ > 0 || out_height_ > 0) {
        if (out_width_ <= 0 || out_height_ <= 0) {
            if (err) *err = "invalid VDEC resize: width/height must both be > 0";
            return false;
        }
        if (out_width_ % kWidthAlign != 0 || out_height_ % kHeightAlign != 0) {
            if (err) *err = "invalid VDEC resize: width must be aligned to 16 and height to 2";
            return false;
        }
        if (out_width_ < 128 || out_height_ < 128 ||
            out_width_ > 4096 || out_height_ > 4096) {
            if (err) *err = "invalid VDEC resize: resolution must be in [128x128, 4096x4096]";
            return false;
        }
    }
    const int eff_w = out_width_ > 0 ? out_width_ : width;
    const int eff_h = out_height_ > 0 ? out_height_ : height;
    width_stride_ = align_up(eff_w, kWidthAlign);
    height_stride_ = align_up(eff_h, kHeightAlign);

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

    // 将 MP4 的 avcC/hvcC 包转成 Annex-B 送 VisionSDK VDEC。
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
    device_jpeg_ = device_jpeg;
    jpeg_quality_ = jpeg_quality;
    venc_chn_ = -1;
    venc_started_ = false;

    if (!open_channel(par, width_, height_, channel_id, decode_mode, &local_err)) {
        if (err) *err = local_err;
        close();
        return false;
    }
    if (device_jpeg_) {
        std::string jerr;
        if (!open_jpeg_encoder(&jerr)) {
            fprintf(stderr, "[visionsdk] JPEGE 初始化失败(%s)，回退 host NV12 输出\n",
                    jerr.c_str());
            device_jpeg_ = false;
        }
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
    // 与 VisionSDK DvppWrapperWithHiMpi 保持一致：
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
        const unsigned int err = static_cast<unsigned int>(last_ret);
        // 占用/泄漏/故障通道：继续向后寻找空闲通道。
        // 实测 310P dev1 部分低位通道会返回 SYS_NOT_READY（0xA0058010），
        // 不能当作致命错误提前退出，否则这些起始 channel_id 永远开不起来。
        if (err == HI_ERR_VDEC_EXIST || err == HI_ERR_VDEC_INVALID_CHN_ID ||
            err == HI_ERR_VDEC_SYS_NOT_READY || err == HI_ERR_VDEC_BUSY) {
            continue;
        }
        break;
    }
    if (err) {
        *err = "hi_mpi_vdec_create_chn failed, ret=" + std::to_string(last_ret);
    }
    return -1;
}

bool VisionSdkVdec::open_jpeg_encoder(std::string* err) {
    const int eff_w = out_width_ > 0 ? out_width_ : width_;
    const int eff_h = out_height_ > 0 ? out_height_ : height_;
    hi_venc_chn_attr attr{};
    attr.venc_attr.type = HI_PT_JPEG;
    attr.venc_attr.max_pic_width = static_cast<hi_u32>(std::max(eff_w, width_));
    attr.venc_attr.max_pic_height = static_cast<hi_u32>(std::max(eff_h, height_));
    attr.venc_attr.pic_width = static_cast<hi_u32>(eff_w);
    attr.venc_attr.pic_height = static_cast<hi_u32>(eff_h);
    // JPEGE 的 buf_size 需按 16 对齐尺寸估算（例如 1080 需按 1088 行），
    // 直接给 1920x1080*1.5 会返回 HI_ERR_VENC_ILLEGAL_PARAM。
    const int venc_w = align_up(std::max(eff_w, width_), kWidthAlign);
    const int venc_h = align_up(std::max(eff_h, height_), 16);
    attr.venc_attr.buf_size =
        static_cast<hi_u32>(venc_w) * venc_h * kYuvSizeNum / kYuvSizeDen;
    attr.venc_attr.profile = 0;
    attr.venc_attr.is_by_frame = HI_TRUE;
    attr.venc_attr.jpeg_attr.dcf_en = HI_FALSE;
    attr.venc_attr.jpeg_attr.recv_mode = HI_VENC_PIC_RECV_SINGLE;
    attr.rc_attr.rc_mode = HI_VENC_RC_MODE_MJPEG_FIXQP;
    attr.rc_attr.mjpeg_fixqp.src_frame_rate = 25;
    attr.rc_attr.mjpeg_fixqp.dst_frame_rate = 25;
    int q = jpeg_quality_;
    if (q < 1) q = 1;
    if (q > 99) q = 99;
    attr.rc_attr.mjpeg_fixqp.qfactor = static_cast<hi_u32>(q);
    attr.gop_attr.gop_mode = HI_VENC_GOP_MODE_NORMAL_P;

    hi_s32 last_ret = 0;
    for (int c = 0; c < 128; ++c) {
        last_ret = hi_mpi_venc_create_chn(c, &attr);
        if (last_ret == 0) {
            venc_chn_ = c;
            break;
        }
        const unsigned int e = static_cast<unsigned int>(last_ret);
        if (e != HI_ERR_VENC_EXIST && e != HI_ERR_VENC_SYS_NOT_READY &&
            e != HI_ERR_VENC_BUSY) {
            break;
        }
    }
    if (venc_chn_ < 0) {
        if (err) *err = "hi_mpi_venc_create_chn(JPEG) failed, ret=" + std::to_string(last_ret);
        return false;
    }
    // set_jpeg_param 需先用 get_jpeg_param 填充内部默认参数，再改 qfactor；
    // 直接构造空结构体会返回 HI_ERR_VENC_ILLEGAL_PARAM。
    hi_venc_jpeg_param jp{};
    if (hi_mpi_venc_get_jpeg_param(venc_chn_, &jp) == 0) {
        jp.qfactor = static_cast<hi_u32>(q);
        hi_mpi_venc_set_jpeg_param(venc_chn_, &jp);
    }
    hi_venc_start_param sp{};
    sp.recv_pic_num = -1;
    hi_s32 r = hi_mpi_venc_start_chn(venc_chn_, &sp);
    if (r != 0) {
        if (err) *err = "hi_mpi_venc_start_chn failed, ret=" + std::to_string(r);
        hi_mpi_venc_destroy_chn(venc_chn_);
        venc_chn_ = -1;
        return false;
    }
    venc_started_ = true;
    return true;
}

void VisionSdkVdec::close_jpeg_encoder() {
    if (venc_chn_ >= 0) {
        if (venc_started_) {
            hi_mpi_venc_stop_chn(venc_chn_);
            venc_started_ = false;
        }
        hi_mpi_venc_destroy_chn(venc_chn_);
        venc_chn_ = -1;
    }
}

AVFrame* VisionSdkVdec::encode_jpeg_frame(const hi_video_frame_info& src,
                                          uint32_t ws, uint32_t hs,
                                          uint32_t out_w, uint32_t out_h) {
    if (venc_chn_ < 0 || !src.v_frame.virt_addr[0]) return nullptr;
    hi_video_frame_info fi{};
    fi.mod_id = HI_ID_VENC;
    fi.v_frame.width = out_w;
    fi.v_frame.height = out_h;
    fi.v_frame.field = HI_VIDEO_FIELD_FRAME;
    fi.v_frame.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    fi.v_frame.video_format = HI_VIDEO_FORMAT_LINEAR;
    fi.v_frame.compress_mode = HI_COMPRESS_MODE_NONE;
    fi.v_frame.dynamic_range = HI_DYNAMIC_RANGE_SDR8;
    fi.v_frame.color_gamut = HI_COLOR_GAMUT_BT709;
    fi.v_frame.width_stride[0] = ws;
    fi.v_frame.width_stride[1] = ws;
    fi.v_frame.height_stride[0] = hs;
    fi.v_frame.height_stride[1] = hs;
    fi.v_frame.virt_addr[0] = src.v_frame.virt_addr[0];
    fi.v_frame.virt_addr[1] = static_cast<hi_u8*>(src.v_frame.virt_addr[0]) +
                               static_cast<size_t>(ws) * hs;
    fi.v_frame.frame_flag = 0;
    fi.v_frame.pts = src.v_frame.pts;

    hi_s32 r = hi_mpi_venc_send_frame(venc_chn_, &fi, kVdecTimeoutMs);
    if (r != 0) return nullptr;

    hi_venc_chn_status st{};
    bool ready = false;
    for (int i = 0; i < kVdecTimeoutMs; ++i) {
        r = hi_mpi_venc_query_status(venc_chn_, &st);
        if (r == 0 && st.cur_packs > 0) {
            ready = true;
            break;
        }
        usleep(kVdecSleepUs);
    }
    if (!ready) return nullptr;

    hi_venc_pack packs[8]{};
    hi_venc_stream vs{};
    vs.pack = packs;
    vs.pack_cnt = 8;
    r = hi_mpi_venc_get_stream(venc_chn_, &vs, kVdecTimeoutMs);
    if (r != 0) return nullptr;

    size_t total = 0;
    for (hi_u32 i = 0; i < vs.pack_cnt; ++i) {
        if (vs.pack[i].addr && vs.pack[i].len > vs.pack[i].offset) {
            total += vs.pack[i].len - vs.pack[i].offset;
        }
    }
    AVFrame* f = nullptr;
    uint8_t* host = nullptr;
    if (total > 0) host = static_cast<uint8_t*>(av_malloc(total));
    if (host) {
        size_t off = 0;
        bool copied = true;
        for (hi_u32 i = 0; i < vs.pack_cnt && copied; ++i) {
            const size_t n = vs.pack[i].len > vs.pack[i].offset
                                 ? vs.pack[i].len - vs.pack[i].offset : 0;
            if (n == 0) continue;
            if (aclrtMemcpy(host + off, total - off,
                            vs.pack[i].addr + vs.pack[i].offset, n,
                            ACL_MEMCPY_DEVICE_TO_HOST) != 0) {
                copied = false;
                break;
            }
            off += n;
        }
        if (copied && off == total) {
            f = av_frame_alloc();
            if (f) {
                AVBufferRef* buf = av_buffer_create(
                    host, total, av_buffer_default_free, nullptr, 0);
                if (buf) {
                    f->buf[0] = buf;
                    f->data[0] = host;
                    f->linesize[0] = static_cast<int>(total);
                    f->extended_data = f->data;
                    f->pkt_size = static_cast<int>(total);
                } else {
                    av_frame_free(&f);
                }
            }
        }
        if (!f) av_free(host);
    }
    hi_mpi_venc_release_stream(venc_chn_, &vs);
    return f;
}

int VisionSdkVdec::send_packet(const AVPacket* pkt, bool display, std::string* err) {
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

            // VDEC 硬件 resize：0 表示不缩放；非 0 时输出 out_width_ x out_height_。
            pic.width = out_width_ > 0 ? static_cast<hi_u32>(out_width_) : 0;
            pic.height = out_height_ > 0 ? static_cast<hi_u32>(out_height_) : 0;
            pic.width_stride = static_cast<hi_u32>(width_stride_);
            pic.height_stride = static_cast<hi_u32>(height_stride_);
            pic.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
            if (display) {
                uint32_t pic_size =
                    static_cast<uint32_t>(width_stride_ * height_stride_) *
                    kYuvSizeNum / kYuvSizeDen;
                r = hi_mpi_dvpp_malloc(static_cast<hi_u32>(device_id_), &pic_buf,
                                       static_cast<hi_u64>(pic_size));
                if (r != 0) {
                    hi_mpi_dvpp_free(stream_buf);
                    if (err) *err = "hi_mpi_dvpp_malloc picture failed";
                    return -1;
                }
                pic.buffer_size = pic_size;
                pic.vir_addr = reinterpret_cast<hi_u64>(pic_buf);
            } else {
                // 非显示帧/参数集包：不分配输出图缓冲（避免 VDEC 不返回该帧时泄漏）；
                // 参考帧链仍由 VDEC 内部缓冲区维护。
                pic.buffer_size = 0;
                pic.vir_addr = 0;
            }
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
        uint64_t retries = 0;
        uint64_t retry_us = 0;
        do {
            const double rt0 = mono_ms();
            r = hi_mpi_vdec_send_stream(channel_, &stream, &pic, timeout);
            if (static_cast<unsigned int>(r) == HI_ERR_VDEC_BUF_FULL) {
                ++retries;
                usleep(kVdecSleepUs);
                retry_us += static_cast<uint64_t>((mono_ms() - rt0) * 1000.0);
            }
        } while (static_cast<unsigned int>(r) == HI_ERR_VDEC_BUF_FULL);
        if (retries > 0) {
            send_buf_full_retry_.fetch_add(retries, std::memory_order_relaxed);
            send_buf_full_wait_us_.fetch_add(retry_us, std::memory_order_relaxed);
        }
        if (r != 0) {
            send_error_.fetch_add(1, std::memory_order_relaxed);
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

    int r = send_one(filtered.data, filtered.size, filtered.pts, display, false);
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
    double flush_idle_start = -1.0;
    while (running_) {
        const double iter_t0 = mono_ms();
        hi_video_frame_info frame{};
        hi_vdec_stream stream{};
        hi_vdec_supplement_info supp{};
        const double get_t0 = mono_ms();
        hi_s32 ret = hi_mpi_vdec_get_frame(channel_, &frame, &supp, &stream, kVdecGetTimeoutMs);
        const double get_t1 = mono_ms();
        if (ret != 0) {
            if (flushing_ && static_cast<unsigned int>(ret) == HI_ERR_VDEC_BUF_EMPTY) {
                // EOS 后 VDEC 可能先短暂返回 BUF_EMPTY 再吐出尾部缓冲帧；
                // 等待一段空闲时间（期间无新帧）后再判定排空结束，避免丢尾帧。
                const double now = mono_ms();
                if (flush_idle_start < 0.0) flush_idle_start = now;
                if (now - flush_idle_start >= kFlushIdleMs) {
                    push_eos();
                    break;
                }
                usleep(kVdecSleepUs);
                continue;
            }
            if (flushing_) get_error_.fetch_add(1, std::memory_order_relaxed);
            else get_empty_.fetch_add(1, std::memory_order_relaxed);
            continue;
        }
        flush_idle_start = -1.0;
        if (stream.addr) hi_mpi_dvpp_free(stream.addr);
        const uint32_t dec_result = frame.v_frame.frame_flag;
        const bool need_display = (stream.need_display != HI_FALSE);
        if (dec_result != 0 || frame.v_frame.virt_addr[0] == nullptr || !need_display) {
            if (dec_result != 0 || frame.v_frame.virt_addr[0] == nullptr)
                get_error_.fetch_add(1, std::memory_order_relaxed);
            else
                display_skip_.fetch_add(1, std::memory_order_relaxed);
            // 错误帧或 need_display=false 跳过的帧也必须归还输出图缓冲，
            // 否则每次跳帧泄漏一个 pic_buf（多路/长跑会耗尽设备内存）。
            if (frame.v_frame.virt_addr[0]) {
                hi_mpi_dvpp_free(frame.v_frame.virt_addr[0]);
            }
            hi_mpi_vdec_release_frame(channel_, &frame);
            continue;
        }

        uint32_t ws = frame.v_frame.width_stride[0];
        uint32_t hs = frame.v_frame.height_stride[0];
        if (ws == 0) ws = frame.v_frame.width;
        if (hs == 0) hs = frame.v_frame.height;
        if (ws == 0) ws = static_cast<uint32_t>(width_stride_);
        if (hs == 0) hs = static_cast<uint32_t>(height_stride_);
        // 显示宽高：有 resize 时取目标尺寸；否则沿用原有按 stride 的行为。
        const uint32_t out_w = out_width_ > 0 ? static_cast<uint32_t>(out_width_) : ws;
        const uint32_t out_h = out_height_ > 0 ? static_cast<uint32_t>(out_height_) : hs;

        VdecFrameTiming vft;
        vft.get_wait_ms = get_t1 - get_t0;

        AVFrame* f = av_frame_alloc();
        bool ok = false;
        if (f && ws > 0 && hs > 0) {
          if (device_frame_cb_) {
            // 设备侧帧回调：直接以设备 NV12 地址回调下游，不做整帧 D2H。
            hi_vdec_frame_type ftype = supp.video_supplement_info.frame_type;
            DeviceFrameView v;
            v.device_id = device_id_;
            v.channel_id = channel_;
            v.width = static_cast<int>(out_w);
            v.height = static_cast<int>(out_h);
            v.width_stride = static_cast<int>(ws);
            v.height_stride = static_cast<int>(hs);
            v.pts = static_cast<int64_t>(frame.v_frame.pts);
            if (ftype == HI_VDEC_FRAME_TYPE_I) {
                v.pict_type = AV_PICTURE_TYPE_I;
                v.key = true;
            } else if (ftype == HI_VDEC_FRAME_TYPE_P) {
                v.pict_type = AV_PICTURE_TYPE_P;
            } else if (ftype == HI_VDEC_FRAME_TYPE_B) {
                v.pict_type = AV_PICTURE_TYPE_B;
            } else {
                v.pict_type = AV_PICTURE_TYPE_NONE;
            }
            uint8_t* dev = static_cast<uint8_t*>(frame.v_frame.virt_addr[0]);
            const size_t yb = static_cast<size_t>(ws) * hs;
            v.y_plane = dev;
            v.uv_plane = dev + yb;
            v.y_bytes = yb;
            v.uv_bytes = yb / 2;
            try {
                device_frame_cb_(v);
                vft.d2h_bytes = 0;   // 回调模式不产生整帧 D2H
                f->format = AV_PIX_FMT_NONE;
                f->width = static_cast<int>(out_w);
                f->height = static_cast<int>(out_h);
                f->pkt_size = 0;
                ok = true;
            } catch (...) {
                get_error_.fetch_add(1, std::memory_order_relaxed);
            }
          } else if (device_jpeg_enabled() && frame.v_frame.virt_addr[0]) {
            const double jt0 = mono_ms();
            AVFrame* jf = encode_jpeg_frame(frame, ws, hs, out_w, out_h);
            vft.device_jpeg_ms = mono_ms() - jt0;
            if (jf) {
                vft.d2h_bytes = static_cast<int64_t>(jf->pkt_size);
                f->format = AV_PIX_FMT_NONE;
                f->width = static_cast<int>(out_w);
                f->height = static_cast<int>(out_h);
                f->data[0] = jf->data[0];
                f->linesize[0] = jf->linesize[0];
                f->pkt_size = jf->pkt_size;
                f->buf[0] = jf->buf[0];
                jf->buf[0] = nullptr;
                f->extended_data = f->data;
                av_frame_free(&jf);
                ok = true;
            }
          } else if (frame.v_frame.pixel_format == HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420) {
            const size_t bytes = static_cast<size_t>(ws) * hs * kYuvSizeNum / kYuvSizeDen;
            const uint8_t* dev = static_cast<const uint8_t*>(frame.v_frame.virt_addr[0]);
            bool ready = false;

            // 优路径：pinned host buffer（池化）+ 单次连续 NV12 D2H。
            // PY_VIDEODEC_D2H_PINNED=0 可回退 pageable 路径做对比/排障。
            if (!env_disabled("PY_VIDEODEC_D2H_PINNED")) {
                void* host = acquire_pinned(device_id_, bytes);
                if (host) {
                    const double ct0 = mono_ms();
                    const int cpr = aclrtMemcpy(host, bytes, dev, bytes,
                                                ACL_MEMCPY_DEVICE_TO_HOST);
                    vft.d2h_ms = mono_ms() - ct0;
                    if (cpr == 0) {
                        vft.d2h_bytes = static_cast<int64_t>(bytes);
                        PinnedHostRef* ref = new PinnedHostRef{host, bytes, device_id_};
                        AVBufferRef* buf = av_buffer_create(
                            static_cast<uint8_t*>(host), bytes,
                            free_pinned_host_buffer, ref, 0);
                        if (buf) {
                            f->buf[0] = buf;
                            f->data[0] = static_cast<uint8_t*>(host);
                            f->data[1] = f->data[0] + static_cast<size_t>(ws) * hs;
                            f->linesize[0] = static_cast<int>(ws);
                            f->linesize[1] = static_cast<int>(ws);
                            f->extended_data = f->data;
                            ready = true;
                        } else {
                            delete ref;
                            release_pinned(device_id_, host, bytes);
                        }
                    } else {
                        release_pinned(device_id_, host, bytes);
                    }
                }
            }

            // 回退路径：pinned 分配/拷贝失败时保持原 pageable AVFrame 行为。
            if (!ready) {
                f->format = AV_PIX_FMT_NV12;
                f->width = static_cast<int>(ws);
                f->height = static_cast<int>(hs);
                if (av_frame_get_buffer(f, 0) == 0 && f->data[0] && f->data[1] &&
                    f->linesize[0] >= static_cast<int>(ws) &&
                    f->linesize[1] >= static_cast<int>(ws)) {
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
                    const double ct0 = mono_ms();
                    ready = copy_plane(f->data[0], f->linesize[0], dev, hs);
                    if (ready) {
                        const uint8_t* dev_uv = dev + static_cast<size_t>(ws) * hs;
                        ready = copy_plane(f->data[1], f->linesize[1], dev_uv, hs / 2);
                    }
                    vft.d2h_ms = mono_ms() - ct0;
                    if (ready) vft.d2h_bytes = static_cast<int64_t>(bytes);
                }
            }

            if (ready) {
                f->format = AV_PIX_FMT_NV12;
                f->width = static_cast<int>(out_w);
                f->height = static_cast<int>(out_h);
                f->pkt_size = -1;
                ok = true;
            }
          }
          if (ok) {
                f->pts = static_cast<int64_t>(frame.v_frame.pts);
                f->pkt_dts = f->pts;
                f->pkt_pos = -1;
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
                vft.worker_iter_ms = mono_ms() - iter_t0;
                vft.ready_mono_ms = mono_ms();
                FrameEntry entry;
                entry.frame = f;
                {
                    std::lock_guard<std::mutex> lk(queue_mtx_);
                    entry.timing = vft;
                    entry.timing.queue_len = static_cast<int>(queue_.size()) + 1;
                    queue_.push_back(entry);
                }
                queue_cv_.notify_all();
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
    const double recv_mono = mono_ms();

    if (entry.eos) {
        if (entry.frame) av_frame_free(&entry.frame);
        return -1;
    }
    if (!entry.frame) return 0;
    VdecFrameTiming t = entry.timing;
    if (t.ready_mono_ms >= 0.0 && recv_mono >= t.ready_mono_ms)
        t.queue_wait_ms = recv_mono - t.ready_mono_ms;
    t.send_buf_full_retry = send_buf_full_retry_.load(std::memory_order_relaxed);
    t.send_buf_full_wait_us = send_buf_full_wait_us_.load(std::memory_order_relaxed);
    t.send_error = send_error_.load(std::memory_order_relaxed);
    t.get_error = get_error_.load(std::memory_order_relaxed);
    t.get_empty = get_empty_.load(std::memory_order_relaxed);
    t.display_skip = display_skip_.load(std::memory_order_relaxed);
    last_timing_ = t;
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

    // 先在 ACL context 有效时释放队列中尚未取走的 pinned AVFrame，
    // 再销毁 VDEC/VENC 通道/context，避免释放回调依赖已销毁 context。
    clear_queue();

    if (acl_ready_ && context_) {
        aclrtSetCurrentContext(context_);
        close_jpeg_encoder();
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
    venc_chn_ = -1;
    venc_started_ = false;
    device_jpeg_ = false;

    if (bsf_) {
        av_bsf_free(&bsf_);
        bsf_ = nullptr;
    }
    extradata_.clear();
    first_packet_ = true;
    flushing_ = false;
    eos_pushed_ = false;
}
