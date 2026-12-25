// =============================================================
// probe_vdec_channels.cpp — 轻量 VDEC 通道上限/泄漏探针
//
// 仅创建 VDEC 通道（不建立流/取帧），统计单 device 上可成功创建的通道数，
// 并区分“已被占用/泄漏”(HI_ERR_VDEC_EXIST) 与“驱动异常通道”
// (HI_ERR_VDEC_SYS_NOT_READY) 等失败原因，便于定位 dev 的残留通道。
// =============================================================
#include <acl/acl.h>
#include <acl/dvpp/hi_dvpp.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <vector>

namespace {
constexpr int kWidth = 1920;
constexpr int kHeight = 1080;
constexpr int kRefFrameNum = 8;
constexpr int kDisplayFrameNum = 2;
}  // namespace

int main(int argc, char* argv[]) {
    int device = 0;
    int channels = 256;
    int width = kWidth;
    int height = kHeight;
    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing arg for %s\n", name);
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--device") device = atoi(next("--device").c_str());
        else if (a == "--channels") channels = atoi(next("--channels").c_str());
        else if (a == "--width") width = atoi(next("--width").c_str());
        else if (a == "--height") height = atoi(next("--height").c_str());
        else {
            fprintf(stderr, "unknown arg: %s\n", a.c_str());
            return 2;
        }
    }

    if (aclInit(nullptr) != 0) {
        fprintf(stderr, "aclInit failed\n");
        return 1;
    }
    if (aclrtSetDevice(device) != 0) {
        fprintf(stderr, "aclrtSetDevice(%d) failed\n", device);
        return 1;
    }
    aclrtContext ctx = nullptr;
    if (aclrtCreateContext(&ctx, device) != 0 || !ctx) {
        fprintf(stderr, "aclrtCreateContext failed\n");
        return 1;
    }
    aclrtSetCurrentContext(ctx);

    hi_s32 sys_ret = hi_mpi_sys_init();
    if (sys_ret != 0) {
        printf("{\"device\":%d,\"error\":\"hi_mpi_sys_init failed, ret=%d\"}\n",
               device, sys_ret);
        return 1;
    }

    hi_vdec_chn_attr attr{};
    attr.type = HI_PT_H265;
    attr.mode = HI_VDEC_SEND_MODE_FRAME;
    attr.pic_width = static_cast<hi_u32>(width);
    attr.pic_height = static_cast<hi_u32>(height);
    attr.stream_buf_size = static_cast<hi_u32>(width) * height * 3 / 2;
    attr.frame_buf_cnt = kRefFrameNum + kDisplayFrameNum + 1;

    hi_pic_buf_attr buf_attr{};
    buf_attr.width = static_cast<hi_u32>(width);
    buf_attr.height = static_cast<hi_u32>(height);
    buf_attr.align = 0;
    buf_attr.bit_width = HI_DATA_BIT_WIDTH_8;
    buf_attr.pixel_format = HI_PIXEL_FORMAT_YUV_SEMIPLANAR_420;
    buf_attr.compress_mode = HI_COMPRESS_MODE_NONE;
    attr.frame_buf_size = hi_vdec_get_pic_buf_size(attr.type, &buf_attr);
    attr.video_attr.ref_frame_num = kRefFrameNum;
    attr.video_attr.temporal_mvp_en = HI_TRUE;
    attr.video_attr.tmv_buf_size = hi_vdec_get_tmv_buf_size(attr.type, width, height);

    std::vector<int> created;
    std::vector<int> existent;
    std::vector<int> not_ready;
    std::vector<int> other;
    for (int c = 0; c < channels; ++c) {
        hi_s32 r = hi_mpi_vdec_create_chn(c, &attr);
        if (r == 0) {
            created.push_back(c);
            continue;
        }
        const unsigned int e = static_cast<unsigned int>(r);
        if (e == HI_ERR_VDEC_EXIST) existent.push_back(c);
        else if (e == HI_ERR_VDEC_SYS_NOT_READY) not_ready.push_back(c);
        else other.push_back(c);
    }

    printf("{\"device\":%d,\"requested\":%d,\"created\":%d,"
           "\"existent\":%d,\"not_ready\":%d,\"other\":%d,"
           "\"leaked_hint\":[",
           device, channels, static_cast<int>(created.size()),
           static_cast<int>(existent.size()), static_cast<int>(not_ready.size()),
           static_cast<int>(other.size()));
    bool first = true;
    for (int c : existent) {
        printf("%s%d", first ? "" : ",", c);
        first = false;
    }
    for (int c : not_ready) {
        printf("%s%d", first ? "" : ",", c);
        first = false;
    }
    printf("],\"created_channels\":[");
    first = true;
    for (int c : created) {
        printf("%s%d", first ? "" : ",", c);
        first = false;
    }
    printf("],\"other_channels\":[");
    first = true;
    for (int c : other) {
        printf("%s%d", first ? "" : ",", c);
        first = false;
    }
    printf("]}\n");

    for (int c : created) hi_mpi_vdec_destroy_chn(c);
    hi_mpi_sys_exit();
    aclrtDestroyContext(ctx);
    return 0;
}
