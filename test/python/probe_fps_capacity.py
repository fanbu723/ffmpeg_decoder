#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
固定 target_fps 的并发容量探针
==============================
对同一个 RTSP URL 逐级加压:开 N 路 RtspDecoder(target_fps=f),全部保持常驻,
预热后统计「每路实际交付帧率 / 硬解数 / 软解数 / 失败数 / 可用内存」。

用途:回答「某路流在 f fps 取帧下最多支持多少路」,而不是只看能否创建解码器。

用法(容器内):
  PYTHONPATH=/work/build python3 test/python/probe_fps_capacity.py \
      --url rtsp://192.168.6.20:8556/nfr265/0002 \
      --levels 4,8,12,16,20,24 --target-fps 2 --warmup 15 --measure 10

判读:
  - 全部 hw 且 fps≈target -> 该级稳定
  - 出现 sw/err,或 fps 明显低于 target -> 已到拐点(内存/VDEC/源端会话限制)
"""

import argparse
import os
import resource
import sys
import threading
import time

BASE = os.path.dirname(
    os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
if BASE not in sys.path:
    sys.path.insert(0, BASE)

import py_jetson_decoder  # noqa: E402


def ensure_nofile(target=65536):
    """nvmpi 每路流会占几十个 dma-buf fd（capture + 帧池），容器里默认
    nofile 软限常为 1024，多路时会在 18~20 路左右直接 Bad address/崩溃。
    这里在硬限允许内自动抬升软限。"""
    soft, hard = resource.getrlimit(resource.RLIMIT_NOFILE)
    if hard == resource.RLIM_INFINITY or hard < 0:
        want = target
    else:
        want = min(target, hard)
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


def read_meminfo():
    out = {}
    try:
        with open("/proc/meminfo") as f:
            for line in f:
                k, v = line.split(":", 1)
                out[k] = int(v.split()[0]) / 1024.0   # MB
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


class Stream:
    """一路流:构造解码器后持续 decode_frame,统计交付帧数。"""

    def __init__(self, idx, url, target_fps, stop_evt, decode_mode=-1):
        self.idx = idx
        self.url = url
        self.target_fps = target_fps
        self.decode_mode = decode_mode
        self.stop = stop_evt
        self.decoder = None
        self.opened = False
        self.hw = None
        self.name = ""
        self.frames = 0
        self.errors = 0
        self.err = ""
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
            while not self.stop.is_set():
                f = self.decoder.decode_frame()
                if f is not None and getattr(f, "size", 0):
                    self.frames += 1
                else:
                    time.sleep(0.02)
        except Exception as exc:  # noqa: BLE001
            self.errors += 1
            self.err = str(exc)[:120]
        finally:
            if self.decoder is not None:
                try:
                    self.decoder.release()
                except Exception:
                    pass

    def join(self, timeout=10.0):
        self._th.join(timeout)


def run_level(url, n, target_fps, warmup, measure, stagger_ms, decode_mode=-1):
    stop = threading.Event()
    streams = []
    mem_start = read_meminfo().get("MemAvailable", 0)
    t_open0 = time.time()
    for i in range(n):
        streams.append(Stream(i, url, target_fps, stop, decode_mode))
        if stagger_ms > 0:
            time.sleep(stagger_ms / 1000.0)

    # 等全部打开(或超时)
    deadline = time.time() + 30.0
    while time.time() < deadline:
        if all(s.opened or s.errors for s in streams):
            break
        time.sleep(0.1)

    opened = sum(1 for s in streams if s.opened)
    hw = sum(1 for s in streams if s.hw)
    sw = sum(1 for s in streams if s.opened and not s.hw)
    failed = sum(1 for s in streams if not s.opened)
    open_sec = time.time() - t_open0
    mem = read_meminfo()
    fd_open = fd_count()   # 开流后（释放前）的 fd 数，反映每路 dma-buf fd 占用

    time.sleep(max(0.0, warmup))
    base = [s.frames for s in streams]
    t0 = time.time()
    time.sleep(max(1.0, measure))
    dt = time.time() - t0
    fps = [(s.frames - b) / dt for s, b in zip(streams, base)]

    stop.set()
    for s in streams:
        if s.decoder is not None:
            try:
                s.decoder.release()
            except Exception:
                pass
    for s in streams:
        s.join(3.0)

    good = [f for s, f in zip(streams, fps) if s.opened and s.hw]
    fps_min = min(fps) if fps else 0.0
    fps_med = sorted(fps)[len(fps) // 2] if fps else 0.0
    errs = sum(s.errors for s in streams)
    print(f"[N={n:>2}] 打开={opened} 硬解={hw} 软解={sw} 失败={failed} "
          f"打开耗时={open_sec:.1f}s 可用内存={mem.get('MemAvailable', 0):.0f}MB "
          f"(开流消耗={mem_start - mem.get('MemAvailable', 0):.0f}MB) "
          f"CmaFree={mem.get('CmaFree', 0):.0f}MB 进程RSS={rss_mb():.0f}MB "
          f"fd(开流后)={fd_open}")
    print(f"      实际出帧率: 中位={fps_med:.2f} 最小={fps_min:.2f} "
          f"目标={target_fps} (硬解路中位={sorted(good)[len(good)//2] if good else 0:.2f}) "
          f"运行期错误={errs}")
    if failed:
        for s in streams:
            if not s.opened:
                print(f"      失败样例[w{s.idx}]: {s.err}")
                break

    ok = (opened == n and hw == n and fps_min >= target_fps * 0.7 and errs == 0)
    time.sleep(5.0)   # 给 nvmpi 析构/内存回收留时间
    return ok


def main():
    ap = argparse.ArgumentParser(description="固定 target_fps 的并发容量探针")
    ap.add_argument("--url", required=True, help="RTSP URL(多路连接同一路)")
    ap.add_argument("--levels", default="4,8,12,16,20,24",
                    help="逐级并发路数,逗号分隔(默认 4,8,12,16,20,24)")
    ap.add_argument("--target-fps", type=float, default=2.0, help="每路目标取帧率")
    ap.add_argument("--warmup", type=float, default=15.0, help="预热秒数")
    ap.add_argument("--measure", type=float, default=10.0, help="测量秒数")
    ap.add_argument("--stagger-ms", type=int, default=60, help="每路错峰启动间隔(毫秒)")
    ap.add_argument("--stop-on-fail", action="store_true",
                    help="某一级不达标就停止(默认继续跑完所有级)")
    ap.add_argument("--min-free-mb", type=float, default=1000.0,
                    help="可用内存低于该值就不再加压(保护整机,默认 1000MB)")
    ap.add_argument("--decode-mode", type=int, default=-1,
                    help="解码帧型: 0=全解 1=仅I/P 2=仅关键帧(稀疏,解复用层丢包); "
                         "-1=默认。低频取帧建议 2")
    args = ap.parse_args()

    levels = [int(x) for x in args.levels.split(",") if x.strip()]
    soft, hard = ensure_nofile()
    print(f"nofile soft/hard = {soft}/{hard}")
    print(f"URL={args.url} target_fps={args.target_fps} "
          f"预热={args.warmup}s 测量={args.measure}s 模块={py_jetson_decoder.__file__}")
    print(f"起始可用内存={read_meminfo().get('MemAvailable', 0):.0f}MB")

    last_ok = 0
    for n in levels:
        free = read_meminfo().get("MemAvailable", 0)
        if free < args.min_free_mb:
            print(f"--> 可用内存仅 {free:.0f}MB < {args.min_free_mb:.0f}MB，停止加压")
            break
        if run_level(args.url, n, args.target_fps, args.warmup, args.measure,
                     args.stagger_ms, args.decode_mode):
            last_ok = n
        elif args.stop_on_fail:
            print(f"--> N={n} 不达标,停止")
            break

    print(f"\n结论: 最近一个全部硬解且 fps 达标的并发数 = {last_ok}")


if __name__ == "__main__":
    main()
