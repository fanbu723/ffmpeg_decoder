// test_device_callback.cpp — OPT-114b 设备侧帧回调回归 harness
//
// 用法：test_device_callback <input.mp4>
// 退出码：0=通过；1=失败；77=当前环境未走硬解（调用方 skip）。
// 由 test/test_device_callback.py 编译并驱动。
#include "decoder.h"

#include <atomic>
#include <cstdio>
#include <string>

int main(int argc, char** argv) {
    if (argc < 2) {
        fprintf(stderr, "usage: %s <input>\n", argv[0]);
        return 2;
    }
    std::atomic<int> calls{0};
    std::atomic<int> bad{0};
    std::atomic<int64_t> last_pts{0};

    VideoDecoder dec;
    dec.set_decoder_choice(DecoderChoice::Auto);
    dec.set_device_frame_callback([&](const DeviceFrameView& v) {
        calls.fetch_add(1);
        const size_t expect_y = static_cast<size_t>(v.width_stride) *
                                static_cast<size_t>(v.height_stride);
        const bool ok_meta = v.y_plane != nullptr && v.uv_plane != nullptr &&
                             v.width > 0 && v.height > 0 &&
                             v.width_stride >= v.width &&
                             v.height_stride >= v.height &&
                             v.y_bytes == expect_y && v.uv_bytes == expect_y / 2 &&
                             static_cast<const uint8_t*>(v.uv_plane) ==
                                 static_cast<const uint8_t*>(v.y_plane) + v.y_bytes &&
                             v.device_id >= 0 && v.channel_id >= 0;
        if (!ok_meta) bad.fetch_add(1);
        if (v.pts > last_pts.load()) last_pts.store(v.pts);
    });

    std::string err;
    if (!dec.open(argv[1], &err)) {
        fprintf(stderr, "open failed: %s\n", err.c_str());
        return 1;
    }
    if (!dec.used_hw() || !dec.device_frame_callback_active()) {
        fprintf(stderr, "SKIP no hw/callback active\n");
        dec.close();
        return 77;
    }

    int frames = 0, meta_frames = 0, r = 0;
    while ((r = dec.read_frame()) == 1) {
        ++frames;
        const AVFrame* f = dec.frame();
        if (f && f->format == AV_PIX_FMT_NONE && f->data[0] == nullptr &&
            f->width > 0 && f->height > 0 && f->pts >= 0) {
            ++meta_frames;
        }
        dec.trace_frame_done(DecodeFrameExtra{});
        av_frame_unref(dec.frame());
    }
    dec.close();

    printf("RESULT frames=%d meta=%d calls=%d bad=%d last_pts=%lld\n",
           frames, meta_frames, calls.load(), bad.load(),
           static_cast<long long>(last_pts.load()));
    if (r != 0) {
        fprintf(stderr, "read_frame ended with %d\n", r);
        return 1;
    }
    if (frames <= 0 || meta_frames != frames || calls.load() != frames ||
        bad.load() != 0) {
        return 1;
    }
    return 0;
}
