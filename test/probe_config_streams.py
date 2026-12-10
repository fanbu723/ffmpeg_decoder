#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
用 Config.yaml 的真实流跑并发测试（OCR 与解码解耦）
====================================================
每个 worker 有两个线程：
  - decode 线程：高速循环 decode_frame()，统计真实交付 fps（不受 OCR 影响）
  - ocr 线程（可选）：每隔 ocr_interval 取“最新帧”做 OSD 识别，算延迟
两者通过“最新帧槽 + 锁”解耦，避免 OCR 串行锁把 decode 轮询阻塞（旧版踩过：
同一线程做 OCR 会让该路 fps 假性掉到 0.2）。

- 输入 URL 可带 `|tail` 后缀（稀疏解码在关键帧后额外解的 P 帧数）。
- 路数不足 --n 时随机抽补（单 URL 最多 2 会话）。
- OSD ROI：192.168.2.32 在左上；其余在右上。时间戳只到秒。

用法（容器内）：
  export PYTHONPATH=/app/libs:/home/nvidia/dongfan/jetson_decoder_probe/py312_cfg
  export LD_LIBRARY_PATH=/app/ffmpeg/lib:/app/libs:/usr/local/cuda-12.6/lib64:/usr/lib/aarch64-linux-gnu/nvidia
  python3 probe_config_streams.py --urls "url1|4,url2|2" --n 16 --duration 300
"""

import argparse
import os
import random
import re
import resource
import statistics
import threading
import time

import cv2
import numpy as np
import py_jetson_decoder
from rapidocr_onnxruntime import RapidOCR

ROI_LEFT = (0, 0, 900, 90)
ROI_RIGHT = (1100, 0, 1920, 90)
ROI_TOP = (0, 0, 1920, 120)   # 全宽顶部：不同摄像头 OSD 位置/格式不一，统一扫顶部
UPSCALE = 2
TS_RE = re.compile(r"(\d{1,2})[:：](\d{2})[:：](\d{2})(?:[.,](\d{1,3}))?")


def parse_sod(text):
    if not text:
        return None
    t = re.sub(r"\s+", "", text)
    t = t.replace("O", "0").replace("o", "0")
    t = t.replace("l", "1").replace("I", "1").replace("|", "1")
    m = None
    for mm in TS_RE.finditer(t):
        m = mm
    if not m:
        return None
    h, mi, s, frac = m.groups()
    h, mi, s = int(h), int(mi), int(s)
    ms = int((frac or "0").ljust(3, "0")[:3])
    if h > 23 or mi > 59 or s > 59:
        return None
    return h * 3600 + mi * 60 + s + ms / 1000.0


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


def mem_avail_mb():
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                if line.startswith("MemAvailable:"):
                    return int(line.split()[1]) / 1024.0
    except Exception:
        pass
    return 0.0


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = max(0, min(len(s) - 1, int(round(p / 100.0 * (len(s) - 1)))))
    return s[k]


def rolling_robust(vals, thr, win=15):
    kept, hist = [], []
    for v in vals:
        base = statistics.median(hist[-win:]) if hist else v
        if abs(v - base) <= thr:
            kept.append(v)
        hist.append(v)
    return kept


def fmt(vals, thr):
    if not vals:
        return "无样本"
    kept = rolling_robust(vals, thr)
    if not kept:
        return f"无有效样本({len(vals)})"
    return (f"n={len(kept)} 丢弃={len(vals)-len(kept)} "
            f"均={sum(kept)/len(kept):.0f} p50={pct(kept,50):.0f} "
            f"p95={pct(kept,95):.0f} max={max(kept):.0f}ms")


class Worker:
    def __init__(self, name, url, tail, target_fps, do_ocr, ocr_interval,
                 ocr, ocr_lock, stop, errors):
        self.name = name
        self.url = url
        self.tail = tail
        self.target_fps = target_fps
        self.do_ocr = do_ocr
        self.ocr_interval = max(0.0, ocr_interval)
        self.ocr = ocr
        self.ocr_lock = ocr_lock
        self.stop = stop
        self.errors = errors
        self.decoder = None
        self.hw = None
        self.decoder_name = ""
        self.frames = 0
        self.lat = []
        self.ocr_fail = 0
        self._roi = ROI_TOP  # 全宽顶部区域，兼容左右/长短两种 OSD 格式
        # 最新帧槽（decode 写、ocr 读）
        self._frame = None
        self._frame_lock = threading.Lock()
        self._frame_seq = 0
        self._dth = threading.Thread(target=self._decode_loop, daemon=True)
        self._oth = None

    def start(self):
        self._dth.start()
        if self.do_ocr:
            self._oth = threading.Thread(target=self._ocr_loop, daemon=True)
            self._oth.start()

    def join(self, t=10.0):
        self._dth.join(t)
        if self._oth:
            self._oth.join(t)

    def _open(self):
        self.decoder = py_jetson_decoder.RtspDecoder(
            self.url, 0, 50, float(self.target_fps), 0, 0,
            decode_mode=2, sparse_tail=self.tail)
        self.hw = bool(self.decoder.used_hw())
        self.decoder_name = self.decoder.decoder_name()

    def _decode_loop(self):
        try:
            self._open()
        except Exception as exc:  # noqa: BLE001
            self.errors.append(f"{self.name} open: {exc}")
            return
        try:
            while not self.stop.is_set():
                frame = self.decoder.decode_frame()
                if frame is None:
                    time.sleep(0.01)
                    continue
                self.frames += 1
                with self._frame_lock:
                    self._frame = frame
                    self._frame_seq += 1
        except Exception as exc:  # noqa: BLE001
            self.errors.append(f"{self.name} decode: {exc}")
        finally:
            if self.decoder is not None:
                try:
                    self.decoder.release()
                except Exception:
                    pass

    def _ocr_loop(self):
        last_seq = 0
        while not self.stop.is_set():
            time.sleep(0.02)
            with self._frame_lock:
                frame = self._frame
                seq = self._frame_seq
            if frame is None or seq == last_seq:
                continue
            if self.ocr_interval > 0 and (time.time() - getattr(self, "_last_ocr", 0)) < self.ocr_interval:
                continue
            self._last_ocr = time.time()
            last_seq = seq
            now = time.time()
            x0, y0, x1, y1 = self._roi
            roi = frame[y0:y1, x0:x1]
            roi = cv2.resize(roi, None, fx=UPSCALE, fy=UPSCALE,
                             interpolation=cv2.INTER_CUBIC)
            try:
                with self.ocr_lock:
                    res, _ = self.ocr(roi)
            except Exception:  # noqa: BLE001
                continue
            text = " ".join(r[1] for r in res) if res else ""
            osd = parse_sod(text)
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


def main():
    ap = argparse.ArgumentParser(description="Config.yaml 真实流并发测试（OCR 解耦）")
    ap.add_argument("--urls", required=True,
                    help="逗号分隔，URL 可带 |tail 后缀")
    ap.add_argument("--n", type=int, default=16, help="总并发路数（不足随机抽补）")
    ap.add_argument("--duration", type=float, default=300.0)
    ap.add_argument("--target-fps", type=float, default=2.0)
    ap.add_argument("--report-every", type=float, default=60.0)
    ap.add_argument("--ocr-streams", type=int, default=4,
                    help="参与 OSD 识别的路数（0=全部，-1=关闭）；建议少量")
    ap.add_argument("--ocr-interval", type=float, default=2.0)
    ap.add_argument("--outlier-ms", type=float, default=2500.0)
    ap.add_argument("--seed", type=int, default=None)
    args = ap.parse_args()

    pool = []
    for item in args.urls.split(","):
        item = item.strip()
        if not item:
            continue
        if "|" in item:
            u, t = item.rsplit("|", 1)
            pool.append((u.strip(), int(t)))
        else:
            pool.append((item, -1))   # 默认自动（按 GOP×target_fps 算 tail）
    if not pool:
        raise SystemExit("--urls 为空")

    rnd = random.Random(args.seed)
    unique = list(dict.fromkeys(pool))
    if args.n <= len(unique):
        sessions = rnd.sample(unique, args.n)
    else:
        sessions = list(unique)
        extra = args.n - len(sessions)
        second = list(unique)
        rnd.shuffle(second)
        sessions += second[:extra]
        while len(sessions) < args.n:
            sessions.append(rnd.choice(unique))
    rnd.shuffle(sessions)

    ensure_nofile()
    print(f"模块={py_jetson_decoder.__file__}", flush=True)
    print(f"唯一流={len(unique)}，目标并发={args.n}，时长={args.duration:.0f}s，tcp/2fps/sparse，"
          f"ocr_streams={args.ocr_streams}", flush=True)
    for i, (u, t) in enumerate(sessions):
        print(f"  ch{i:02d} tail={t} {re.sub(r'^.*@', '', u)}", flush=True)

    n_ocr = len(sessions) if args.ocr_streams == 0 else args.ocr_streams
    if n_ocr < 0:
        ocr_idx = set()
    else:
        step = len(sessions) / float(max(1, n_ocr))
        ocr_idx = {min(len(sessions) - 1, int(i * step)) for i in range(n_ocr)}

    ocr = RapidOCR(det_limit_side_len=736, det_limit_type="max",
                   intra_op_num_threads=2)
    ocr_lock = threading.Lock()
    stop = threading.Event()
    errors = []
    mem0 = mem_avail_mb()

    workers = [Worker(f"ch{i}", u, t, args.target_fps, i in ocr_idx,
                      args.ocr_interval, ocr, ocr_lock, stop, errors)
               for i, (u, t) in enumerate(sessions)]
    t0 = time.time()
    for w in workers:
        w.start()
        time.sleep(0.06)

    last_report = t0
    base = None
    while time.time() - t0 < args.duration:
        time.sleep(1.0)
        if base is None and time.time() - t0 >= 15.0:
            base = [w.frames for w in workers]
        if time.time() - last_report >= args.report_every:
            last_report = time.time()
            el = last_report - t0
            fps = [(w.frames - b) / max(1e-6, el - 15.0)
                   for w, b in zip(workers, base)] if base else [w.frames / el for w in workers]
            print(f"\n[{el:6.0f}s] 可用内存={mem_avail_mb():.0f}MB "
                  f"(开流以来 {mem0 - mem_avail_mb():+.0f}MB) fd={fd_count()} | "
                  f"fps 中位={pct(fps,50):.2f} min={min(fps):.2f} max={max(fps):.2f}", flush=True)
            for w in workers:
                if not w.do_ocr:
                    continue
                i = workers.index(w)
                f = fps[i] if base else w.frames / el
                print(f"  {w.name} fps={f:.2f} | {fmt(w.lat, args.outlier_ms)} "
                      f"OCR失败={w.ocr_fail}", flush=True)

    stop.set()
    for w in workers:
        w.join(10.0)
    el = time.time() - t0

    print(f"\n===== 汇总（运行 {el:.0f}s）=====", flush=True)
    fps_list = []
    for w in workers:
        i = workers.index(w)
        fps = (w.frames - base[i]) / max(1e-6, el - 15.0) if base else w.frames / el
        fps_list.append(fps)
        print(f"{w.name} {w.decoder_name or '?'} tail={w.tail} fps={fps:.2f} "
              f"frames={w.frames}"
              + (f" | {fmt(w.lat, args.outlier_ms)} OCR失败={w.ocr_fail}" if w.do_ocr else ""),
              flush=True)
    if fps_list:
        low = [f for f in fps_list if f < args.target_fps * 0.85]
        print(f"\nfps: 中位={pct(fps_list,50):.2f} 最小={min(fps_list):.2f} "
              f"最大={max(fps_list):.2f} | 低于{args.target_fps*0.85:.1f}fps的路数={len(low)}/{len(fps_list)}",
              flush=True)
    if errors:
        print(f"运行期异常 {len(errors)} 次，前 5 条：", flush=True)
        for e in errors[:5]:
            print("  ", e, flush=True)


if __name__ == "__main__":
    main()
