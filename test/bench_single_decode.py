#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
bench_single_decode.py — 单路 NVIDIA NVDEC 解码能力基准

用法：
  export PYTHONPATH="$PWD/build:$PYTHONPATH"
  python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
      --duration 10 --target-fps 0 --decode-mode 0 --decoder hw

  # 稀疏解码对比（target_fps=2 时 sparse_tail=-1 按 GOP 自动估算）
  python3 test/bench_single_decode.py --urls temp/rtsp_urls --index 0 \
      --duration 10 --target-fps 2 --decode-mode 2 --sparse-tail -1 --decoder hw

测量项：打开耗时、首帧耗时、发布帧率、进程 CPU%、RSS、GPU/NVDEC 利用率（nvidia-smi）。
注意：decode_mode=2 时首帧需等下一个关键帧（约 1 个 GOP），首帧耗时明显高于全解。
"""
import argparse
import json
import os
import resource
import statistics
import subprocess
import sys
import time

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
sys.path.insert(0, os.path.join(BASE, "build"))
import py_videodec  # noqa: E402


def gpu_sample():
    try:
        out = subprocess.check_output(
            ["nvidia-smi",
             "--query-gpu=index,utilization.gpu,utilization.decoder,"
             "utilization.memory,memory.used,memory.total",
             "--format=csv,noheader,nounits"],
            text=True, timeout=5)
        row = [x.strip() for x in out.strip().splitlines()[0].split(",")]
        if len(row) >= 6:
            return {"gpu": float(row[1]), "vdec": float(row[2]),
                    "mem_util": float(row[3]), "mem_used": float(row[4]),
                    "mem_total": float(row[5])}
    except Exception:  # noqa: BLE001
        pass
    return None


def cpu_s():
    r = resource.getrusage(resource.RUSAGE_SELF)
    return r.ru_utime + r.ru_stime


def rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) / 1024.0
    except OSError:
        pass
    return 0.0


def main():
    ap = argparse.ArgumentParser(description="单路 NVIDIA NVDEC 解码能力基准")
    src = ap.add_mutually_exclusive_group(required=True)
    src.add_argument("--url", help="单个 RTSP URL")
    src.add_argument("--urls", help="URL 清单文件（每行一个），配合 --index 选择")
    ap.add_argument("--index", type=int, default=0, help="--urls 模式下取第几路（0 起）")
    ap.add_argument("--duration", type=float, default=10.0, help="测量秒数")
    ap.add_argument("--target-fps", type=float, default=0.0, help="目标发布帧率（0=不限速）")
    ap.add_argument("--decode-mode", type=int, default=0, help="0=全解 1=仅I/P 2=稀疏")
    ap.add_argument("--sparse-tail", type=int, default=-1,
                    help="decode_mode=2 时每关键帧后额外解 P 帧数（-1=按 target_fps/GOP 自动）")
    ap.add_argument("--decoder", choices=["auto", "hw", "sw"], default=None,
                    help="覆盖 PY_VIDEODEC_DECODER（默认沿用环境或 auto）")
    ap.add_argument("--label", default="", help="输出标签")
    args = ap.parse_args()

    if args.decoder:
        os.environ["PY_VIDEODEC_DECODER"] = args.decoder
    if args.url:
        url = args.url
    else:
        urls = [l.strip() for l in open(args.urls, encoding="utf-8") if l.strip()]
        if not urls:
            sys.exit("URL 清单为空")
        url = urls[args.index % len(urls)]

    t_open0 = time.time()
    dec = py_videodec.RtspDecoder(
        url, 0, 50, args.target_fps, 0, 0,
        decode_mode=args.decode_mode, sparse_tail=args.sparse_tail)
    open_s = time.time() - t_open0
    hw = dec.used_hw()
    name = dec.decoder_name()

    t_first0 = time.time()
    first = dec.decode_frame()
    first_s = None
    frames = 0
    if first is not None:
        first_s = time.time() - t_first0
        frames += 1

    cpu_start = cpu_s()
    t0 = time.time()
    gpu_samples = []
    next_gpu = t0 + 1.0
    while time.time() - t0 < args.duration:
        f = dec.decode_frame()
        if f is not None:
            frames += 1
        now = time.time()
        if now >= next_gpu:
            g = gpu_sample()
            if g:
                gpu_samples.append(g)
            next_gpu = now + 1.0
    elapsed = time.time() - t0
    cpu_used = cpu_s() - cpu_start
    gpu_avg = {}
    if gpu_samples:
        for k in gpu_samples[0]:
            gpu_avg[k] = round(statistics.mean(s[k] for s in gpu_samples), 1)
    rss = rss_mb()

    t_rel0 = time.time()
    dec.release()
    release_s = time.time() - t_rel0

    res = {
        "label": args.label,
        "decoder_choice": os.environ.get("PY_VIDEODEC_DECODER", "auto"),
        "hw": hw, "decoder_name": name,
        "decode_mode": args.decode_mode, "sparse_tail": args.sparse_tail,
        "target_fps": args.target_fps,
        "open_s": round(open_s, 2),
        "first_frame_s": None if first_s is None else round(first_s, 2),
        "duration_s": round(elapsed, 2), "frames": frames,
        "published_fps": round(frames / elapsed, 2) if elapsed > 0 else 0,
        "cpu_pct": round(100.0 * cpu_used / max(elapsed, 0.01), 1),
        "rss_mb": round(rss, 1),
        "release_s": round(release_s, 2),
        "gpu_avg": gpu_avg,
    }
    print(json.dumps(res, ensure_ascii=False))


if __name__ == "__main__":
    main()
