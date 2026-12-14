// =============================================================
// ref_videodec_probe.cpp — 压测 nfr-alg-rt 预编译库 libvideodec-c++.so（参照实现）
//
// 与 test/python/probe_sophon_capacity.py 同口径，用于把本仓库自有实现
// （libsophon_decoder.so）与业务侧预编译解码库做公平对比：
//   - N 路并发、每路一个线程调 GetOneFrameMatDataFromInstance 取帧；
//   - 统计每路交付 fps、进程 RSS/HWM、fd、线程数、CPU；
//   - 可选按间隔存图（文件名带保存墙钟毫秒），供 OSD 延迟 OCR。
//
// 依赖（可选工具，不参与 build.sh）：
//   - nfr-alg-rt 预编译库与头文件：
//       /data/dongfan/nfr-alg-rt/api/libs/sophon/cpp-libs/libvideodec-c++.so
//       /data/dongfan/nfr-alg-rt/api/include/cpp/videodec.h
//   - OpenCV 4.1 头文件/库（可用 soc-sdk 自带 opencv）：
//       /data/dongfan/nfr-alg-rt/3rdlibs/arm/soc-sdk/include/opencv4
//       运行时库 /opt/sophon/sophon-opencv-latest/lib
//
// 编译（路径按实际环境替换；Sophon 版 OpenCV 头会引用 bmcv/ffmpeg 头，需一并加入）：
//   NFR=/data/dongfan/nfr-alg-rt
//   LS=/opt/sophon/libsophon-current
//   FF=/opt/sophon/sophon-ffmpeg-latest
//   g++ -O2 -std=c++14 -pthread test/cpp/ref_videodec_probe.cpp \
//       -I$NFR/3rdlibs/arm/soc-sdk/include/opencv4 -I$LS/include -I$FF/include \
//       -L$NFR/api/libs/sophon/cpp-libs -Wl,-rpath,$NFR/api/libs/sophon/cpp-libs \
//       -l:libvideodec-c++.so \
//       -L/opt/sophon/sophon-opencv-latest/lib -lopencv_core -lopencv_imgcodecs \
//       -Wl,-rpath,/opt/sophon/sophon-opencv-latest/lib \
//       -o /tmp/ref_videodec_probe
//
// 可选环境变量：
//   REF_PROBE_FRAMEINFO=1  首次取帧后打印 Mat 形态（rows/cols/channels/bytes）
//   REF_PROBE_TOUCH=1      每帧抽样读像素，使 Mat 物理页真实驻留（RSS 可比）
//
// 运行：
//   /tmp/ref_videodec_probe "<rtsp>" <N> <secs> <target_fps> <only_key 0|1> \
//       [device_id] [save_dir] [save_interval_s]
// =============================================================
#include <atomic>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <map>
#include <mutex>
#include <thread>
#include <vector>

#include <dirent.h>
#include <unistd.h>

#include <opencv2/opencv.hpp>

// 预编译库的真实 ABI（与 api/include/cpp/videodec.h 声明不一致，以 .so 反汇编为准）：
//   int  InitRtspClientInstance(const char* url, void** ppHandle,
//                               int decoder_type, int timeout_reconnect,
//                               float target_fps, bool only_key_frame, int device_id);
//        —— 返回 0=成功；句柄通过第 2 个参数（void**）带回；
//   int  GetOneFrameMatDataFromInstance(void* handle, cv::Mat& frame);
//        —— 0=拿到新帧；非 0 为 ENUM_ERROR_CODE（如 0x117=无新帧）；
//   int  DestoryRtspClientInstance(void** ppHandle);
//        —— 接收句柄地址，销毁并 *ppHandle=NULL。
extern "C" {
int InitRtspClientInstance(const char* rtspurl, void** ppHandle,
                           const int decoder_type, const int timeout_reconnect,
                           const float target_fps, const bool only_key_frame,
                           const int device_id);
int GetOneFrameMatDataFromInstance(void* pRtspClientInstance, cv::Mat& frame);
int DestoryRtspClientInstance(void** ppRtspClientInstance);
}

namespace {

struct ProcStat {
    long rss_kb = 0, hwm_kb = 0, threads = 0, fds = 0;
    double cpu_s = 0;
};

ProcStat read_proc() {
    ProcStat s;
    FILE* f = fopen("/proc/self/status", "r");
    if (f) {
        char line[256];
        while (fgets(line, sizeof(line), f)) {
            if (!strncmp(line, "VmRSS:", 6)) s.rss_kb = atol(line + 6);
            else if (!strncmp(line, "VmHWM:", 6)) s.hwm_kb = atol(line + 6);
            else if (!strncmp(line, "Threads:", 8)) s.threads = atol(line + 8);
        }
        fclose(f);
    }
    DIR* d = opendir("/proc/self/fd");
    if (d) {
        struct dirent* e;
        while ((e = readdir(d))) if (e->d_name[0] != '.') s.fds++;
        closedir(d);
    }
    // /proc/self/stat：字段 14/15 是 utime/stime（ticks）
    FILE* st = fopen("/proc/self/stat", "r");
    if (st) {
        char buf[2048];
        if (fgets(buf, sizeof(buf), st)) {
            char* p = strrchr(buf, ')');
            if (p) {
                // 从状态字符后开始，读 13 个字段后紧接 utime/stime
                unsigned long v[13] = {0};
                int n = sscanf(p + 2,
                               "%*c %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu %lu",
                               &v[0], &v[1], &v[2], &v[3], &v[4], &v[5], &v[6],
                               &v[7], &v[8], &v[9], &v[10], &v[11], &v[12]);
                if (n >= 13)
                    s.cpu_s = (double)(v[10] + v[11]) / sysconf(_SC_CLK_TCK);
            }
        }
        fclose(st);
    }
    return s;
}

}  // namespace

int main(int argc, char** argv) {
    if (argc < 6) {
        fprintf(stderr,
                "用法: %s <url> <N> <secs> <target_fps> <only_key 0|1> "
                "[device_id] [save_dir] [save_interval_s]\n", argv[0]);
        return 2;
    }
    const char* url = argv[1];
    const int N = atoi(argv[2]);
    const double secs = atof(argv[3]);
    const float target_fps = (float)atof(argv[4]);
    const bool only_key = atoi(argv[5]) != 0;
    const int device_id = argc > 6 ? atoi(argv[6]) : 0;
    const char* save_dir = argc > 7 ? argv[7] : nullptr;
    const double save_interval = argc > 8 ? atof(argv[8]) : 0.0;

    const ProcStat base = read_proc();
    std::vector<void*> handles;
    int opened = 0;
    auto t_open0 = std::chrono::steady_clock::now();
    for (int i = 0; i < N; i++) {
        void* h = nullptr;
        const int err = InitRtspClientInstance(url, &h, 0, 10, target_fps,
                                               only_key, device_id);
        if (err != 0 || !h) {
            fprintf(stderr, "open #%d failed: ret=%d (0x%x) h=%p\n", i, err, err, h);
            if (h) DestoryRtspClientInstance(&h);
            continue;
        }
        handles.push_back(h);
        opened++;
    }
    const double open_cost = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t_open0).count();
    const ProcStat after_open = read_proc();
    printf("opened=%d/%d open_cost=%.2fs target_fps=%.1f only_key=%d RSS=%.0fMB\n",
           opened, N, open_cost, target_fps, only_key ? 1 : 0,
           after_open.rss_kb / 1024.0);
    if (!opened) return 1;

    // 可选：打印首帧形态（判断返回的是 BGR 还是 YUV/NV12）
    if (getenv("REF_PROBE_FRAMEINFO")) {
        cv::Mat probe;
        const int rc = GetOneFrameMatDataFromInstance(handles[0], probe);
        printf("first_frame rc=%d rows=%d cols=%d channels=%d depth=%d type=%d "
               "elemSize=%zu bytes=%zu\n",
               rc, probe.rows, probe.cols, probe.channels(), probe.depth(),
               probe.type(), probe.elemSize(),
               (size_t)probe.total() * probe.elemSize());
    }

    // 是否触碰帧像素（让 Mat 的物理页真实驻留，使 RSS 与真实消费者可比）。
    // ref 库的 cv::Mat 可能由 bmcv/设备内存支撑，不访问则不计入 RSS。
    const bool touch = getenv("REF_PROBE_TOUCH") != nullptr;

    std::vector<std::atomic<long>> counts(opened);
    std::vector<std::atomic<long>> errs(opened);
    std::vector<std::atomic<long>> saved(opened);
    for (int i = 0; i < opened; i++) { counts[i] = 0; errs[i] = 0; saved[i] = 0; }
    std::atomic<bool> stop{false};
    std::atomic<long> save_seq{0};
    std::vector<std::thread> ths;

    // 统计 GetOneFrame 非 0 返回码的分布（区分“无新帧”与真错误）
    std::mutex rc_mtx;
    std::map<int, long> rc_hist;

    const ProcStat cpu0 = read_proc();
    const auto t0 = std::chrono::steady_clock::now();

    for (int i = 0; i < opened; i++) {
        ths.emplace_back([&, i]() {
            cv::Mat frame;
            double last_save = -1e9;
            while (!stop.load(std::memory_order_relaxed)) {
                const int rc = GetOneFrameMatDataFromInstance(handles[i], frame);
                if (rc == 0) {
                    counts[i]++;
                    if (touch) {
                        // 抽样读像素，强制页注入；代价远低于 swscale
                        volatile unsigned long sum = 0;
                        const size_t bytes = frame.total() * frame.elemSize();
                        for (size_t off = 0; off < bytes; off += 4096)
                            sum += frame.data[off];
                        (void)sum;
                    }
                    if (save_dir && save_interval > 0) {
                        const auto now = std::chrono::system_clock::now();
                        const double now_s = std::chrono::duration<double>(
                            now.time_since_epoch()).count();
                        if (now_s - last_save >= save_interval) {
                            last_save = now_s;
                            const long ms = (long)(now_s * 1000.0);
                            const long seq = save_seq.fetch_add(1);
                            char path[512];
                            snprintf(path, sizeof(path), "%s/shot_%03ld_%ld.jpg",
                                     save_dir, seq, ms);
                            if (!frame.empty()) {
                                cv::imwrite(path, frame);
                                saved[i]++;
                            }
                        }
                    }
                } else {
                    errs[i]++;
                    {
                        std::lock_guard<std::mutex> lk(rc_mtx);
                        rc_hist[rc]++;
                    }
                    // 无新帧/等待重连：短暂让出 CPU，避免忙等影响测量口径
                    usleep(2000);
                }
            }
        });
    }

    while (std::chrono::duration<double>(
               std::chrono::steady_clock::now() - t0).count() < secs) {
        usleep(100000);
    }
    stop = true;
    for (auto& t : ths) t.join();

    const double el = std::chrono::duration<double>(
        std::chrono::steady_clock::now() - t0).count();
    const ProcStat after = read_proc();
    long total = 0, total_err = 0, total_saved = 0;
    double fmin = 1e9, fmax = 0;
    for (int i = 0; i < opened; i++) {
        const long c = counts[i].load();
        total += c;
        total_err += errs[i].load();
        total_saved += saved[i].load();
        const double f = c / el;
        if (f < fmin) fmin = f;
        if (f > fmax) fmax = f;
    }
    printf("N=%d elapsed=%.2fs total=%ld fps_mean=%.2f (%.2f..%.2f) errs=%ld saved=%ld\n",
           opened, el, total, total / el / opened, fmin, fmax, total_err, total_saved);
    printf("RSS=%.0fMB (per_ch=%.1fMB) HWM=%.0fMB fds=%ld threads=%ld cpu=%.0f%%\n",
           after.rss_kb / 1024.0,
           (after.rss_kb - base.rss_kb) / 1024.0 / opened,
           after.hwm_kb / 1024.0, after.fds, after.threads,
           100.0 * (after.cpu_s - cpu0.cpu_s) / el);
    if (!rc_hist.empty()) {
        printf("rc_hist:");
        for (auto& kv : rc_hist)
            printf(" 0x%x=%ld", kv.first, kv.second);
        printf("\n");
    }

    for (void* h : handles) DestoryRtspClientInstance(&h);
    return 0;
}