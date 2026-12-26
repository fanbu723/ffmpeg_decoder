// =============================================================
// log.cpp — 诊断日志实现（ASCEND_DEC_LOG=off|summary|frames）
//
// 负责：
//   - 环境变量解析、JSONL 输出与进程级 CPU 采样；
//   - core 侧（解复用/解码/背压）与调用方侧（转换/限速/消费）指标合并；
//   - 默认关闭：DecodeTrace::create_from_env() 返回 nullptr，调用点零开销。
//   - 昇腾设备利用率（DVPP VDEC 等）不由本日志采集，用 npu-smi 另行观察。
// =============================================================
#include "log.hpp"

extern "C" {
#include <libavcodec/avcodec.h>
#include <libavutil/pixdesc.h>
}

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <iomanip>
#include <mutex>
#include <sstream>
#include <string>
#include <vector>

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <sys/file.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <unistd.h>

namespace {

// ---- 诊断日志辅助（仅 ASCEND_DEC_LOG 开启时使用） ----
double trace_mono_ms() {
    using namespace std::chrono;
    return duration_cast<duration<double, std::milli>>(
               steady_clock::now().time_since_epoch())
        .count();
}

int64_t trace_wall_ms() {
    using namespace std::chrono;
    return duration_cast<milliseconds>(system_clock::now().time_since_epoch()).count();
}

std::string json_escape(const std::string& s) {
    std::string o;
    o.reserve(s.size() + 8);
    for (char c : s) {
        switch (c) {
            case '"': o += "\\\""; break;
            case '\\': o += "\\\\"; break;
            case '\n': o += "\\n"; break;
            case '\r': o += "\\r"; break;
            case '\t': o += "\\t"; break;
            default:
                if ((unsigned char)c < 0x20) {
                    char b[8];
                    snprintf(b, sizeof(b), "\\u%04x", (unsigned char)c);
                    o += b;
                } else {
                    o += c;
                }
        }
    }
    return o;
}

// 日志里不打印 RTSP 账号密码：scheme://user:pass@host -> scheme://***@host
std::string sanitize_src(const std::string& in) {
    size_t scheme = in.find("://");
    if (scheme == std::string::npos) return in;
    size_t at = in.find('@', scheme + 3);
    size_t slash = in.find('/', scheme + 3);
    if (at != std::string::npos && (slash == std::string::npos || at < slash)) {
        return in.substr(0, scheme + 3) + "***@" + in.substr(at + 1);
    }
    return in;
}

const char* pict_type_str(int pt) {
    switch (pt) {
        case AV_PICTURE_TYPE_I: return "I";
        case AV_PICTURE_TYPE_P: return "P";
        case AV_PICTURE_TYPE_B: return "B";
        case AV_PICTURE_TYPE_S: return "S";
        case AV_PICTURE_TYPE_SI: return "SI";
        case AV_PICTURE_TYPE_SP: return "SP";
        case AV_PICTURE_TYPE_BI: return "BI";
        default: return "?";
    }
}

const char* conv_path_str(int p) {
    if (p == 0) return "sws";
    return "none";
}

struct ProcStatus {
    double rss_kb = -1.0;
    double hwm_kb = -1.0;
    int threads = -1;
};

// 一次性读取 /proc/self/status 中的 VmRSS/VmHWM/Threads。
ProcStatus read_proc_status() {
    ProcStatus s;
    FILE* f = fopen("/proc/self/status", "r");
    if (!f) return s;
    char line[256];
    while (fgets(line, sizeof(line), f)) {
        if (strncmp(line, "VmRSS:", 6) == 0) s.rss_kb = atof(line + 6);
        else if (strncmp(line, "VmHWM:", 6) == 0) s.hwm_kb = atof(line + 6);
        else if (strncmp(line, "Threads:", 8) == 0) s.threads = atoi(line + 8);
    }
    fclose(f);
    return s;
}

double thread_cpu_s() {
    struct rusage ru;
    if (getrusage(RUSAGE_THREAD, &ru) != 0) return -1.0;
    return (double)ru.ru_utime.tv_sec + (double)ru.ru_utime.tv_usec / 1e6 +
           (double)ru.ru_stime.tv_sec + (double)ru.ru_stime.tv_usec / 1e6;
}

int count_proc_fds() {
    DIR* d = opendir("/proc/self/fd");
    if (!d) return -1;
    int n = 0;
    while (struct dirent* e = readdir(d)) {
        if (e->d_name[0] != '.') ++n;
    }
    closedir(d);
    return n;
}

size_t log_max_bytes() {
    const char* s = getenv("ASCEND_DEC_LOG_MAX_MB");
    if (!s || !*s) return 0;
    const double mb = atof(s);
    if (mb <= 0.0) return 0;
    return static_cast<size_t>(mb * 1024.0 * 1024.0);
}

// 单次 write(2) 追加整行（O_APPEND），避免多进程写同一文件时 stdio 缓冲交错。
void append_line_fd(int fd, const std::string& line) {
    std::string buf;
    buf.reserve(line.size() + 1);
    buf.append(line);
    buf.push_back('\n');
    const char* p = buf.data();
    size_t left = buf.size();
    while (left > 0) {
        const ssize_t n = ::write(fd, p, left);
        if (n > 0) {
            p += n;
            left -= static_cast<size_t>(n);
        } else if (n < 0 && errno == EINTR) {
            continue;
        } else {
            break;
        }
    }
}

// 按大小轮转：file -> file.1（覆盖旧备份）。用 flock 在 .lock 上串行化多进程轮转。
void rotate_log_if_needed(const std::string& file, size_t max_bytes) {
    if (max_bytes == 0 || file.empty()) return;
    const std::string lock_path = file + ".lock";
    const int lk = ::open(lock_path.c_str(), O_WRONLY | O_CREAT, 0644);
    if (lk >= 0) ::flock(lk, LOCK_EX);
    struct stat st;
    if (::stat(file.c_str(), &st) == 0 &&
        static_cast<size_t>(st.st_size) >= max_bytes) {
        const std::string backup = file + ".1";
        ::rename(file.c_str(), backup.c_str());
    }
    if (lk >= 0) {
        ::flock(lk, LOCK_UN);
        ::close(lk);
    }
}

// 进程级共享输出：多实例写 stderr/同一文件时用全局锁串行化；单次 write 追加。
void trace_write_line(const std::string& line, const std::string& file) {
    static std::mutex m;
    static int fd = -1;
    static std::string opened;
    static bool inited = false;
    std::lock_guard<std::mutex> lk(m);
    const size_t max_bytes = log_max_bytes();

    auto open_target = [&]() {
        if (fd >= 0 && fd != STDERR_FILENO) ::close(fd);
        fd = -1;
        opened = file;
        if (!file.empty()) {
            fd = ::open(file.c_str(), O_WRONLY | O_CREAT | O_APPEND, 0644);
            if (fd < 0) fd = STDERR_FILENO;
        } else {
            fd = STDERR_FILENO;
        }
        inited = true;
    };

    if (!inited || opened != file) {
        open_target();
    } else if (fd > STDERR_FILENO) {
        // 其他进程轮转后路径 inode 会变化，跟随重开新文件。
        struct stat path_st, fd_st;
        if (::stat(file.c_str(), &path_st) == 0 &&
            ::fstat(fd, &fd_st) == 0 &&
            (path_st.st_ino != fd_st.st_ino || path_st.st_dev != fd_st.st_dev)) {
            open_target();
        }
    }

    if (max_bytes > 0 && fd > STDERR_FILENO) {
        struct stat st;
        if (::fstat(fd, &st) == 0 &&
            static_cast<size_t>(st.st_size) >= max_bytes) {
            rotate_log_if_needed(file, max_bytes);
            open_target();
        }
    }

    if (fd < 0) fd = STDERR_FILENO;
    append_line_fd(fd, line);
}


}  // namespace

static std::atomic<uint64_t> g_trace_inst{0};

struct DecodeTrace::Impl {
    enum Mode { OFF = 0, SUMMARY = 1, FRAMES = 2 };

    struct Stat {
        std::vector<double> v;
        // 非负指标（耗时/队列等），负数视为无效哨兵跳过
        void add(double x) { if (x >= 0.0) v.push_back(x); }
        // 有符号指标（jitter 可为负）
        void add_signed(double x) { if (x == x) v.push_back(x); }
        void clear() { v.clear(); }
    };

    struct PendingPkt {
        int64_t pts = AV_NOPTS_VALUE;
        double t_pkt_rel = -1.0;
        int64_t arr_wall = -1;
        double t_send_rel = -1.0;
        double t_send_abs = -1.0;
        double demux_wait_ms = -1.0;
        double pkt_iat_ms = -1.0;
        double pkt_delta_ms = -1.0;
        double pkt_jitter_ms = -1.0;
        double pkt_drift_ms = -1.0;
        int pkt_size = -1;
        bool pkt_key = false;
    };

    struct LastFrame {
        uint64_t seq = 0;
        int64_t pts = AV_NOPTS_VALUE;
        double pts_ms = -1.0;
        int pict_type = 0;
        bool key = false;
        int pkt_size = -1;
        double arr_rel = -1.0;
        int64_t arr_wall = -1;
        double demux_wait_ms = -1.0;
        double pkt_iat_ms = -1.0;
        double pkt_delta_ms = -1.0;
        double pkt_jitter_ms = -1.0;
        double pkt_drift_ms = -1.0;
        double send_to_recv_ms = -1.0;
        double decode_call_ms = -1.0;
        double dec_drift_ms = -1.0;
        double since_key_ms = -1.0;
        int inflight = 0;
        bool pkt_matched = false;
        double vdec_frame_ms = -1.0;
        double vdec_get_wait_ms = -1.0;
        double d2h_ms = -1.0;
        double device_jpeg_ms = -1.0;
        double worker_iter_ms = -1.0;
        double queue_wait_ms = -1.0;
        int queue_len = -1;
        long long d2h_bytes = -1;
    };

    Mode mode_ = OFF;
    double interval_ms_ = 1000.0;
    int sample_ = 1;
    double slow_ms_ = 0.0;
    std::string file_;
    uint64_t inst_id_ = 0;
    std::mutex mtx_;
    DecodeLogContext ctx_;
    double t0_mono_ = 0.0;
    double last_summary_rel_ = 0.0;
    double read_frame_start_rel_ = -1.0;
    uint64_t frame_seq_ = 0;
    uint64_t epoch_ = 0;

    std::deque<PendingPkt> pending_;
    PendingPkt cur_pkt_;
    bool cur_pkt_valid_ = false;
    int sent_ok_ = 0;
    int recv_frames_ = 0;
    int inflight_max_ = 0;
    int send_eagain_interval_ = 0;
    int send_eagain_total_ = 0;
    int pts_map_miss_interval_ = 0;
    int sparse_dropped_interval_ = 0;
    int reconnects_total_ = 0;
    int reconnects_interval_ = 0;

    bool pkt_anchor_valid_ = false;
    double pkt_anchor_pts_ms_ = 0.0;
    double pkt_anchor_rel_ms_ = 0.0;
    double prev_pkt_rel_ = -1.0;
    double prev_pkt_pts_ms_ = -1.0;
    double last_key_rel_ = -1.0;
    double last_gop_ms_ = -1.0;
    double last_pkt_drift_ms_ = -1.0;

    bool dec_anchor_valid_ = false;
    double dec_anchor_pts_ms_ = 0.0;
    double dec_anchor_rel_ms_ = 0.0;
    double dec_max_pts_ms_ = -1.0;
    double last_dec_drift_ms_ = -1.0;
    double tb_sec_ = 0.0;
    bool live_ = false;

    int w_pkts_ = 0;
    int w_pkt_gap_ = 0;
    int w_frames_ = 0;
    int w_published_ = 0;
    int w_saved_ = 0;
    int w_pacing_skip_ = 0;
    int w_pacing_late_ = 0;
    int w_key_filtered_ = 0;
    int w_conv_sws_ = 0;
    int w_consumer_calls_ = 0;
    uint64_t w_consumer_missed_ = 0;
    uint64_t w_consumer_gap_max_ = 0;
    Stat st_demux_, st_pkt_iat_, st_pkt_delta_, st_pkt_jitter_, st_send_to_recv_, st_decode_call_;
    Stat st_loop_, st_conv_, st_encode_, st_write_, st_save_, st_local_e2e_;
    Stat st_slot_age_, st_consumer_wait_;
    Stat st_pkt_drift_, st_dec_drift_;
    Stat st_vdec_frame_, st_vdec_get_wait_, st_d2h_, st_device_jpeg_, st_worker_iter_, st_queue_wait_;
    long long w_d2h_bytes_ = 0;
    uint64_t w_send_buf_full_retry_ = 0;
    double w_send_buf_full_wait_ms_ = 0.0;
    uint64_t w_send_error_ = 0;
    uint64_t w_get_error_ = 0;
    uint64_t w_get_empty_ = 0;
    uint64_t w_display_skip_ = 0;
    uint64_t prev_send_buf_full_retry_ = 0;
    uint64_t prev_send_buf_full_wait_us_ = 0;
    uint64_t prev_send_error_ = 0;
    uint64_t prev_get_error_ = 0;
    uint64_t prev_get_empty_ = 0;
    uint64_t prev_display_skip_ = 0;
    uint64_t w_errors_ = 0;
    uint64_t errors_total_ = 0;
    std::string last_error_;
    double last_error_mono_ms_ = -1.0;
    bool cpu_prev_valid_ = false;
    double cpu_prev_s_ = 0.0;
    double dec_thread_cpu_s_ = 0.0;
    double dec_thread_cpu_prev_s_ = 0.0;
    bool dec_thread_cpu_seen_ = false;
    bool dec_thread_cpu_prev_valid_ = false;
    double cons_thread_cpu_s_ = 0.0;
    double cons_thread_cpu_prev_s_ = 0.0;
    bool cons_thread_cpu_seen_ = false;
    bool cons_thread_cpu_prev_valid_ = false;
    LastFrame last_frame_;

    Impl() {
        const char* s = getenv("ASCEND_DEC_LOG");
        if (s && *s) {
            std::string v(s);
            if (v == "summary" || v == "1" || v == "true")
                mode_ = SUMMARY;
            else if (v == "frames" || v == "all" || v == "2")
                mode_ = FRAMES;
        }
        const char* iv = getenv("ASCEND_DEC_LOG_INTERVAL");
        double sec = (iv && *iv) ? atof(iv) : 1.0;
        if (sec > 0.0) interval_ms_ = sec * 1000.0;
        const char* smp = getenv("ASCEND_DEC_LOG_SAMPLE");
        int n = (smp && *smp) ? atoi(smp) : 1;
        if (n > 0) sample_ = n;
        const char* sl = getenv("ASCEND_DEC_LOG_SLOW_MS");
        double slow = (sl && *sl) ? atof(sl) : 0.0;
        if (slow > 0.0) slow_ms_ = slow;
        const char* f = getenv("ASCEND_DEC_LOG_FILE");
        if (f && *f) file_ = f;
        inst_id_ = ++g_trace_inst;
        t0_mono_ = trace_mono_ms();
        last_summary_rel_ = 0.0;
    }

    bool enabled() const { return mode_ != OFF; }
    double now_rel() const { return trace_mono_ms() - t0_mono_; }

    static std::string stat_json(const Stat& s) {
        if (s.v.empty()) return "null";
        std::vector<double> t = s.v;
        std::sort(t.begin(), t.end());
        auto q = [&](double p) -> double {
            size_t idx = (size_t)std::ceil(p * (double)(t.size() - 1));
            if (idx >= t.size()) idx = t.size() - 1;
            return t[idx];
        };
        double sum = 0.0;
        for (double x : t) sum += x;
        char b[256];
        snprintf(b, sizeof(b),
                 "{\"n\":%zu,\"avg\":%.2f,\"p50\":%.2f,\"p95\":%.2f,\"p99\":%.2f,\"min\":%.2f,\"max\":%.2f}",
                 t.size(), sum / (double)t.size(), q(0.50), q(0.95), q(0.99), t.front(), t.back());
        return std::string(b);
    }

    void set_context(const DecodeLogContext& c) {
        std::lock_guard<std::mutex> lk(mtx_);
        ctx_ = c;
        ctx_.src = sanitize_src(ctx_.src);
    }

    static uint64_t delta_u64(uint64_t cur, uint64_t& prev) {
        const uint64_t d = (cur >= prev) ? (cur - prev) : cur;
        prev = cur;
        return d;
    }

    void reset_stream_locked() {
        pending_.clear();
        cur_pkt_valid_ = false;
        sent_ok_ = recv_frames_ = 0;
        inflight_max_ = 0;
        pkt_anchor_valid_ = false;
        prev_pkt_rel_ = -1.0;
        prev_pkt_pts_ms_ = -1.0;
        last_key_rel_ = -1.0;
        last_gop_ms_ = -1.0;
        last_pkt_drift_ms_ = -1.0;
        dec_anchor_valid_ = false;
        dec_max_pts_ms_ = -1.0;
        last_dec_drift_ms_ = -1.0;
        tb_sec_ = 0.0;
        live_ = false;
        last_frame_ = LastFrame{};
        // 新 VDEC 实例的累计计数从 0 起，重新同步差分基准。
        prev_send_buf_full_retry_ = 0;
        prev_send_buf_full_wait_us_ = 0;
        prev_send_error_ = 0;
        prev_get_error_ = 0;
        prev_get_empty_ = 0;
        prev_display_skip_ = 0;
        epoch_++;
    }

    void on_stream_reset() {
        std::lock_guard<std::mutex> lk(mtx_);
        reset_stream_locked();
    }

    void note_reconnect() {
        std::lock_guard<std::mutex> lk(mtx_);
        reconnects_total_++;
        reconnects_interval_++;
    }

    void note_error(const std::string& reason) {
        std::lock_guard<std::mutex> lk(mtx_);
        w_errors_++;
        errors_total_++;
        last_error_ = reason.empty() ? "unknown" : reason.substr(0, 200);
        last_error_mono_ms_ = trace_mono_ms();
    }

    void begin_read_frame() {
        std::lock_guard<std::mutex> lk(mtx_);
        read_frame_start_rel_ = now_rel();
    }

    void on_video_packet(int64_t pts, int64_t dts, int pkt_size, bool key,
                         double demux_wait_ms, double tb_sec, bool live) {
        std::lock_guard<std::mutex> lk(mtx_);
        const double now = now_rel();
        if (tb_sec > 0.0) tb_sec_ = tb_sec;
        live_ = live;

        double media_ms = -1.0;
        if (tb_sec > 0.0) {
            if (dts != AV_NOPTS_VALUE) media_ms = (double)dts * tb_sec * 1000.0;
            else if (pts != AV_NOPTS_VALUE) media_ms = (double)pts * tb_sec * 1000.0;
        }
        const bool iat_ok = (prev_pkt_rel_ >= 0.0 && now >= prev_pkt_rel_);
        const double iat = iat_ok ? now - prev_pkt_rel_ : -1.0;
        const bool delta_ok = (media_ms >= 0.0 && prev_pkt_pts_ms_ >= 0.0);
        const double delta = delta_ok ? media_ms - prev_pkt_pts_ms_ : -1.0;
        const bool jitter_ok = iat_ok && delta_ok;
        const double jitter = jitter_ok ? iat - delta : -1.0;

        double drift = -1.0;
        if (live && media_ms >= 0.0) {
            if (!pkt_anchor_valid_) {
                pkt_anchor_valid_ = true;
                pkt_anchor_pts_ms_ = media_ms;
                pkt_anchor_rel_ms_ = now;
                drift = 0.0;
            } else {
                drift = (now - pkt_anchor_rel_ms_) - (media_ms - pkt_anchor_pts_ms_);
            }
            last_pkt_drift_ms_ = drift;
            st_pkt_drift_.add_signed(drift);
        } else {
            last_pkt_drift_ms_ = -1.0;
        }

        if (key) {
            if (last_key_rel_ >= 0.0 && now > last_key_rel_)
                last_gop_ms_ = now - last_key_rel_;
            last_key_rel_ = now;
        }

        st_demux_.add(demux_wait_ms);
        if (iat_ok) st_pkt_iat_.add(iat);
        if (delta_ok) st_pkt_delta_.add(delta);
        if (jitter_ok) st_pkt_jitter_.add_signed(jitter);
        if (iat_ok) {
            const double gap_thr = (delta_ok && delta > 0.0)
                                       ? std::max(2.0 * delta, 100.0) : 200.0;
            if (iat > gap_thr) w_pkt_gap_++;
        }
        w_pkts_++;
        prev_pkt_rel_ = now;
        prev_pkt_pts_ms_ = media_ms;

        cur_pkt_ = PendingPkt{};
        cur_pkt_.pts = pts;
        cur_pkt_.t_pkt_rel = now;
        cur_pkt_.arr_wall = trace_wall_ms();
        cur_pkt_.demux_wait_ms = demux_wait_ms;
        cur_pkt_.pkt_iat_ms = iat;
        cur_pkt_.pkt_delta_ms = delta;
        cur_pkt_.pkt_jitter_ms = jitter;
        cur_pkt_.pkt_drift_ms = drift;
        cur_pkt_.pkt_size = pkt_size;
        cur_pkt_.pkt_key = key;
        cur_pkt_valid_ = true;

        maybe_summary_locked(now);
    }

    void on_sparse_drop() {
        std::lock_guard<std::mutex> lk(mtx_);
        sparse_dropped_interval_++;
        cur_pkt_valid_ = false;
    }

    void on_send_eagain() {
        std::lock_guard<std::mutex> lk(mtx_);
        send_eagain_interval_++;
        send_eagain_total_++;
    }

    void on_packet_sent(int64_t pts) {
        std::lock_guard<std::mutex> lk(mtx_);
        if (!cur_pkt_valid_) return;
        const double now = now_rel();
        cur_pkt_.pts = pts;
        cur_pkt_.t_send_rel = now;
        cur_pkt_.t_send_abs = trace_mono_ms();
        pending_.push_back(cur_pkt_);
        if (pending_.size() > 256) pending_.pop_front();
        cur_pkt_valid_ = false;
        sent_ok_++;
        const int infl = (int)pending_.size();
        if (infl > inflight_max_) inflight_max_ = infl;
    }

    void on_frame_received(int64_t frame_pts, int pict_type, bool key,
                           double tb_sec, bool live,
                           const DecodeLogVdecTiming* vdec) {
        std::lock_guard<std::mutex> lk(mtx_);
        const double now = now_rel();
        if (tb_sec > 0.0) tb_sec_ = tb_sec;
        live_ = live;

        bool matched = false;
        PendingPkt pp;
        if (!pending_.empty()) {
            int idx = -1;
            if (frame_pts != AV_NOPTS_VALUE) {
                for (size_t i = 0; i < pending_.size(); ++i) {
                    if (pending_[i].pts == frame_pts) { idx = (int)i; break; }
                }
            }
            if (idx < 0) {
                idx = 0;
                pts_map_miss_interval_++;
            } else {
                matched = true;
            }
            pp = pending_[idx];
            // 清掉已不可能再输出的陈旧条目（解码错误/丢包/启动期未出帧）：
            // 输出按 PTS 递增，PTS 小于当前输出帧的 pending 包已被丢弃，不能算在途。
            std::deque<PendingPkt> keep;
            for (size_t i = 0; i < pending_.size(); ++i) {
                if ((int)i == idx) continue;
                const PendingPkt& e = pending_[i];
                if (frame_pts != AV_NOPTS_VALUE && e.pts != AV_NOPTS_VALUE && e.pts < frame_pts)
                    continue;
                keep.push_back(e);
            }
            pending_.swap(keep);
        }

        recv_frames_++;
        int inflight = (int)pending_.size();
        if (inflight > inflight_max_) inflight_max_ = inflight;

        double pts_ms = -1.0;
        if (tb_sec > 0.0 && frame_pts != AV_NOPTS_VALUE)
            pts_ms = (double)frame_pts * tb_sec * 1000.0;

        if (live && pts_ms >= 0.0) {
            if (!dec_anchor_valid_) {
                dec_anchor_valid_ = true;
                dec_anchor_pts_ms_ = pts_ms;
                dec_anchor_rel_ms_ = now;
                dec_max_pts_ms_ = pts_ms;
                last_dec_drift_ms_ = 0.0;
            } else {
                if (pts_ms > dec_max_pts_ms_) dec_max_pts_ms_ = pts_ms;
                last_dec_drift_ms_ = (now - dec_anchor_rel_ms_) - (dec_max_pts_ms_ - dec_anchor_pts_ms_);
            }
        } else {
            last_dec_drift_ms_ = -1.0;
        }
        if (live && pts_ms >= 0.0) st_dec_drift_.add_signed(last_dec_drift_ms_);

        const double send_to_recv =
            (pp.t_send_rel >= 0.0 && now >= pp.t_send_rel) ? now - pp.t_send_rel : -1.0;
        const double since_key = (last_key_rel_ >= 0.0 && now >= last_key_rel_)
                                     ? now - last_key_rel_ : -1.0;
        const double decode_call = (read_frame_start_rel_ >= 0.0 && now >= read_frame_start_rel_)
                                       ? now - read_frame_start_rel_ : -1.0;

        last_frame_ = LastFrame{};
        last_frame_.seq = ++frame_seq_;
        last_frame_.pts = frame_pts;
        last_frame_.pts_ms = pts_ms;
        last_frame_.pict_type = (int)pict_type;
        last_frame_.key = key;
        last_frame_.pkt_size = pp.pkt_size;
        last_frame_.arr_rel = pp.t_pkt_rel;
        last_frame_.arr_wall = pp.arr_wall;
        last_frame_.demux_wait_ms = pp.demux_wait_ms;
        last_frame_.pkt_iat_ms = pp.pkt_iat_ms;
        last_frame_.pkt_delta_ms = pp.pkt_delta_ms;
        last_frame_.pkt_jitter_ms = pp.pkt_jitter_ms;
        last_frame_.pkt_drift_ms = pp.pkt_drift_ms;
        last_frame_.send_to_recv_ms = send_to_recv;
        last_frame_.decode_call_ms = decode_call;
        last_frame_.dec_drift_ms = last_dec_drift_ms_;
        last_frame_.since_key_ms = since_key;
        last_frame_.inflight = inflight;
        last_frame_.pkt_matched = matched;

        if (vdec && vdec->valid) {
            last_frame_.vdec_get_wait_ms = vdec->get_wait_ms;
            last_frame_.d2h_ms = vdec->d2h_ms;
            last_frame_.device_jpeg_ms = vdec->device_jpeg_ms;
            last_frame_.worker_iter_ms = vdec->worker_iter_ms;
            last_frame_.queue_wait_ms = vdec->queue_wait_ms;
            last_frame_.queue_len = vdec->queue_len;
            last_frame_.d2h_bytes = vdec->d2h_bytes;
            if (pp.t_send_abs >= 0.0 && vdec->ready_mono_ms >= pp.t_send_abs) {
                last_frame_.vdec_frame_ms = vdec->ready_mono_ms - pp.t_send_abs;
                st_vdec_frame_.add(last_frame_.vdec_frame_ms);
            }
            st_vdec_get_wait_.add(vdec->get_wait_ms);
            st_d2h_.add(vdec->d2h_ms);
            st_device_jpeg_.add(vdec->device_jpeg_ms);
            st_worker_iter_.add(vdec->worker_iter_ms);
            st_queue_wait_.add(vdec->queue_wait_ms);
            if (vdec->d2h_bytes >= 0) w_d2h_bytes_ += vdec->d2h_bytes;
            w_send_buf_full_retry_ += delta_u64(vdec->send_buf_full_retry, prev_send_buf_full_retry_);
            w_send_buf_full_wait_ms_ +=
                static_cast<double>(delta_u64(vdec->send_buf_full_wait_us, prev_send_buf_full_wait_us_)) / 1000.0;
            w_send_error_ += delta_u64(vdec->send_error, prev_send_error_);
            w_get_error_ += delta_u64(vdec->get_error, prev_get_error_);
            w_get_empty_ += delta_u64(vdec->get_empty, prev_get_empty_);
            w_display_skip_ += delta_u64(vdec->display_skip, prev_display_skip_);
        }

        if (send_to_recv >= 0.0) st_send_to_recv_.add(send_to_recv);
        st_decode_call_.add(decode_call);
        w_frames_++;
        maybe_summary_locked(now);
    }

    void frame_done(const DecodeFrameExtra& extra) {
        std::lock_guard<std::mutex> lk(mtx_);
        const double now = now_rel();
        const double tcpu = thread_cpu_s();
        if (tcpu >= 0.0) {
            dec_thread_cpu_s_ = tcpu;
            dec_thread_cpu_seen_ = true;
        }
        const double e2e = (last_frame_.arr_rel >= 0.0 && now >= last_frame_.arr_rel)
                               ? now - last_frame_.arr_rel : -1.0;

        st_loop_.add(extra.loop_ms);
        st_local_e2e_.add(e2e);
        st_conv_.add(extra.conv_ms);
        st_encode_.add(extra.encode_ms);
        st_write_.add(extra.write_ms);
        st_save_.add(extra.save_ms);
        if (extra.conv_path == 0) w_conv_sws_++;
        if (extra.published) w_published_++;
        if (extra.saved) w_saved_++;
        if (extra.pacing_skip) w_pacing_skip_++;
        if (extra.pacing_late_reset) w_pacing_late_++;
        if (extra.key_filtered) w_key_filtered_++;

        if (mode_ == FRAMES) {
            bool logit = (sample_ <= 1) ||
                         (last_frame_.seq % (uint64_t)sample_ == 0);
            if (!logit && slow_ms_ > 0.0 && e2e >= slow_ms_) logit = true;
            if (logit) emit_frame_locked(e2e, extra);
        }
        maybe_summary_locked(now);
    }

    void consumer(int seq_gap, double wait_ms, double slot_age_ms) {
        std::lock_guard<std::mutex> lk(mtx_);
        const double now = now_rel();
        const double tcpu = thread_cpu_s();
        if (tcpu >= 0.0) {
            cons_thread_cpu_s_ = tcpu;
            cons_thread_cpu_seen_ = true;
        }
        w_consumer_calls_++;
        st_consumer_wait_.add(wait_ms);
        st_slot_age_.add(slot_age_ms);
        if (seq_gap > 1) {
            const uint64_t miss = (uint64_t)(seq_gap - 1);
            w_consumer_missed_ += miss;
            if ((uint64_t)seq_gap > w_consumer_gap_max_) w_consumer_gap_max_ = (uint64_t)seq_gap;
        }
        maybe_summary_locked(now);
    }

    void emit_frame_locked(double e2e, const DecodeFrameExtra& extra) {
        std::ostringstream o;
        o << std::fixed << std::setprecision(2);
        o << "{\"kind\":\"frame\",\"pid\":" << (long)getpid()
          << ",\"inst\":" << inst_id_
          << ",\"epoch\":" << epoch_
          << ",\"seq\":" << last_frame_.seq
          << ",\"ts_ms\":" << trace_wall_ms()
          << ",\"pts\":" << (long long)last_frame_.pts
          << ",\"pts_ms\":" << last_frame_.pts_ms
          << ",\"type\":\"" << pict_type_str(last_frame_.pict_type) << "\""
          << ",\"key\":" << (last_frame_.key ? "true" : "false")
          << ",\"pkt_size\":" << last_frame_.pkt_size
          << ",\"arr_wall_ms\":" << (long long)last_frame_.arr_wall
          << ",\"demux_wait_ms\":" << last_frame_.demux_wait_ms
          << ",\"pkt_iat_ms\":" << last_frame_.pkt_iat_ms
          << ",\"pkt_delta_ms\":" << last_frame_.pkt_delta_ms
          << ",\"pkt_jitter_ms\":" << last_frame_.pkt_jitter_ms
          << ",\"pkt_drift_ms\":" << last_frame_.pkt_drift_ms
          << ",\"send_to_recv_ms\":" << last_frame_.send_to_recv_ms
          << ",\"decode_call_ms\":" << last_frame_.decode_call_ms
          << ",\"dec_drift_ms\":" << last_frame_.dec_drift_ms
          << ",\"since_key_ms\":" << last_frame_.since_key_ms
          << ",\"inflight\":" << last_frame_.inflight
          << ",\"pts_map\":" << (last_frame_.pkt_matched ? "true" : "false")
          << ",\"loop_ms\":" << extra.loop_ms
          << ",\"conv_ms\":" << extra.conv_ms
          << ",\"conv_path\":\"" << conv_path_str(extra.conv_path) << "\""
          << ",\"encode_ms\":" << extra.encode_ms
          << ",\"write_ms\":" << extra.write_ms
          << ",\"save_ms\":" << extra.save_ms
          << ",\"published\":" << (extra.published ? "true" : "false")
          << ",\"saved\":" << (extra.saved ? "true" : "false")
          << ",\"pacing_skip\":" << (extra.pacing_skip ? "true" : "false")
          << ",\"pacing_late_reset\":" << (extra.pacing_late_reset ? "true" : "false")
          << ",\"key_filtered\":" << (extra.key_filtered ? "true" : "false")
          << ",\"local_e2e_ms\":" << e2e
          << ",\"vdec_frame_ms\":" << last_frame_.vdec_frame_ms
          << ",\"vdec_get_wait_ms\":" << last_frame_.vdec_get_wait_ms
          << ",\"d2h_ms\":" << last_frame_.d2h_ms
          << ",\"device_jpeg_ms\":" << last_frame_.device_jpeg_ms
          << ",\"worker_iter_ms\":" << last_frame_.worker_iter_ms
          << ",\"queue_wait_ms\":" << last_frame_.queue_wait_ms
          << ",\"vdec_queue_len\":" << last_frame_.queue_len
          << ",\"d2h_bytes\":" << last_frame_.d2h_bytes
          << ",\"mono_ms\":" << trace_mono_ms()
          << ",\"schema_v\":2"
          << "}";
        trace_write_line(o.str(), file_);
    }

    void emit_summary_locked(double now) {
        double dt_ms = now - last_summary_rel_;
        if (dt_ms <= 0.0) dt_ms = interval_ms_;
        const double dt_s = dt_ms / 1000.0;

        double media_rate = -1.0, dec_drift = -1.0;
        if (live_ && dec_anchor_valid_ && (now - dec_anchor_rel_ms_) > 1.0) {
            const double el = now - dec_anchor_rel_ms_;
            media_rate = (dec_max_pts_ms_ - dec_anchor_pts_ms_) / el;
            dec_drift = el - (dec_max_pts_ms_ - dec_anchor_pts_ms_);
        }
        const double pkt_drift = live_ ? last_pkt_drift_ms_ : -1.0;

        double cpu_pct = -1.0;
        struct rusage ru;
        if (getrusage(RUSAGE_SELF, &ru) == 0) {
            const double cpu_s = (double)ru.ru_utime.tv_sec + ru.ru_utime.tv_usec / 1e6 +
                                 (double)ru.ru_stime.tv_sec + ru.ru_stime.tv_usec / 1e6;
            if (cpu_prev_valid_ && dt_s > 0.0) cpu_pct = (cpu_s - cpu_prev_s_) / dt_s * 100.0;
            cpu_prev_s_ = cpu_s;
            cpu_prev_valid_ = true;
        }
        const ProcStatus ps = read_proc_status();
        const double rss_mb = ps.rss_kb >= 0.0 ? ps.rss_kb / 1024.0 : -1.0;
        const double hwm_mb = ps.hwm_kb >= 0.0 ? ps.hwm_kb / 1024.0 : -1.0;
        const int threads = ps.threads;
        const int fds = count_proc_fds();
        double dec_thread_pct = -1.0, cons_thread_pct = -1.0;
        if (dec_thread_cpu_seen_ && dt_s > 0.0) {
            if (dec_thread_cpu_prev_valid_)
                dec_thread_pct = (dec_thread_cpu_s_ - dec_thread_cpu_prev_s_) / dt_s * 100.0;
            dec_thread_cpu_prev_s_ = dec_thread_cpu_s_;
            dec_thread_cpu_prev_valid_ = true;
        }
        if (cons_thread_cpu_seen_ && dt_s > 0.0) {
            if (cons_thread_cpu_prev_valid_)
                cons_thread_pct = (cons_thread_cpu_s_ - cons_thread_cpu_prev_s_) / dt_s * 100.0;
            cons_thread_cpu_prev_s_ = cons_thread_cpu_s_;
            cons_thread_cpu_prev_valid_ = true;
        }
        const char* pix_name = ctx_.pix_fmt >= 0
            ? av_get_pix_fmt_name(static_cast<AVPixelFormat>(ctx_.pix_fmt)) : nullptr;
        const double err_age_ms = last_error_mono_ms_ >= 0.0
            ? (trace_mono_ms() - last_error_mono_ms_) : -1.0;

        std::ostringstream o;
        o << std::fixed << std::setprecision(2);
        o << "{\"kind\":\"summary\",\"pid\":" << (long)getpid()
          << ",\"inst\":" << inst_id_
          << ",\"ts_ms\":" << trace_wall_ms()
          << ",\"dt_s\":" << dt_s
          << ",\"src\":\"" << json_escape(ctx_.src) << "\""
          << ",\"prefix\":\"" << json_escape(ctx_.prefix) << "\""
          << ",\"decoder\":\"" << json_escape(ctx_.decoder) << "\""
          << ",\"hw\":" << (ctx_.used_hw ? "true" : "false")
          << ",\"channel_id\":" << ctx_.channel_id
          << ",\"decode_mode\":" << ctx_.decode_mode
          << ",\"target_fps\":" << ctx_.target_fps
          << ",\"sparse_tail\":" << ctx_.sparse_tail
          << ",\"live\":" << (ctx_.live ? "true" : "false")
          << ",\"pkt_fps\":" << ((double)w_pkts_ / dt_s)
          << ",\"decoded_fps\":" << ((double)w_frames_ / dt_s)
          << ",\"published_fps\":" << ((double)w_published_ / dt_s)
          << ",\"saved_fps\":" << ((double)w_saved_ / dt_s)
          << ",\"decoded_media_rate\":" << media_rate
          << ",\"pkt_drift_ms\":" << pkt_drift
          << ",\"dec_drift_ms\":" << dec_drift
          << ",\"demux_wait_ms\":" << stat_json(st_demux_)
          << ",\"pkt_iat_ms\":" << stat_json(st_pkt_iat_)
          << ",\"pkt_delta_ms\":" << stat_json(st_pkt_delta_)
          << ",\"pkt_jitter_ms\":" << stat_json(st_pkt_jitter_)
          << ",\"pkt_gap\":" << w_pkt_gap_
          << ",\"send_to_recv_ms\":" << stat_json(st_send_to_recv_)
          << ",\"decode_call_ms\":" << stat_json(st_decode_call_)
          << ",\"loop_ms\":" << stat_json(st_loop_)
          << ",\"local_e2e_ms\":" << stat_json(st_local_e2e_)
          << ",\"conv_ms\":" << stat_json(st_conv_)
          << ",\"encode_ms\":" << stat_json(st_encode_)
          << ",\"write_ms\":" << stat_json(st_write_)
          << ",\"save_ms\":" << stat_json(st_save_)
          << ",\"inflight\":" << (int)pending_.size()
          << ",\"inflight_max\":" << inflight_max_
          << ",\"send_eagain\":" << send_eagain_interval_
          << ",\"send_eagain_total\":" << send_eagain_total_
          << ",\"pts_map_miss\":" << pts_map_miss_interval_
          << ",\"sparse_dropped\":" << sparse_dropped_interval_
          << ",\"pacing_skip\":" << w_pacing_skip_
          << ",\"pacing_late_reset\":" << w_pacing_late_
          << ",\"key_filtered\":" << w_key_filtered_
          << ",\"conv_sws\":" << w_conv_sws_
          << ",\"consumer_calls\":" << w_consumer_calls_
          << ",\"consumer_missed_frames\":" << w_consumer_missed_
          << ",\"consumer_seq_gap_max\":" << w_consumer_gap_max_
          << ",\"slot_age_ms\":" << stat_json(st_slot_age_)
          << ",\"consumer_wait_ms\":" << stat_json(st_consumer_wait_)
          << ",\"reconnect\":" << reconnects_interval_
          << ",\"reconnect_total\":" << reconnects_total_
          << ",\"gop_ms\":" << last_gop_ms_
          << ",\"cpu_pct\":" << cpu_pct
          << ",\"decode_thread_cpu_pct\":" << dec_thread_pct
          << ",\"consumer_thread_cpu_pct\":" << cons_thread_pct
          << ",\"width\":" << ctx_.src_w
          << ",\"height\":" << ctx_.src_h
          << ",\"pix_fmt\":\"" << (pix_name ? pix_name : "none") << "\""
          << ",\"out_width\":" << ctx_.out_w
          << ",\"out_height\":" << ctx_.out_h
          << ",\"device_id\":" << ctx_.device_id
          << ",\"transport\":\"" << json_escape(ctx_.transport) << "\""
          << ",\"device_jpeg\":" << (ctx_.device_jpeg ? "true" : "false")
          << ",\"device_callback\":" << (ctx_.device_callback ? "true" : "false")
          << ",\"jpeg_quality\":" << ctx_.jpeg_quality
          << ",\"vdec_frame_ms\":" << stat_json(st_vdec_frame_)
          << ",\"vdec_get_wait_ms\":" << stat_json(st_vdec_get_wait_)
          << ",\"d2h_ms\":" << stat_json(st_d2h_)
          << ",\"device_jpeg_ms\":" << stat_json(st_device_jpeg_)
          << ",\"worker_iter_ms\":" << stat_json(st_worker_iter_)
          << ",\"queue_wait_ms\":" << stat_json(st_queue_wait_)
          << ",\"d2h_bytes_per_s\":" << (dt_s > 0.0 ? (double)w_d2h_bytes_ / dt_s : 0.0)
          << ",\"d2h_gbps\":" << (dt_s > 0.0 ? (double)w_d2h_bytes_ / dt_s / 1e9 : 0.0)
          << ",\"send_buf_full_retry\":" << w_send_buf_full_retry_
          << ",\"send_buf_full_wait_ms\":" << w_send_buf_full_wait_ms_
          << ",\"send_error\":" << w_send_error_
          << ",\"get_error\":" << w_get_error_
          << ",\"get_empty\":" << w_get_empty_
          << ",\"display_skip\":" << w_display_skip_
          << ",\"pkt_drift_stats_ms\":" << stat_json(st_pkt_drift_)
          << ",\"dec_drift_stats_ms\":" << stat_json(st_dec_drift_)
          << ",\"error_count\":" << w_errors_
          << ",\"error_total\":" << errors_total_
          << ",\"last_error\":\"" << json_escape(last_error_) << "\""
          << ",\"last_error_age_ms\":" << err_age_ms
          << ",\"rss_mb\":" << rss_mb
          << ",\"hwm_mb\":" << hwm_mb
          << ",\"threads\":" << threads
          << ",\"fds\":" << fds
          << ",\"mono_ms\":" << trace_mono_ms()
          << ",\"schema_v\":2"
          << "}";
        trace_write_line(o.str(), file_);

        // 清空窗口统计
        st_demux_.clear(); st_pkt_iat_.clear(); st_pkt_delta_.clear(); st_pkt_jitter_.clear();
        st_send_to_recv_.clear(); st_decode_call_.clear();
        st_loop_.clear(); st_local_e2e_.clear(); st_conv_.clear(); st_encode_.clear(); st_write_.clear(); st_save_.clear();
        st_slot_age_.clear(); st_consumer_wait_.clear();
        st_pkt_drift_.clear(); st_dec_drift_.clear();
        st_vdec_frame_.clear(); st_vdec_get_wait_.clear(); st_d2h_.clear();
        st_device_jpeg_.clear(); st_worker_iter_.clear(); st_queue_wait_.clear();
        w_pkts_ = w_pkt_gap_ = w_frames_ = w_published_ = w_saved_ = 0;
        w_pacing_skip_ = w_pacing_late_ = w_key_filtered_ = 0;
        w_conv_sws_ = 0;
        w_consumer_calls_ = 0; w_consumer_missed_ = 0; w_consumer_gap_max_ = 0;
        send_eagain_interval_ = 0;
        pts_map_miss_interval_ = 0;
        sparse_dropped_interval_ = 0;
        reconnects_interval_ = 0;
        w_d2h_bytes_ = 0;
        w_send_buf_full_retry_ = 0;
        w_send_buf_full_wait_ms_ = 0.0;
        w_send_error_ = 0;
        w_get_error_ = 0;
        w_get_empty_ = 0;
        w_display_skip_ = 0;
        w_errors_ = 0;
        inflight_max_ = (int)pending_.size();
        last_summary_rel_ = now;
    }

    void maybe_summary_locked(double now) {
        if (mode_ == OFF) return;
        if (now - last_summary_rel_ < interval_ms_) return;
        emit_summary_locked(now);
    }
};

DecodeTrace::DecodeTrace(std::unique_ptr<Impl> impl) : impl_(std::move(impl)) {}
DecodeTrace::~DecodeTrace() = default;

std::unique_ptr<DecodeTrace> DecodeTrace::create_from_env() {
    std::unique_ptr<Impl> impl(new Impl());
    if (!impl->enabled()) return nullptr;
    return std::unique_ptr<DecodeTrace>(new DecodeTrace(std::move(impl)));
}

void DecodeTrace::set_context(const DecodeLogContext& c) { impl_->set_context(c); }
void DecodeTrace::on_stream_reset() { impl_->on_stream_reset(); }
void DecodeTrace::note_reconnect() { impl_->note_reconnect(); }
void DecodeTrace::note_error(const std::string& reason) { impl_->note_error(reason); }
void DecodeTrace::begin_read_frame() { impl_->begin_read_frame(); }
double DecodeTrace::now_rel() const { return impl_->now_rel(); }

void DecodeTrace::on_video_packet(int64_t pts, int64_t dts, int pkt_size, bool key,
                                  double demux_wait_ms, double tb_sec, bool live) {
    impl_->on_video_packet(pts, dts, pkt_size, key, demux_wait_ms, tb_sec, live);
}
void DecodeTrace::on_sparse_drop() { impl_->on_sparse_drop(); }
void DecodeTrace::on_send_eagain() { impl_->on_send_eagain(); }
void DecodeTrace::on_packet_sent(int64_t pts) { impl_->on_packet_sent(pts); }
void DecodeTrace::on_frame_received(int64_t frame_pts, int pict_type, bool key,
                                    double tb_sec, bool live,
                                    const DecodeLogVdecTiming* vdec) {
    impl_->on_frame_received(frame_pts, pict_type, key, tb_sec, live, vdec);
}
void DecodeTrace::frame_done(const DecodeFrameExtra& extra) { impl_->frame_done(extra); }
void DecodeTrace::consumer(int seq_gap, double wait_ms, double slot_age_ms) {
    impl_->consumer(seq_gap, wait_ms, slot_age_ms);
}
