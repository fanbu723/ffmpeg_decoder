#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""精简验证：decode_mode=2 + 自动 sparse_tail（不给 tail）时，不同 GOP 流是否都 >= 目标 fps。
不依赖 cv2/rapidocr，只统计出帧率与硬解。用法：
  python3 probe_auto_tail.py --target-fps 2 --duration 20 \
    url0 url1 url2 ...
"""
import argparse
import threading
import time

import py_jetson_decoder


def main():
    ap = argparse.ArgumentParser()
    ap.add_argument("--target-fps", type=float, default=2.0)
    ap.add_argument("--duration", type=float, default=20.0)
    ap.add_argument("--warmup", type=float, default=6.0)
    ap.add_argument("urls", nargs="+")
    a = ap.parse_args()

    print("module:", py_jetson_decoder.__file__, flush=True)
    decs, res = [], []
    for i, u in enumerate(a.urls):
        tag = u.split("@")[-1]
        # decode_mode=2, sparse_tail=-1(默认自动)。不传 sparse_tail，验证“免填”。
        d = py_jetson_decoder.RtspDecoder(u, 0, 50, float(a.target_fps), 0, 0,
                                          decode_mode=2)
        decs.append((i, tag, d, bool(d.used_hw()), d.decoder_name()))
        res.append([0])
    stop = threading.Event()

    def run(k):
        d = decs[k][2]
        while not stop.is_set():
            f = d.decode_frame()
            if f is None:
                time.sleep(0.01)
                continue
            res[k][0] += 1

    ths = [threading.Thread(target=run, args=(k,), daemon=True) for k in range(len(decs))]
    for t in ths:
        t.start()
    time.sleep(a.warmup)
    base = [r[0] for r in res]
    t0 = time.time()
    time.sleep(a.duration)
    dt = time.time() - t0
    stop.set()
    for t in ths:
        t.join(5.0)
    print(f"测量 {dt:.1f}s（预热 {a.warmup}s 后）", flush=True)
    ok = 0
    for k, (i, tag, d, hw, name) in enumerate(decs):
        fps = (res[k][0] - base[k]) / dt
        flag = "OK" if fps >= a.target_fps * 0.85 and hw else "LOW"
        ok += 1 if flag == "OK" else 0
        print(f"  [{flag}] {tag} hw={hw} {name} fps={fps:.2f}", flush=True)
        try:
            d.release()
        except Exception:
            pass
    print(f"达标 {ok}/{len(decs)}（自动 sparse_tail，未手工填 tail）", flush=True)


if __name__ == "__main__":
    main()
