#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
10 分钟端到端延迟测试（3 路 RTSP 并发）
================================================
读画面右上角毫秒水印（HH:MM:SS.mmm，与推流机时钟同步），每次取帧时用
“本地接收时刻 - 水印时刻”得到端到端延迟。

用法（容器内）：
  export PYTHONPATH=/app/libs:/home/nvidia/dongfan/jetson_decoder_probe/py312
  export LD_LIBRARY_PATH=/app/ffmpeg/lib:/app/libs:/usr/local/cuda-12.6/lib64:/usr/lib/aarch64-linux-gnu/nvidia
  python3 probe_latency_10min.py \
      --urls rtsp://192.168.6.20:8556/nfr265/0000,rtsp://.../0001,rtsp://.../0002 \
      --duration 600 --csv logs/latency.csv

输出：每 60s 打印各路的 均/p5/p50/p95/max 延迟；结束打印总表和漂移
（最后 60 个样本均值 - 最初 60 个样本均值）。CSV 记录每个样本，便于后处理。

说明：解码不做帧率节流（target_fps=0），保证参与测量的帧足够新鲜；
采样频率由 RapidOCR（约 1s/次，串行）决定，每路约 3s 一个样本。
"""

import argparse
import csv
import os
import re
import statistics
import threading
import time

import cv2
import numpy as np
from rapidocr_onnxruntime import RapidOCR

import py_jetson_decoder

# 1080p 下右上角毫秒水印的区域（含少量边距）
ROI_Y0, ROI_Y1 = 0, 44
ROI_X0, ROI_X1 = 1730, 1920
UPSCALE = 2

TS_RE = re.compile(r"(\d{1,2})[:\.,](\d{2})[:\.,](\d{2})[.\.,](\d{1,3})")


def parse_hms(text):
    """'17:57:00.259' -> 秒（一天内）。容忍 OCR 插入的空格。不合法返回 None。"""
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
    frac = frac.ljust(3, "0")[:3]
    ms = int(frac)
    if h > 23 or mi > 59 or s > 59:
        return None
    return h * 3600 + mi * 60 + s + ms / 1000.0


class Recorder:
    """收集每路样本 + 线程安全的 CSV 写入。"""

    def __init__(self, csv_path):
        self.lock = threading.Lock()
        self.rows = []
        self.f = open(csv_path, "w", newline="", encoding="utf-8")
        self.w = csv.writer(self.f)
        self.w.writerow(["epoch", "local_time", "stream", "osd_text", "latency_ms"])

    def add(self, stream, epoch, osd_text, lat_ms):
        with self.lock:
            self.rows.append((stream, epoch, osd_text, lat_ms))
            self.w.writerow([f"{epoch:.3f}",
                             time.strftime("%H:%M:%S", time.localtime(epoch)),
                             stream, osd_text,
                             "" if lat_ms is None else f"{lat_ms:.1f}"])
            self.f.flush()

    def sample(self, stream, since=None):
        with self.lock:
            return [r[3] for r in self.rows
                    if r[0] == stream and r[3] is not None
                    and (since is None or r[1] >= since)]

    def texts(self, stream):
        with self.lock:
            return [r[2] for r in self.rows if r[0] == stream]

    def close(self):
        with self.lock:
            self.f.close()


class StreamWorker(threading.Thread):
    def __init__(self, name, url, target_fps, stop_evt, rec, ocr, ocr_lock, errors,
                 ocr_interval=0.0, decode_mode=-1, do_ocr=True):
        super().__init__(daemon=True)
        self.name = name
        self.url = url
        self.target_fps = target_fps
        self.decode_mode = decode_mode
        self.do_ocr = do_ocr
        self.stop = stop_evt
        self.rec = rec
        self.ocr = ocr
        self.ocr_lock = ocr_lock
        self.errors = errors
        self.ocr_interval = max(0.0, ocr_interval)
        self._last_ocr = 0.0
        self.decoder = None
        self.n_ok = 0
        self.n_fail = 0
        self.first_fail_text = ""
        self.hw = None
        self.decoder_name = ""

    def run(self):
        while not self.stop.is_set():
            try:
                if self.decoder is None:
                    self.decoder = py_jetson_decoder.RtspDecoder(
                        self.url, 0, 50, float(self.target_fps), 0, 0,
                        decode_mode=self.decode_mode)
                    self.hw = bool(self.decoder.used_hw())
                    self.decoder_name = self.decoder.decoder_name()
                frame = self.decoder.decode_frame()   # 1fps 节流：阻塞到下一帧
                t = time.time()                        # 本地接收时刻（先记，后 OCR）
                if frame is None:
                    time.sleep(0.02)
                    continue
                if not self.do_ocr:
                    continue
                if self.ocr_interval > 0 and (t - self._last_ocr) < self.ocr_interval:
                    continue
                self._last_ocr = t
                roi = frame[ROI_Y0:ROI_Y1, ROI_X0:ROI_X1]
                roi = cv2.resize(roi, None, fx=UPSCALE, fy=UPSCALE,
                                 interpolation=cv2.INTER_CUBIC)
                with self.ocr_lock:
                    res, _ = self.ocr(roi)
                text = res[0][1] if res else ""
                osd = parse_hms(text)
                lat = None
                if osd is not None:
                    lt = time.localtime(t)
                    sod = (lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec
                           + (t - int(t)))
                    lat = sod - osd
                    if lat > 43200:
                        lat -= 86400
                    elif lat < -43200:
                        lat += 86400
                    lat *= 1000.0
                    self.n_ok += 1
                else:
                    self.n_fail += 1
                    if not self.first_fail_text:
                        self.first_fail_text = text
                self.rec.add(self.name, t, text, lat)
            except Exception as exc:  # noqa: BLE001
                self.errors.append(f"{self.name}: {exc}")
                self.stop.wait(1.0)
                try:
                    if self.decoder is not None:
                        self.decoder.release()
                except Exception:
                    pass
                self.decoder = None


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = max(0, min(len(s) - 1, int(round(p / 100.0 * (len(s) - 1)))))
    return s[k]


def rolling_robust(vals, thr=400.0, win=15):
    """时序列自适应过滤：与“最近 win 个样本的中位数”偏差超过 thr 的判为误读。
    与全局中位数过滤不同，真实延迟爬升会被滚动中位数跟随，不会被当成离群丢掉。"""
    kept = []
    hist = []
    for v in vals:
        base = statistics.median(hist[-win:]) if hist else v
        if abs(v - base) <= thr:
            kept.append(v)
        hist.append(v)
    return kept


def fmt(vals, outlier_ms=400.0):
    if not vals:
        return "无样本"
    kept = rolling_robust(vals, outlier_ms)
    drop = len(vals) - len(kept)
    if not kept:
        return f"无有效样本（{len(vals)} 个均判为误读）"
    return (f"有效n={len(kept)} 丢弃={drop} "
            f"均={sum(kept)/len(kept):.0f}ms "
            f"p5={pct(kept,5):.0f} p50={pct(kept,50):.0f} "
            f"p95={pct(kept,95):.0f} max={max(kept):.0f}")


def main():
    ap = argparse.ArgumentParser(description="10 分钟端到端延迟测试（水印识别）")
    ap.add_argument("--urls", required=True, help="逗号分隔的 RTSP URL 列表")
    ap.add_argument("--duration", type=float, default=600.0, help="测试秒数（默认 600=10 分钟）")
    ap.add_argument("--target-fps", type=float, default=0.0,
                    help="每路取帧速率（产品场景用 2；0=不限速，每帧都转换）")
    ap.add_argument("--report-every", type=float, default=60.0, help="汇总打印间隔秒")
    ap.add_argument("--outlier-ms", type=float, default=400.0,
                    help="统计时剔除偏离中位数超过该值的样本（防 OCR 误读，默认 400）")
    ap.add_argument("--ocr-interval", type=float, default=0.0,
                    help="每路两次 OCR 的最小间隔秒（0=每帧都识别，高并发时建议 2）")
    ap.add_argument("--csv", default="latency.csv", help="CSV 输出路径")
    ap.add_argument("--decode-mode", type=int, default=-1,
                    help="解码帧型：0=全解 1=仅I/P 2=仅关键帧(稀疏，解复用层丢包)；"
                         "-1=默认。低频取帧建议 2，解码量降到约 1/GOP")
    ap.add_argument("--ocr-streams", type=int, default=0,
                    help="参与水印识别的路数（均匀取样，0=全部，-1=不做 OCR）。"
                         "高并发时建议 6，避免 OCR 吃满 CPU 污染测试")
    args = ap.parse_args()

    urls = [u.strip() for u in args.urls.split(",") if u.strip()]
    if not urls:
        raise SystemExit("--urls 为空")

    rec = Recorder(args.csv)
    # 关键：limit_type=max + 限 2 线程，OCR 从 ~1.1s 降到 ~0.1s（实测 96ms@2x）
    ocr = RapidOCR(det_limit_side_len=736, det_limit_type="max",
                   intra_op_num_threads=2)
    ocr_lock = threading.Lock()
    stop = threading.Event()
    errors = []

    print(f"开始：{len(urls)} 路，时长 {args.duration:.0f}s，target_fps={args.target_fps}，"
          f"decode_mode={args.decode_mode}，ocr_streams={args.ocr_streams}，"
          f"CSV={os.path.abspath(args.csv)}", flush=True)

    n_ocr = len(urls) if args.ocr_streams == 0 else args.ocr_streams
    if n_ocr < 0:
        ocr_idx = set()
    elif n_ocr >= len(urls):
        ocr_idx = set(range(len(urls)))
    else:
        step = len(urls) / float(n_ocr)
        ocr_idx = {min(len(urls) - 1, int(i * step)) for i in range(n_ocr)}

    workers = [StreamWorker(f"ch{i}", u, args.target_fps, stop, rec,
                            ocr, ocr_lock, errors, args.ocr_interval,
                            args.decode_mode, i in ocr_idx)
               for i, u in enumerate(urls)]
    t0 = time.time()
    for w in workers:
        w.start()

    last_report = t0
    while time.time() - t0 < args.duration:
        time.sleep(1.0)
        if time.time() - last_report >= args.report_every:
            last_report = time.time()
            el = last_report - t0
            print(f"\n[{el:6.0f}s] 最近 {args.report_every:.0f}s 窗口 / 累计：", flush=True)
            for w in workers:
                win = rec.sample(w.name, since=last_report - args.report_every)
                cum = rec.sample(w.name)
                print(f"  {w.name} {w.decoder_name or '?'}({'hw' if w.hw else 'sw'})"
                      f"\n    窗口: {fmt(win, args.outlier_ms)}"
                      f"\n    累计: {fmt(cum, args.outlier_ms)} 识别失败={w.n_fail}", flush=True)

    stop.set()
    for w in workers:
        w.join(10.0)
    rec.close()

    el = time.time() - t0
    print(f"\n===== 汇总（运行 {el:.0f}s）=====")
    for w in workers:
        vals = rec.sample(w.name)
        print(f"{w.name}: {fmt(vals, args.outlier_ms)} 识别失败={w.n_fail}"
              + (f" 失败样例={w.first_fail_text!r}" if w.first_fail_text else ""))
        # 漂移：滚动过滤后，首尾各 10%（至少 20 个）有效样本均值之差
        rows = [r for r in rec.rows if r[0] == w.name and r[3] is not None]
        if len(rows) > 20:
            allv = [r[3] for r in rows]
            kept = rolling_robust(allv, args.outlier_ms)
            k = max(20, len(kept) // 10)
            if len(kept) >= 2 * k:
                head = kept[:k]
                tail = kept[-k:]
                print(f"     漂移(最后{k}个-最初{k}个有效样本)="
                      f"{sum(tail)/len(tail) - sum(head)/len(head):+.0f}ms")
    if errors:
        print(f"运行期异常 {len(errors)} 次，前 3 条：")
        for e in errors[:3]:
            print("   ", e)
    print("完成，CSV：", os.path.abspath(args.csv))


if __name__ == "__main__":
    main()
