// =============================================================
// multi_decode.cpp — N 路并发「全解码」吞吐探针（Sophon VPU 上限）
//
// 每路一个线程、共用一个 RTSP 源，只调用 VideoDecoder::read_frame()，不做像素转换
// （转换成本另计，见 probe_sophon_capacity.py 的 capacity/latency）。用于测：
//   - VPU 多会话全解码的最大聚合帧率（aggregate fps）；
//   - 从第几路开始每路帧率跌破源帧率（容量拐点）。
//
// 编译（先 bash build.sh lib 生成 build/libsophon_decoder.so）：
//   FF=/opt/sophon/sophon-ffmpeg-latest
//   g++ -O2 -std=c++14 -pthread test/cpp/multi_decode.cpp \
//       -Iinclude -Lbuild -lsophon_decoder \
//       -I$FF/include -L$FF/lib -lavformat -lavcodec -lavutil -lswscale -ldl -lm \
//       -Wl,-rpath,$PWD/build -Wl,-rpath,$FF/lib -o /tmp/multi_decode
//
// 运行：
//   /tmp/multi_decode "rtsp://user:pass@host/path" 32 10
//       # 32 路，测量 10 秒
// =============================================================
#include "decoder.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

#include <libavutil/time.h>

struct Inst {
    VideoDecoder dec;
    std::atomic<long> frames{0};
    std::atomic<bool> stop{false};
    std::thread th;
    bool ok = false;
    int errs = 0;
};

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: %s <url> <N> [秒数=10]\n", argv[0]);
        return 2;
    }
    const char* url = argv[1];
    const int N = atoi(argv[2]);
    const double secs = argc > 3 ? atof(argv[3]) : 10.0;

    std::vector<Inst*> ins;
    for (int i = 0; i < N; i++) {
        Inst* in = new Inst();
        in->dec.set_transport("tcp");
        in->dec.set_decode_mode(0);   // 全解码（I/P/B）
        in->dec.set_max_reconnect(3);
        in->dec.set_backoff_us(0);
        std::string err;
        in->ok = in->dec.open(url, &err);
        if (!in->ok) fprintf(stderr, "open #%d failed: %s\n", i, err.c_str());
        ins.push_back(in);
    }
    int ok = 0;
    for (auto* in : ins) if (in->ok) ok++;
    printf("opened=%d/%d decoder=%s\n", ok, N,
           ok ? ins[0]->dec.decoder_name() : "none");
    if (!ok) return 1;

    const int64_t t0 = av_gettime_relative();
    for (auto* in : ins) {
        if (!in->ok) continue;
        in->th = std::thread([in]() {
            for (;;) {
                if (in->stop.load()) break;
                const int r = in->dec.read_frame();
                if (r == 1) {
                    in->frames++;
                    av_frame_unref(in->dec.frame());
                } else if (r == 0) {
                    if (!in->dec.reconnect()) in->errs++;
                } else {
                    in->errs++;
                }
            }
        });
    }
    while (av_gettime_relative() - t0 < (int64_t)(secs * 1e6)) av_usleep(100000);
    for (auto* in : ins) in->stop = true;
    for (auto* in : ins) if (in->th.joinable()) in->th.join();

    const double el = (av_gettime_relative() - t0) / 1e6;
    long total = 0;
    for (auto* in : ins) total += in->frames.load();
    printf("N=%d elapsed=%.2fs total_frames=%ld aggregate=%.1f fps per_channel=%.2f fps\n",
           ok, el, total, total / el, total / el / ok);
    for (auto* in : ins) { in->dec.close(); delete in; }
    return 0;
}