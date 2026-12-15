// =============================================================
// multi_decode.cpp — N 路并发「全解码」吞吐探针（Sophon VPU 上限）
//
// 每路一个线程、共用一个 RTSP 源，只调用 VideoDecoder::read_frame()，不做像素转换
// （转换成本另计，见 probe_sophon_capacity.py 的 capacity/latency）。用于测：
//   - VPU 多会话全解码的最大聚合帧率（aggregate fps）；
//   - 从第几路开始每路帧率跌破源帧率（容量拐点）。
//
// 编译（先 bash build.sh lib 生成 build/libvideodec-c++.so）：
//   FF=/opt/sophon/sophon-ffmpeg-latest
//   g++ -O2 -std=c++14 -pthread test/cpp/multi_decode.cpp \
//       -Iinclude -Lbuild -lvideodec-c++ \
//       -I$FF/include -L$FF/lib -lavformat -lavcodec -lavutil -lswscale -ldl -lm \
//       -Wl,-rpath,$PWD/build -Wl,-rpath,$FF/lib -o /tmp/multi_decode
//
// 运行：
//   /tmp/multi_decode "rtsp://user:pass@host/path" 32 10
//       # 32 路，测量 10 秒
//   /tmp/multi_decode file.mkv 8 10 0,1,2 1
//       # 8 路按 0,1,2 轮流绑核，末尾 1=强制硬解
//
// 第 4 个参数 core_spec（可选）：
//   -1          不传 core_idx，走 libbmvideo 自动调度（默认）
//   0/1/2       全部路固定到该 VPU 核
//   0,1 / 0,1,2 多核轮询分配（第 i 路用 spec[i % n]）
// 第 5 个参数 force_hw（可选，默认 0）：1=DecoderChoice::Hw（硬解失败即 open 失败，
//   避免 Auto 静默回退软解污染 VPU 吞吐统计）。
// =============================================================
#include "decoder.h"

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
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
    bool hw = false;
    int errs = 0;
};

int main(int argc, char** argv) {
    if (argc < 3) {
        fprintf(stderr, "用法: %s <url> <N> [秒数=10] [core_spec=-1] [force_hw=0]\n", argv[0]);
        return 2;
    }
    const char* url = argv[1];
    const int N = atoi(argv[2]);
    const double secs = argc > 3 ? atof(argv[3]) : 10.0;
    const char* core_spec = argc > 4 ? argv[4] : "-1";
    const bool force_hw = argc > 5 && atoi(argv[5]) != 0;

    // 解析 core_spec（-1=自动；单核=全部绑定；逗号列表=轮询分配）
    std::vector<int> cores;
    bool pin_cores = false;
    if (strcmp(core_spec, "-1") != 0) {
        std::string s(core_spec);
        size_t pos = 0;
        while (pos <= s.size()) {
            size_t comma = s.find(',', pos);
            std::string tok = s.substr(pos, comma == std::string::npos ? std::string::npos : comma - pos);
            if (!tok.empty()) cores.push_back(atoi(tok.c_str()));
            if (comma == std::string::npos) break;
            pos = comma + 1;
        }
        pin_cores = !cores.empty();
    }

    std::vector<Inst*> ins;
    for (int i = 0; i < N; i++) {
        Inst* in = new Inst();
        in->dec.set_transport("tcp");
        in->dec.set_decode_mode(0);   // 全解码（I/P/B）
        in->dec.set_max_reconnect(3);
        in->dec.set_backoff_us(0);
        if (force_hw) in->dec.set_decoder_choice(DecoderChoice::Hw);
        if (pin_cores) in->dec.set_channel_id(cores[i % cores.size()]);
        std::string err;
        in->ok = in->dec.open(url, &err);
        if (!in->ok) fprintf(stderr, "open #%d (core=%d) failed: %s\n",
                             i, pin_cores ? cores[i % cores.size()] : -1, err.c_str());
        else in->hw = in->dec.used_hw();
        ins.push_back(in);
    }
    int ok = 0, hw_n = 0;
    for (auto* in : ins) {
        if (in->ok) ok++;
        if (in->ok && in->hw) hw_n++;
    }
    printf("opened=%d/%d hw=%d/%d decoder=%s cores=%s\n", ok, N, hw_n, N,
           (ok && ins[0]->ok) ? ins[0]->dec.decoder_name() : "none", core_spec);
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
    int errs = 0;
    for (auto* in : ins) { total += in->frames.load(); errs += in->errs; }
    printf("N=%d elapsed=%.2fs total_frames=%ld aggregate=%.1f fps per_channel=%.2f fps errs=%d\n",
           ok, el, total, total / el, total / el / ok, errs);
    for (auto* in : ins) { in->dec.close(); delete in; }
    return 0;
}