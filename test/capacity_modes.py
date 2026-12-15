#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
多路容量测试：在固定 target_fps 下，比较 decode_mode 三档（全解 / I-P / 稀疏）
同时可稳定硬解的路数。

背景：昇腾插件忽略 skip_frame，decode_mode=0 与 1 在硬解上等价（都全量解 25fps），
decode_mode=2 走解复用层稀疏（关键帧 + tail 个 P 帧），大幅降低 VDEC/D2H 负载。

做法：阶梯“开一路保一路”（全程不释放），同一 device 各路分配递增 channel_id
（避免默认 channel 0 冲突）；每加一批后各流并行取帧 W 秒，统计
“硬解路数 / 稳定出帧路数 / 平均帧率 / 错误数”，用于判定该模式的容量拐点。

用法：
  export LD_LIBRARY_PATH=<ffmpeg-ascend>/lib:<ascend-toolkit>/lib64:<...>/runtime/lib64
  python3 test/capacity_modes.py --urls-file temp/rtsp_url \
      --mode 2 --target-fps 2 --devices 0,1,2 --levels 12,24,36,48 \
      --settle 4 --measure 6 --min-fps 1.0

  # 依次跑三档
  for m in 0 1 2; do python3 test/capacity_modes.py --urls-file temp/rtsp_url \
      --mode $m --levels 12,24,36,48 --measure 6; done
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
import py_ascend_decoder  # noqa: E402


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


def open_one(url, dev, chn, target_fps, mode, out_lk, active, stat):
    """构造一路并保持；首次出帧后加入 active。异常计入 stat。"""
    dec = None
    t0 = time.time()
    try:
        dec = py_ascend_decoder.RtspDecoder(
            url, 0, 10, float(target_fps), 0, dev,
            0, 0, chn, mode, -1)
        if not _first_frame(dec, 12.0):
            stat["no_frame"] += 1
            dec.release()
            return
        hw = dec.used_hw()
        name = dec.decoder_name()
        with out_lk:
            active.append(dec)
        stat["hw"] += 1 if hw else 0
        stat["sw"] += 0 if hw else 1
    except Exception as e:  # noqa: BLE001
        stat["err"] += 1
        stat["errmsg"].append(str(e)[:80])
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
    with ThreadPoolExecutor(max_workers=max(1, len(active))) as ex:
        return list(ex.map(lambda d: measure_one(d, seconds), active))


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
    args = ap.parse_args()

    urls = [l.strip() for l in open(args.urls_file, encoding="utf-8") if l.strip()]
    if not urls:
        sys.exit("urls-file 为空")
    devices = [int(x) for x in args.devices.split(",") if x.strip()]
    levels = [int(x) for x in args.levels.split(",") if x.strip()]
    mode = args.mode

    print(f"[容量] mode={mode} target_fps={args.target_fps} devices={devices} "
          f"levels={levels} urls={len(urls)} 模块={py_ascend_decoder.__file__}", flush=True)

    active = []
    out_lk = threading.Lock()
    next_chn = {d: 0 for d in devices}
    stat = {"hw": 0, "sw": 0, "err": 0, "no_frame": 0, "errmsg": []}
    rss0 = rss_mb()
    global_idx = 0

    try:
        for lvl in levels:
            # 补足到 lvl 路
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
                                      out_lk, active, stat) for (u, d, c) in todo]
                    for _ in futs:
                        _.result()
            time.sleep(args.settle)

            n = len(active)
            print(f"  [measure] level={lvl} 活跃={n} 测 {args.measure:.0f}s ...", flush=True)
            fps = measure_all(active, args.measure)
            ok = sum(1 for f in fps if f >= args.min_fps)
            zero = sum(1 for f in fps if f <= 0.0)
            avg = (sum(fps) / len(fps)) if fps else 0.0
            rss = rss_mb()
            print(f"[RESULT] mode={mode} level={lvl} 活跃={n} 硬解={stat['hw']} 软解={stat['sw']} "
                  f"错误={stat['err']} 无帧={stat['no_frame']} 稳定(>={args.min_fps:.1f}fps)={ok} "
                  f"零帧={zero} 平均fps={avg:.2f} RSS={rss:.0f}MB", flush=True)
    finally:
        for d in active:
            try:
                d.release()
            except Exception:
                pass
        print(f"[DONE] mode={mode} 最终硬解={stat['hw']} 软解={stat['sw']} 错误={stat['err']} "
              f"无帧={stat['no_frame']} RSS增长={rss_mb()-rss0:.0f}MB", flush=True)
        if stat["errmsg"]:
            print("[错误样例] " + " | ".join(stat["errmsg"][:5]), flush=True)


if __name__ == "__main__":
    main()
