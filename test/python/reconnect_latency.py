#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
15 路反复拉流 + 解码延迟压测
=========================================================
* 按 --streams 路并发解码（多个 URL 轮询分配，例如 3 路 URL × 5 = 15 路）
* 每 --reconnect-every 秒强制重建 --reconnect-batch 路解码器，模拟“反复拉流”
* 统计每路：帧数/实际 fps、decode_frame 取帧等待（≈帧间隔/解码节拍）、
  重连耗时、重建后首帧延迟、错误数；以及全程 RSS
* 运行 --runtime 秒后输出汇总

说明
----
decode_frame() 返回后台线程解码的最新帧，其等待时间反映“拿到下一帧需要多久”：
  - ≈ 1/fps：解码节拍正常
  - 明显大于 1/fps 或持续增长：硬解吞吐不足/积压
真正的端到端延迟（画面时钟 vs 本机时间）需要看画面 OSD；本脚本给的是
解码侧节拍与重连延迟。

用法
----
python3 test/python/reconnect_latency.py \
  --urls rtsp://192.168.6.20:8556/nfr265/0000,rtsp://192.168.6.20:8556/nfr265/0001,rtsp://192.168.6.20:8556/nfr265/0002 \
  --streams 15 --runtime 300 --reconnect-every 30 --reconnect-batch 5 --decoder hw
"""

import argparse
import os
import random
import statistics
import sys
import threading
import time

BASE = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
for p in (os.path.join(BASE, "build"), BASE):
    if p not in sys.path:
        sys.path.insert(0, p)

try:
    import numpy as np
except Exception:  # noqa: BLE001
    np = None

import py_sophon_decoder  # noqa: E402


def rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) / 1024.0
    except Exception:  # noqa: BLE001
        pass
    return 0.0


def pct(vals, q):
    if not vals:
        return 0.0
    if np is not None:
        return float(np.percentile(vals, q))
    s = sorted(vals)
    k = max(0, min(len(s) - 1, int(round(q / 100.0 * (len(s) - 1)))))
    return float(s[k])


class Worker:
    def __init__(self, idx, url, stop_evt, decoder, target_fps):
        self.idx = idx
        self.url = url
        self.stop = stop_evt
        self.decoder_choice = decoder
        self.target_fps = target_fps

        self.dec = None
        self.used_hw = False
        self.name = ""
        self.frames = 0
        self.none_count = 0
        self.errors = 0
        self.reopens = 0
        self.last_error = ""
        self.waits = []          # decode_frame 等待（秒）
        self.open_costs = []     # 打开/重建耗时（秒）
        self.first_costs = []    # 重建后首帧等待（秒）
        self._need_reopen = False
        self._lock = threading.Lock()
        self._th = threading.Thread(target=self._run, daemon=True)

    def start(self):
        self._th.start()

    def join(self, timeout=None):
        self._th.join(timeout)

    def force_reconnect(self):
        with self._lock:
            self._need_reopen = True

    def _consume_reopen(self):
        with self._lock:
            if self._need_reopen:
                self._need_reopen = False
                return True
            return False

    def _release(self):
        if self.dec is not None:
            try:
                self.dec.release()
            except Exception:  # noqa: BLE001
                pass
            self.dec = None

    def _open(self):
        t0 = time.monotonic()
        d = py_sophon_decoder.RtspDecoder(
            self.url, 0, 50, float(self.target_fps), 0, 0)
        self.open_costs.append(time.monotonic() - t0)
        self.dec = d
        self.used_hw = d.used_hw()
        self.name = d.decoder_name()
        self.reopens += 1
        # 重建后首帧延迟
        t1 = time.monotonic()
        f = d.decode_frame()
        self.first_costs.append(time.monotonic() - t1)
        if f is not None:
            self.frames += 1

    def _run(self):
        backoff = 1.0
        while not self.stop.is_set():
            if self._consume_reopen():
                self._release()
            try:
                if self.dec is None:
                    self._open()
                    backoff = 1.0
                t = time.monotonic()
                f = self.dec.decode_frame()
                dt = time.monotonic() - t
                if f is None:
                    self.none_count += 1
                    time.sleep(0.01)
                    continue
                self.frames += 1
                self.waits.append(dt)
            except RuntimeError as e:  # 重连预算耗尽
                self.errors += 1
                self.last_error = str(e)
                self._release()
                self.stop.wait(min(backoff, 5.0))
                backoff = min(backoff * 2, 10.0)
            except Exception as e:  # noqa: BLE001
                self.errors += 1
                self.last_error = str(e)[:120]
                self._release()
                self.stop.wait(min(backoff, 5.0))
                backoff = min(backoff * 2, 10.0)

    def snapshot(self):
        n = len(self.waits)
        return {
            "idx": self.idx,
            "url": self.url,
            "hw": self.used_hw,
            "name": self.name,
            "frames": self.frames,
            "none": self.none_count,
            "errors": self.errors,
            "reopens": self.reopens,
            "last_error": self.last_error,
            "p50": pct(self.waits, 50),
            "p95": pct(self.waits, 95),
            "max": max(self.waits) if self.waits else 0.0,
            "samples": n,
        }


def main():
    ap = argparse.ArgumentParser(description="多路反复拉流 + 解码延迟压测")
    ap.add_argument("--urls", default=None, help="逗号分隔的 RTSP URL")
    ap.add_argument("--urls-file", default=None, help="每行一个 RTSP URL")
    ap.add_argument("--streams", type=int, default=15, help="并发路数")
    ap.add_argument("--runtime", type=float, default=300.0, help="运行秒数")
    ap.add_argument("--target-fps", type=float, default=0.0,
                    help="传给模块的 target_fps；0=后台全速解码/转码")
    ap.add_argument("--decoder", default=os.environ.get("PY_VIDEODEC_DECODER", "hw"),
                    help="auto|hw|sw")
    ap.add_argument("--reconnect-every", type=float, default=30.0,
                    help="每 N 秒重建一批解码器（反复拉流）；0=关闭")
    ap.add_argument("--reconnect-batch", type=int, default=5,
                    help="每次重建的路数")
    ap.add_argument("--log-every", type=float, default=15.0)
    ap.add_argument("--rss-log", type=float, default=5.0)
    args = ap.parse_args()

    if args.urls:
        urls = [u.strip() for u in args.urls.split(",") if u.strip()]
    elif args.urls_file:
        with open(args.urls_file, encoding="utf-8") as f:
            urls = [l.strip() for l in f if l.strip()]
    else:
        ap.error("必须提供 --urls 或 --urls-file")
    if not urls:
        ap.error("URL 列表为空")

    os.environ["PY_VIDEODEC_DECODER"] = args.decoder
    os.environ.setdefault("PY_VIDEODEC_VERBOSE", "0")

    n = max(1, args.streams)
    stop = threading.Event()
    workers = [Worker(i, urls[i % len(urls)], stop, args.decoder, args.target_fps)
               for i in range(n)]
    print(f"[压测] 路数={n} urls={len(urls)} 运行={args.runtime:.0f}s "
          f"decoder={args.decoder} target_fps={args.target_fps} "
          f"重建=每{args.reconnect_every:.0f}s {args.reconnect_batch}路")
    print(f"[压测] py_sophon_decoder={py_sophon_decoder.__file__}")
    for w in workers:
        w.start()

    t_start = time.monotonic()
    t_last_log = t_start
    t_last_rss = t_start
    t_last_re = t_start
    base_rss = rss_mb()
    peak_rss = base_rss
    re_idx = 0
    last_frames = 0
    last_t = t_start
    try:
        while True:
            now = time.monotonic()
            if now - t_start >= args.runtime:
                break
            if args.reconnect_every > 0 and now - t_last_re >= args.reconnect_every:
                t_last_re = now
                batch = max(1, min(args.reconnect_batch, n))
                picks = random.sample(workers, batch)
                for w in picks:
                    w.force_reconnect()
                re_idx += batch
                print(f"[{now - t_start:6.0f}s] 注入重建 {batch} 路"
                      f"（累计 {re_idx} 次）", flush=True)
            if now - t_last_rss >= args.rss_log:
                t_last_rss = now
                peak_rss = max(peak_rss, rss_mb())
            if now - t_last_log >= args.log_every:
                snaps = [w.snapshot() for w in workers]
                total_frames = sum(s["frames"] for s in snaps)
                interval_fps = (total_frames - last_frames) / max(1e-6, now - last_t)
                last_frames, last_t = total_frames, now
                total_err = sum(s["errors"] for s in snaps)
                total_re = sum(s["reopens"] for s in snaps)
                all_p95 = [s["p95"] for s in snaps if s["samples"]]
                r = rss_mb()
                peak_rss = max(peak_rss, r)
                print(f"[{now - t_start:6.0f}s] 帧={total_frames} "
                      f"近段fps={interval_fps:.1f} 错误={total_err} 重建={total_re} "
                      f"各路p95max={max(all_p95) * 1000:.0f}ms RSS={r:.1f}MB", flush=True)
                t_last_log = now
            time.sleep(0.2)
    finally:
        stop.set()
        deadline = time.monotonic() + 8.0
        for w in workers:
            w.join(timeout=max(0.1, deadline - time.monotonic()))
        snaps = [w.snapshot() for w in workers]
        elapsed = time.monotonic() - t_start
        total_frames = sum(s["frames"] for s in snaps)
        total_err = sum(s["errors"] for s in snaps)
        total_re = sum(s["reopens"] for s in snaps)
        all_waits = []
        for w in workers:
            all_waits.extend(w.waits)
        all_open = [x for w in workers for x in w.open_costs]
        all_first = [x for w in workers for x in w.first_costs]
        print("=" * 78)
        print(f"[结果] 路数={n} 时长={elapsed:.0f}s 总帧={total_frames} "
              f"总fps={total_frames / max(1e-6, elapsed):.1f} "
              f"错误={total_err} 重建={total_re}")
        print(f"[延迟] decode_frame 等待(≈帧间隔): "
              f"p50={pct(all_waits,50)*1000:.1f}ms p95={pct(all_waits,95)*1000:.1f}ms "
              f"p99={pct(all_waits,99)*1000:.1f}ms max={max(all_waits)*1000 if all_waits else 0:.1f}ms "
              f"样本={len(all_waits)}")
        if all_open:
            print(f"[延迟] 打开/重建耗时: p50={pct(all_open,50)*1000:.1f}ms "
                  f"p95={pct(all_open,95)*1000:.1f}ms max={max(all_open)*1000:.1f}ms")
        if all_first:
            print(f"[延迟] 重建后首帧等待: p50={pct(all_first,50)*1000:.1f}ms "
                  f"p95={pct(all_first,95)*1000:.1f}ms max={max(all_first)*1000:.1f}ms")
        print(f"[内存] RSS 起点={base_rss:.1f}MB 结束={rss_mb():.1f}MB 峰值={peak_rss:.1f}MB")
        print("-" * 78)
        for s in snaps:
            tail = s["url"].rsplit("/", 1)[-1]
            print(f"  w{s['idx']:02d} {tail:>6} {'HW' if s['hw'] else 'SW'} "
                  f"{s['name']:<12} 帧={s['frames']:<6} fps={s['frames']/max(1e-6,elapsed):5.1f} "
                  f"p50={s['p50']*1000:6.1f}ms p95={s['p95']*1000:6.1f}ms "
                  f"重建={s['reopens']} 错误={s['errors']}"
                  + (f"  last={s['last_error'][:60]}" if s["last_error"] else ""))
        print("=" * 78)


if __name__ == "__main__":
    main()
