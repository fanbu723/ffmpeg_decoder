#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
多路容量测试：在固定 target_fps 下，比较 decode_mode 三档（全解 / I-P / 稀疏）
同时可稳定硬解的路数，并给出**每个 device 的硬解/软解回退分布**。

背景：decode_mode=2 走解复用层稀疏（关键帧 + tail 个 P 帧），大幅降低 NVDEC
解码/D2H 负载；decode_mode=0/1 为全解（NVDEC 侧是否跳过非参考帧取决于驱动实现）。

做法：阶梯“开一路保一路”（全程不释放），device_id 为 NVIDIA GPU 序号（多卡时轮询）；
channel_id 仅为旧 API 兼容保留（NVDEC 忽略）；每加一批后各流并行取帧 W 秒，统计
“硬解路数 / 稳定出帧路数 / 平均帧率 / 错误数”及**每 GPU 明细**。

用法：
  export NVIDIA_FFMPEG_PREFIX=$PWD/temp/ffmpeg/build/ffmpeg-nvidia
  export LD_LIBRARY_PATH=$NVIDIA_FFMPEG_PREFIX/lib:${LD_LIBRARY_PATH:-}
  python3 test/capacity_modes.py --urls-file temp/rtsp_url \
      --mode 2 --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 \
      --settle 4 --measure 6 --min-fps 1.0

  # 单卡上限（逐 GPU 单独测）
  python3 test/capacity_modes.py --urls-file temp/rtsp_url --mode 0 \
      --devices 0 --levels 20,24,28,32 --measure 6
"""
import argparse
import os
import sys
import threading
import time
from concurrent.futures import ThreadPoolExecutor

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD = os.path.join(BASE, "build")
for p in (BUILD, BASE):
    if p not in sys.path:
        sys.path.insert(0, p)
import py_videodec  # noqa: E402


def rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) / 1024.0
    except Exception:
        pass
    return 0.0


def _first_frame(dec, timeout):
    end = time.time() + timeout
    while time.time() < end:
        try:
            f = dec.decode_frame()
        except Exception:
            return False
        if f is not None and getattr(f, "size", 0):
            return True
    return False


def open_one(url, dev, chn, target_fps, mode, out_lk, active, per_dev):
    """构造一路并保持；首次出帧后加入 active（含 dev/chn）。异常计入 per_dev。"""
    dec = None
    try:
        dec = py_videodec.RtspDecoder(
            url, 0, 10, float(target_fps), 0, dev,
            0, 0, chn, mode, -1)
        if not _first_frame(dec, 12.0):
            with out_lk:
                per_dev[dev]["no_frame"] += 1
            dec.release()
            return
        hw = dec.used_hw()
        with out_lk:
            active.append((dec, dev, chn, hw))
            per_dev[dev]["hw" if hw else "sw"] += 1
    except Exception as e:  # noqa: BLE001
        with out_lk:
            per_dev[dev]["err"] += 1
            per_dev[dev]["errmsg"].append(str(e)[:60])
        if dec is not None:
            try:
                dec.release()
            except Exception:
                pass


def measure_one(dec, seconds):
    n = 0
    end = time.time() + seconds
    while time.time() < end:
        try:
            f = dec.decode_frame()
        except Exception:
            break
        if f is not None and getattr(f, "size", 0):
            n += 1
    return n / seconds if seconds > 0 else 0.0


def measure_all(active, seconds):
    decs = [t[0] for t in active]
    if not decs:
        return []
    with ThreadPoolExecutor(max_workers=len(decs)) as ex:
        return list(ex.map(lambda d: measure_one(d, seconds), decs))


def dev_str(per_dev):
    parts = []
    for d in sorted(per_dev):
        s = per_dev[d]
        parts.append(f"dev{d}:hw{s['hw']}/sw{s['sw']}/err{s['err']}"
                     + (f"/nofrm{s['no_frame']}" if s['no_frame'] else ""))
    return " ".join(parts)


def new_per_dev(devices):
    return {d: {"hw": 0, "sw": 0, "err": 0, "no_frame": 0, "errmsg": []}
            for d in devices}


def main():
    ap = argparse.ArgumentParser(description="fps 定值下三档 decode_mode 容量测试")
    ap.add_argument("--urls-file", required=True)
    ap.add_argument("--mode", type=int, required=True, help="decode_mode: 0=全解 1=I/P 2=稀疏")
    ap.add_argument("--target-fps", type=float, default=2.0)
    ap.add_argument("--devices", default="0,1,2")
    ap.add_argument("--levels", default="12,24,36,48", help="阶梯路数，逗号分隔")
    ap.add_argument("--settle", type=float, default=4.0)
    ap.add_argument("--measure", type=float, default=6.0)
    ap.add_argument("--min-fps", type=float, default=1.0)
    ap.add_argument("--open-workers", type=int, default=8)
    ap.add_argument("--channel-base", type=int, default=0,
                    help="保留参数（channel_id 起始值；NVDEC 忽略）")
    args = ap.parse_args()

    urls = [l.strip() for l in open(args.urls_file, encoding="utf-8") if l.strip()]
    if not urls:
        sys.exit("urls-file 为空")
    devices = [int(x) for x in args.devices.split(",") if x.strip()]
    levels = [int(x) for x in args.levels.split(",") if x.strip()]
    mode = args.mode

    print(f"[容量] mode={mode} target_fps={args.target_fps} devices={devices} "
          f"levels={levels} urls={len(urls)} 模块={py_videodec.__file__}", flush=True)

    active = []
    out_lk = threading.Lock()
    per_dev = new_per_dev(devices)
    next_chn = {d: args.channel_base for d in devices}
    rss0 = rss_mb()
    global_idx = 0

    try:
        for lvl in levels:
            todo = []
            while len(active) + len(todo) < lvl and global_idx < lvl:
                dev = devices[global_idx % len(devices)]
                chn = next_chn[dev]
                next_chn[dev] += 1
                url = urls[global_idx % len(urls)]
                todo.append((url, dev, chn))
                global_idx += 1
            if todo:
                print(f"  [opening] +{len(todo)} 路 (目标 {lvl}) ...", flush=True)
                with ThreadPoolExecutor(max_workers=min(args.open_workers, len(todo))) as ex:
                    futs = [ex.submit(open_one, u, d, c, args.target_fps, mode,
                                      out_lk, active, per_dev) for (u, d, c) in todo]
                    for f in futs:
                        f.result()
            time.sleep(args.settle)

            n = len(active)
            print(f"  [measure] level={lvl} 活跃={n} 测 {args.measure:.0f}s ...", flush=True)
            fps = measure_all(active, args.measure)
            ok = sum(1 for f in fps if f >= args.min_fps)
            zero = sum(1 for f in fps if f <= 0.0)
            avg = (sum(fps) / len(fps)) if fps else 0.0
            hw_n = sum(s["hw"] for s in per_dev.values())
            sw_n = sum(s["sw"] for s in per_dev.values())
            err_n = sum(s["err"] for s in per_dev.values())
            print(f"[RESULT] mode={mode} level={lvl} 活跃={n} 硬解={hw_n} 软解={sw_n} "
                  f"错误={err_n} 稳定(>={args.min_fps:.1f}fps)={ok} 零帧={zero} "
                  f"平均fps={avg:.2f} RSS={rss_mb():.0f}MB | {dev_str(per_dev)}", flush=True)
    finally:
        for t in active:
            try:
                t[0].release()
            except Exception:
                pass
        hw_n = sum(s["hw"] for s in per_dev.values())
        sw_n = sum(s["sw"] for s in per_dev.values())
        err_n = sum(s["err"] for s in per_dev.values())
        print(f"[DONE] mode={mode} 硬解={hw_n} 软解={sw_n} 错误={err_n} "
              f"RSS增长={rss_mb()-rss0:.0f}MB | {dev_str(per_dev)}", flush=True)
        em = []
        for d in sorted(per_dev):
            em += per_dev[d]["errmsg"]
        if em:
            print("[错误样例] " + " | ".join(em[:5]), flush=True)


if __name__ == "__main__":
    main()
