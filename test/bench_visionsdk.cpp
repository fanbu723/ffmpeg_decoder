// =============================================================
// bench_visionsdk.cpp — VisionSDK 解码吞吐单 worker 基准驱动
//
// 由 test/bench_vision_sdk_throughput.py 编译并启动多个进程：
//   每个进程负责一个 device/channel，打开本地样本后等待同步门（ready/go），
//   在固定时间窗口（或固定次数循环）内连续 read_frame，统计返回帧数与 D2H 字节。
//
// 仅链接共享解码核心 libvideodec-c++.so，不改变任何公共头。
// =============================================================
#include "decoder.h"

#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

int align_up(int v, int a) { return ((v + a - 1) / a) * a; }

double now_sec() {
    return std::chrono::duration<double>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

void sleep_ms(int ms) { usleep(static_cast<useconds_t>(ms) * 1000); }

void write_marker(const std::string& path, const std::string& content) {
    FILE* f = fopen(path.c_str(), "w");
    if (!f) return;
    fputs(content.c_str(), f);
    fclose(f);
}

bool file_exists(const std::string& path) {
    struct stat st;
    return stat(path.c_str(), &st) == 0;
}

void print_json(int worker, int device, long long frames, double elapsed,
                int width, int height, double d2h_bytes, double bytes_per_frame,
                long long loops, const std::string& decoder, bool hw,
                long long errors, const std::string& err) {
    printf("{\"worker\":%d,\"device\":%d,\"frames\":%lld,\"elapsed\":%.6f,"
           "\"fps\":%.3f,\"width\":%d,\"height\":%d,"
           "\"bytes_per_frame\":%.0f,\"d2h_bytes\":%.0f,\"loops\":%lld,"
           "\"decoder\":\"%s\",\"hw\":%s,\"errors\":%lld,\"error\":\"%s\"}\n",
           worker, device, frames, elapsed,
           elapsed > 0.0 ? frames / elapsed : 0.0, width, height,
           bytes_per_frame, d2h_bytes, loops,
           decoder.c_str(), hw ? "true" : "false", errors, err.c_str());
    fflush(stdout);
}

}  // namespace

int main(int argc, char* argv[]) {
    std::string input;
    int device = 0;
    int worker = 0;
    int decode_mode = 0;
    int sparse_tail = -1;
    int output_w = 0, output_h = 0;
    double display_fps = 0.0;
    bool device_jpeg = false;
    int jpeg_quality = 90;
    double window_s = 5.0;
    int loops = 0;
    std::string sync_dir;

    for (int i = 1; i < argc; ++i) {
        std::string a = argv[i];
        auto next = [&](const char* name) -> std::string {
            if (i + 1 >= argc) {
                fprintf(stderr, "missing arg for %s\n", name);
                exit(2);
            }
            return argv[++i];
        };
        if (a == "--input") input = next("--input");
        else if (a == "--device") device = atoi(next("--device").c_str());
        else if (a == "--worker") worker = atoi(next("--worker").c_str());
        else if (a == "--decode-mode") decode_mode = atoi(next("--decode-mode").c_str());
        else if (a == "--sparse-tail") sparse_tail = atoi(next("--sparse-tail").c_str());
        else if (a == "--output") {
            std::string spec = next("--output");
            int w = 0, h = 0;
            if (sscanf(spec.c_str(), "%dx%d", &w, &h) == 2) {
                output_w = w;
                output_h = h;
            }
        }
        else if (a == "--display-fps") display_fps = atof(next("--display-fps").c_str());
        else if (a == "--device-jpeg") device_jpeg = true;
        else if (a == "--jpeg-quality") jpeg_quality = atoi(next("--jpeg-quality").c_str());
        else if (a == "--window") window_s = atof(next("--window").c_str());
        else if (a == "--loops") loops = atoi(next("--loops").c_str());
        else if (a == "--sync-dir") sync_dir = next("--sync-dir");
        else {
            fprintf(stderr, "unknown arg: %s\n", a.c_str());
            return 2;
        }
    }
    if (input.empty()) {
        fprintf(stderr, "--input required\n");
        return 2;
    }

    VideoDecoder dec;
    dec.set_decoder_choice(DecoderChoice::Hw);
    dec.set_device_id(device);
    dec.set_channel_id(worker);   // 多路显式不同起始 channel_id
    dec.set_decode_mode(decode_mode);
    if (decode_mode == 2) dec.set_keyframe_only(true, sparse_tail);
    dec.set_output_size(output_w, output_h);
    dec.set_display_fps(display_fps);
    dec.set_device_jpeg(device_jpeg, jpeg_quality);
    dec.set_verbose(false);
    dec.set_max_reconnect(1);
    dec.set_backoff_us(0);

    std::string err;
    if (!dec.open(input, &err)) {
        if (!sync_dir.empty()) {
            write_marker(sync_dir + "/error." + std::to_string(worker), err);
        }
        print_json(worker, device, 0, 0.0, 0, 0, 0.0, 0.0, 0, "none", false, 1,
                   err);
        return 1;
    }

    const int width = dec.src_width();
    const int height = dec.src_height();
    const double bytes_per_frame =
        static_cast<double>(align_up(width, 16)) * align_up(height, 2) * 3 / 2;
    const std::string decoder = dec.decoder_name();
    const bool hw = dec.used_hw();
    const bool jpeg_active = device_jpeg && dec.output_is_jpeg();

    // 同步门：所有 worker 打开解码器后写 ready.<id>，父进程看到全部 ready 再创建 go。
    if (!sync_dir.empty()) {
        write_marker(sync_dir + "/ready." + std::to_string(worker),
                     std::to_string(device));
        const std::string go = sync_dir + "/go";
        const auto wait_t0 = now_sec();
        while (!file_exists(go)) {
            if (now_sec() - wait_t0 > 120.0) {
                print_json(worker, device, 0, 0.0, width, height, 0.0,
                           bytes_per_frame, 0, decoder, hw, 1, "sync timeout");
                return 1;
            }
            sleep_ms(1);
        }
    }

    long long frames = 0;
    long long errors = 0;
    long long loops_done = 0;
    double d2h_total = 0.0;
    const auto t0 = std::chrono::steady_clock::now();
    double elapsed = 0.0;

    for (;;) {
        if (window_s > 0.0) {
            elapsed = std::chrono::duration<double>(
                          std::chrono::steady_clock::now() - t0)
                          .count();
            if (elapsed >= window_s) break;
        } else if (loops_done >= loops) {
            break;
        }

        int r = dec.read_frame();
        if (r == 1) {
            frames++;
            const AVFrame* f = dec.frame();
            if (jpeg_active) {
                const size_t sz = (f->buf[0] && f->buf[0]->size > 0)
                                      ? f->buf[0]->size
                                      : (f->pkt_size > 0 ? (size_t)f->pkt_size : 0);
                d2h_total += static_cast<double>(sz);
            } else {
                d2h_total += bytes_per_frame;
            }
            // 与业务消费一致：立即释放帧（归还 pinned buffer）。
            av_frame_unref(dec.frame());
            continue;
        }
        if (r < 0) {
            errors++;
            print_json(worker, device, frames, elapsed, width, height,
                       d2h_total,
                       frames ? d2h_total / frames : bytes_per_frame,
                       loops_done, decoder, hw, errors, "read_frame fatal");
            return 1;
        }
        // r == 0：文件结束，循环重开以维持测量窗口。
        loops_done++;
        if (window_s <= 0.0 && loops_done >= loops) break;
        std::string reopen_err;
        if (!dec.open(input, &reopen_err)) {
            errors++;
            print_json(worker, device, frames, elapsed, width, height,
                       d2h_total,
                       frames ? d2h_total / frames : bytes_per_frame,
                       loops_done, decoder, hw, errors, reopen_err);
            return 1;
        }
    }

    elapsed = std::chrono::duration<double>(
                  std::chrono::steady_clock::now() - t0)
                  .count();
    print_json(worker, device, frames, elapsed, width, height, d2h_total,
               frames ? d2h_total / frames : bytes_per_frame,
               loops_done, decoder, hw, errors, "");
    return 0;
}
