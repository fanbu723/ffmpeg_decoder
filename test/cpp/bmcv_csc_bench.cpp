// =============================================================
// bmcv_csc_bench.cpp — NV12→BGR24 转换基准：swscale vs bmcv 硬件 CSC
//
// 用途：验证 bmcv VPP 相对 swscale 的收益，并拆解 bmcv 各阶段耗时
// （H2D / CSC / D2H），便于评估是否值得启用（见 README 第 9 节）。
//
// 编译（在项目根目录）：
//   FF=/opt/sophon/sophon-ffmpeg-latest
//   LS=/opt/sophon/libsophon-current
//   g++ -O2 -std=c++14 test/cpp/bmcv_csc_bench.cpp \
//       -I$FF/include -I$LS/include \
//       -L$FF/lib -L$LS/lib -lswscale -lavutil -lbmcv -lbmlib \
//       -Wl,-rpath,$FF/lib -Wl,-rpath,$LS/lib -o /tmp/bmcv_csc_bench
//
// 运行：
//   /tmp/bmcv_csc_bench [宽] [高] [帧数]     # 默认 1920 1080 100
// =============================================================
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <vector>

extern "C" {
#include <libavutil/imgutils.h>
#include <libswscale/swscale.h>
#include "bmcv_api_ext_c.h"
}

static double now_ms() {
    using namespace std::chrono;
    return duration<double, std::milli>(steady_clock::now().time_since_epoch()).count();
}

int main(int argc, char** argv) {
    const int W = argc > 1 ? atoi(argv[1]) : 1920;
    const int H = argc > 2 ? atoi(argv[2]) : 1080;
    const int N = argc > 3 ? atoi(argv[3]) : 100;

    // 造一份 NV12 源（转换/拷贝耗时与内容无关）
    std::vector<uint8_t> yv((size_t)W * H, 100), uv((size_t)W * H / 2, 128);

    // ---- 基线：swscale ----
    {
        uint8_t* sd[4] = {yv.data(), uv.data(), nullptr, nullptr};
        int sl[4] = {W, W, 0, 0};
        std::vector<uint8_t> dst((size_t)W * H * 3);
        uint8_t* dd[4] = {dst.data(), nullptr, nullptr, nullptr};
        int dl[4] = {W * 3, 0, 0, 0};
        SwsContext* sws = sws_getContext(W, H, AV_PIX_FMT_NV12, W, H,
                                         AV_PIX_FMT_BGR24, SWS_BILINEAR,
                                         nullptr, nullptr, nullptr);
        for (int i = 0; i < 5; i++) sws_scale(sws, sd, sl, 0, H, dd, dl);
        double t0 = now_ms();
        for (int i = 0; i < N; i++) sws_scale(sws, sd, sl, 0, H, dd, dl);
        double dt = (now_ms() - t0) / N;
        printf("swscale NV12->BGR24 %dx%d: %.2f ms/frame (%.1f fps)\n", W, H, dt, 1000.0 / dt);
        sws_freeContext(sws);
    }

    // ---- bmcv：H2D + VPP CSC + D2H ----
    bm_handle_t handle = nullptr;
    if (bm_dev_request(&handle, 0) != BM_SUCCESS) {
        printf("bm_dev_request failed\n");
        return 1;
    }
    bm_image in, out;
    if (bm_image_create(handle, H, W, FORMAT_NV12, DATA_TYPE_EXT_1N_BYTE, &in, nullptr) != BM_SUCCESS ||
        bm_image_create(handle, H, W, FORMAT_BGR_PACKED, DATA_TYPE_EXT_1N_BYTE, &out, nullptr) != BM_SUCCESS) {
        printf("bm_image_create failed\n");
        return 1;
    }
    int ostride[3] = {0, 0, 0};
    bm_image_get_stride(out, ostride);
    bm_image_alloc_dev_mem(in, BMCV_HEAP_ANY);
    bm_image_alloc_dev_mem(out, BMCV_HEAP_ANY);
    std::vector<uint8_t> obuf((size_t)ostride[0] * H);

    void* ibufs[2] = {yv.data(), uv.data()};
    void* obufs[1] = {obuf.data()};
    // 预热
    bm_image_copy_host_to_device(in, ibufs);
    bmcv_image_vpp_convert(handle, 1, in, &out, nullptr, BMCV_INTER_LINEAR);
    bm_image_copy_device_to_host(out, obufs);

    double t_h2d = 0, t_csc = 0, t_d2h = 0;
    for (int i = 0; i < N; i++) {
        double a = now_ms();
        bm_image_copy_host_to_device(in, ibufs);
        double b = now_ms();
        bmcv_image_vpp_convert(handle, 1, in, &out, nullptr, BMCV_INTER_LINEAR);
        double c = now_ms();
        bm_image_copy_device_to_host(out, obufs);
        double d = now_ms();
        t_h2d += b - a;
        t_csc += c - b;
        t_d2h += d - c;
    }
    printf("bmcv    H2D %.2f ms | VPP %.2f ms | D2H %.2f ms | total %.2f ms (%.1f fps)\n",
           t_h2d / N, t_csc / N, t_d2h / N, (t_h2d + t_csc + t_d2h) / N,
           1000.0 * N / (t_h2d + t_csc + t_d2h));

    bm_image_destroy(in);
    bm_image_destroy(out);
    bm_dev_free(handle);
    return 0;
}
