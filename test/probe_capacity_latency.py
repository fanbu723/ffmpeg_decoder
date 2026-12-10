#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
2fps 容量 + 延迟阶梯探针
========================
目标：在 target_fps=2 取帧下，找“延迟仍 <= 3s（希望 <=2s）”的最大并发路数。

做法：
  - 每级开 N 路（3 个 URL 轮询），全部 target_fps=2，后台持续取帧；
  - 选前 --ocr-streams 路做水印识别（右上角 HH:MM:SS.mmm），算端到端延迟；
  - 预热后统计窗口内：每路实际交付 fps、硬解数、延迟 p50/p95/max、内存/fd；
  - 硬解数不全、交付 fps < --min-fps、或延迟 p95 超阈值即判该级不达标。

用法（容器内）：
  export PYTHONPATH=/app/libs:/home/nvidia/dongfan/jetson_decoder_probe/py312
  export LD_LIBRARY_PATH=/app/ffmpeg/lib:/app/libs:/usr/local/cuda-12.6/lib64:/usr/lib/aarch64-linux-gnu/nvidia
  python3 probe_capacity_latency.py \
      --urls rtsp://.../0000,rtsp://.../0001,rtsp://.../0002 \
      --levels 8,16,24,28,32 --target-fps 2 --latency-max-ms 3000
"""

import argparse
import itertools
import os
import re
import resource
import sys
import threading
import time

import cv2
import py_jetson_decoder
from rapidocr_onnxruntime import RapidOCR

ROI_Y0, ROI_Y1 = 0, 44
ROI_X0, ROI_X1 = 1730, 1920
UPSCALE = 2
TS_RE = re.compile(r"(\d{1,2})[:\.,](\d{2})[:\.,](\d{2})[.\.,](\d{1,3})")


def ensure_nofile(target=65536):
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    want = target if (hard == resource.RLIM_INFINITY or hard < 0) else min(target, hard)
    if soft < want:
        try:
            resource.setrlimit(resource.RLIMIT_NOFILE, (want, hard))
        except Exception:
            pass
    return resource.getrlimit(resource.RLIMIT_NOFILE)


def fd_count():
    try:
        return len(os.listdir("/proc/self/fd"))
    except Exception:
        return -1


def meminfo():
    out = {}
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                k, v = line.split(":", 1)
                out[k] = int(v.split()[0]) / 1024.0
    except Exception:
        pass
    return out


def rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) / 1024.0
    except Exception:
        pass
    return 0.0


def parse_hms(text):
    if not text:
        return None
    t = re.sub(r"\s+", "", text)
    t = t.replace("O", "0").replace("o", "0")
    t = t.replace("l", "1").replace("I", "1").replace("|", "1")
    m = TS_RE.search(t)
    if not m:
        return None
    h, mi, s, frac = m.groups()
    h, mi, s = int(h), int(mi), int(s)
    ms = int(frac.ljust(3, "0")[:3])
    if h > 23 or mi > 59 or s > 59:
        return None
    return h * 3600 + mi * 60 + s + ms / 1000.0


class Stream(threading.Thread):
    """一路：持续 decode_frame（target_fps 节流），可选做水印识别。"""

    def __init__(self, idx, url, target_fps, do_ocr, ocr_interval,
                 ocr, ocr_lock, stop_evt, decode_mode=-1):
        super().__init__(daemon=True)
        self.idx = idx
        self.url = url
        self.target_fps = target_fps
        self.decode_mode = decode_mode
        self.do_ocr = do_ocr
        self.ocr_interval = ocr_interval
        self.ocr = ocr
        self.ocr_lock = ocr_lock
        self.stop = stop_evt
        self.decoder = None
        self.opened = False
        self.hw = None
        self.name = ""
        self.frames = 0
        self.errors = 0
        self.lat = []          # 本次测量窗口内的延迟(ms)
        self.ocr_fail = 0
        self.err_text = ""
        self._last_ocr = 0.0
        self._start()

    def _start(self):
        self._th = threading.Thread(target=self._run, daemon=True)
        self._th.start()

    def _run(self):
        try:
            self.decoder = py_jetson_decoder.RtspDecoder(
                self.url, 0, 50, float(self.target_fps), 0, 0,
                decode_mode=self.decode_mode)
            self.hw = bool(self.decoder.used_hw())
            self.name = self.decoder.decoder_name()
            self.opened = True
        except Exception as exc:  # noqa: BLE001
            self.errors += 1
            self.err_text = str(exc)[:100]
            return
        try:
            while not self.stop.is_set():
                frame = self.decoder.decode_frame()
                now = time.time()
                if frame is None:
                    time.sleep(0.02)
                    continue
                self.frames += 1
                if not (self.do_ocr and now - self._last_ocr >= self.ocr_interval):
                    continue
                self._last_ocr = now
                roi = frame[ROI_Y0:ROI_Y1, ROI_X0:ROI_X1]
                roi = cv2.resize(roi, None, fx=UPSCALE, fy=UPSCALE,
                                 interpolation=cv2.INTER_CUBIC)
                with self.ocr_lock:
                    res, _ = self.ocr(roi)
                text = res[0][1] if res else ""
                osd = parse_hms(text)
                if osd is None:
                    self.ocr_fail += 1
                    continue
                lt = time.localtime(now)
                sod = (lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec
                       + (now - int(now)))
                lat = sod - osd
                if lat > 43200:
                    lat -= 86400
                elif lat < -43200:
                    lat += 86400
                self.lat.append(lat * 1000.0)
        except Exception as exc:  # noqa: BLE001
            self.errors += 1
            self.err_text = str(exc)[:100]
        finally:
            if self.decoder is not None:
                try:
                    self.decoder.release()
                except Exception:
                    pass

    def join(self, timeout=10.0):
        self._th.join(timeout)


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = max(0, min(len(s) - 1, int(round(p / 100.0 * (len(s) - 1)))))
    return s[k]


def robust(vals, thr=400.0):
    if not vals:
        return []
    med = pct(vals, 50)
    return [v for v in vals if abs(v - med) <= thr]


def pick_ocr_indices(n, k):
    """在 n 路中均匀选 k 路做 OCR（覆盖不同 URL）。k<0 = 不做 OCR。"""
    if k < 0:
        return set()
    if k == 0 or k >= n:
        return set(range(n))
    step = n / float(k)
    return {min(n - 1, int(i * step)) for i in range(k)}


def run_level(urls, n, args, ocr, ocr_lock):
    stop = threading.Event()
    streams = []
    ocr_idx = pick_ocr_indices(n, args.ocr_streams)
    mem0 = meminfo().get("MemAvailable", 0)
    t_open0 = time.time()
    for i in range(n):
        streams.append(Stream(i, urls[i % len(urls)], args.target_fps,
                              i in ocr_idx, args.ocr_interval,
                              ocr, ocr_lock, stop, args.decode_mode))
        if args.stagger_ms:
            time.sleep(args.stagger_ms / 1000.0)

    deadline = time.time() + 30.0
    while time.time() < deadline and not all(s.opened or s.errors for s in streams):
        time.sleep(0.1)

    opened = sum(1 for s in streams if s.opened)
    hw = sum(1 for s in streams if s.hw)
    sw = sum(1 for s in streams if s.opened and not s.hw)
    failed = n - opened
    mem_open = meminfo()
    fd_open = fd_count()
    open_sec = time.time() - t_open0

    time.sleep(max(0.0, args.warmup))
    base = [s.frames for s in streams]
    for s in streams:
        s.lat = []          # 只统计测量窗口
    t0 = time.time()
    time.sleep(max(1.0, args.measure))
    dt = time.time() - t0
    fps = [(s.frames - b) / dt for s, b in zip(streams, base)]
    per = []
    for s in streams:
        if not s.do_ocr:
            continue
        kept = robust(s.lat, args.outlier_ms)
        if kept:
            per.append((s.idx, pct(kept, 50), pct(kept, 95), max(kept),
                        len(kept), len(s.lat) - len(kept)))
    ocr_fail = sum(s.ocr_fail for s in streams)
    errs = sum(s.errors for s in streams)

    stop.set()
    for s in streams:
        if s.decoder is not None:
            try:
                s.decoder.release()
            except Exception:
                pass
    for s in streams:
        s.join(3.0)

    fps_med = sorted(fps)[len(fps) // 2] if fps else 0.0
    fps_min = min(fps) if fps else 0.0

    # 按路判定：所有抽样路的 p95 都必须 <= 阈值
    p95_worst = max((p[2] for p in per), default=0.0)
    p50_worst = max((p[1] for p in per), default=0.0)
    ok = (opened == n and hw == n and fps_min >= args.min_fps
          and per and p95_worst <= args.latency_max_ms)
    tag = "OK" if ok else (
        "延迟超标" if (per and p95_worst > args.latency_max_ms) else
        "交付不足" if hw == n else "硬解不足")

    print(f"[N={n:>2}] 硬解={hw}/{n} 软解={sw} 失败={failed} 打开={open_sec:.1f}s "
          f"内存={mem_open.get('MemAvailable', 0):.0f}MB"
          f"(开流-{mem0 - mem_open.get('MemAvailable', 0):.0f}) "
          f"fd={fd_open} 出帧中位={fps_med:.2f} min={fps_min:.2f} | "
          f"延迟最差路 p50={p50_worst:.0f} p95={p95_worst:.0f}ms "
          f"OCR失败={ocr_fail} => {tag}", flush=True)
    for idx, p50, p95, mx, nk, drop in per:
        print(f"     路#{idx:<2} p50={p50:6.0f} p95={p95:6.0f} max={mx:6.0f}ms "
              f"n={nk} 丢弃={drop}", flush=True)
    if failed:
        for s in streams:
            if not s.opened:
                print(f"     失败样例[w{s.idx}]: {s.err_text}")
                break
    if errs:
        print(f"     运行期异常 {errs} 次")

    time.sleep(args.cool_down)
    return ok, (p50_worst, p95_worst)


def main():
    ap = argparse.ArgumentParser(description="2fps 容量+延迟阶梯探针")
    ap.add_argument("--urls", required=True, help="逗号分隔的 RTSP URL（轮询复用）")
    ap.add_argument("--levels", default="8,16,24,28,32",
                    help="逐级并发路数，逗号分隔")
    ap.add_argument("--target-fps", type=float, default=2.0)
    ap.add_argument("--warmup", type=float, default=12.0)
    ap.add_argument("--measure", type=float, default=30.0)
    ap.add_argument("--min-fps", type=float, default=1.5,
                    help="每路最低交付帧率（target 2fps，默认 1.5）")
    ap.add_argument("--latency-max-ms", type=float, default=3000.0,
                    help="延迟 p95 阈值（默认 3000ms，按需求）")
    ap.add_argument("--ocr-streams", type=int, default=6,
                    help="参与水印识别的路数（0=全部）")
    ap.add_argument("--ocr-interval", type=float, default=1.0,
                    help="每路水印识别间隔秒（默认 1）")
    ap.add_argument("--outlier-ms", type=float, default=400.0,
                    help="统计时剔除偏离中位数超过该值的样本（防 OCR 误读）")
    ap.add_argument("--stagger-ms", type=int, default=60)
    ap.add_argument("--cool-down", type=float, default=5.0)
    ap.add_argument("--stop-on-fail", action="store_true")
    ap.add_argument("--min-free-mb", type=float, default=500.0)
    ap.add_argument("--decode-mode", type=int, default=-1,
                    help="解码帧型：0=全解 1=仅I/P 2=仅关键帧(稀疏，解复用层丢包)；"
                         "-1=默认。低频取帧建议 2，解码量降到约 1/GOP")
    args = ap.parse_args()

    urls = [u.strip() for u in args.urls.split(",") if u.strip()]
    levels = [int(x) for x in args.levels.split(",") if x.strip()]
    soft, hard = ensure_nofile()
    print(f"nofile soft/hard={soft}/{hard}")
    print(f"URL 池={len(urls)} 条, target_fps={args.target_fps}, "
          f"decode_mode={args.decode_mode}, "
          f"延迟阈值 p95<={args.latency_max_ms:.0f}ms, "
          f"模块={py_jetson_decoder.__file__}", flush=True)
    print(f"预热={args.warmup}s 测量={args.measure}s 每级")

    ocr = RapidOCR(det_limit_side_len=736, det_limit_type="max",
                   intra_op_num_threads=2)
    ocr_lock = threading.Lock()

    last_ok = 0
    for n in levels:
        free = meminfo().get("MemAvailable", 0)
        if free < args.min_free_mb:
            print(f"--> 可用内存仅 {free:.0f}MB < {args.min_free_mb:.0f}MB，停止")
            break
        if args.ocr_streams == 0:
            args.ocr_streams = n   # 0 = 全部；负数 = 关闭 OCR
        ok, _ = run_level(urls, n, args, ocr, ocr_lock)
        if ok:
            last_ok = n
        elif args.stop_on_fail:
            print(f"--> N={n} 不达标，停止")
            break

    print(f"\n结论：满足 target_fps={args.target_fps} 且延迟 p95<={args.latency_max_ms:.0f}ms "
          f"的最大并发 = {last_ok}")


if __name__ == "__main__":
    main()
