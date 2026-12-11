#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
60 路并发 + 断流注入 压测脚本（针对新 py_videodec.so）
=========================================================
验证：多路并发解码的内存稳定性、断流重连健壮性、异常重建是否正常、RSS 是否平稳。

用法
----
# 本地（同一路 RTSP，多路并发）：配合 mediamtx + rtsp_pusher 本地源
python3 test/stress_decode.py --url rtsp://127.0.0.1:8554/live3 \
    --streams 60 --target-fps 2 --runtime 120 --inject-every 15 --decoder sw

# 盒子（每行一个真实 openUrl / 摄像头 RTSP）
python3 test/stress_decode.py --urls-file url.txt --streams 60 \
    --runtime 600 --inject-every 30 --decoder auto

# 盒子真实场景 + 高并发名额占满
PY_VIDEODEC_DECODER=auto python3 test/stress_decode.py --urls-file url.txt \
    --streams 48 --target-fps 2 --runtime 300 --inject-every 20 --device-id 0

断流注入说明
------------
* 进程内注入（--inject-every）：定时让一部分路"释放解码器并重建"，模拟上层
  decoder.py 断流后整体重建，检验内存是否随重建循环增长。
* 网络级断流：本脚本不主动断网；可在测试中手动重启 mediamtx / 掐掉摄像头，
  触发 decode_frame 内部带退避重连（自动恢复或抛异常由上层重建）。
"""

import argparse
import os
import random
import sys
import threading
import time

# 确保能 import 到构建产物（py_<backend>_decoder.so 在 build/ 或项目根目录）
BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
for _p in (os.path.join(BASE, "build"), BASE):
    if _p not in sys.path:
        sys.path.insert(0, _p)

# 多后端：模块名随后端变化（py_ascend_decoder / py_jetson_decoder / py_sophon_decoder）。
# 可用 PY_VIDEO_MODULE 显式指定，否则按 DECODER_BACKEND（默认 ascend）推导。
import importlib  # noqa: E402
_module_name = os.environ.get("PY_VIDEO_MODULE") or (
    "py_%s_decoder" % os.environ.get("DECODER_BACKEND", "ascend"))
py_videodec = importlib.import_module(_module_name)


def rss_mb():
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    return int(line.split()[1]) / 1024.0
    except Exception:
        pass
    return 0.0


class Worker:
    """一路流：独立线程解码 + 支持断流重建注入。"""

    def __init__(self, idx, url, target_fps, device_id, stop_evt):
        self.idx = idx
        self.url = url
        self.target_fps = target_fps
        self.device_id = device_id
        self.stop_evt = stop_evt
        self.decoder = None
        self.frames = 0
        self.errors = 0
        self.rebuilds = 0          # 断流注入/异常重建次数
        self.last_error = ""
        self.first_frame_latency = None
        self.state = "init"        # init|decoding|reconnecting|error
        self._force_reconnect = False
        self._lock = threading.Lock()
        self.verbose = False
        self._t_open = time.monotonic()
        self._th = threading.Thread(target=self._run, daemon=True)
        self._th.start()

    # -- 断流注入：令其在下一帧后重建 ------------------------------------
    def force_reconnect(self):
        with self._lock:
            self._force_reconnect = True

    def _consume_force(self):
        with self._lock:
            if self._force_reconnect:
                self._force_reconnect = False
                return True
            return False

    def _open(self):
        # 构造参数与 decoder.py 一致：RtspDecoder(url, type, timeout, fps, key, dev)
        self.decoder = py_videodec.RtspDecoder(
            self.url, 0, 10, float(self.target_fps), 0, self.device_id
        )

    def _release(self):
        if self.decoder is not None:
            try:
                self.decoder.release()
            except Exception:
                pass
            self.decoder = None

    def _run(self):
        reconnect_backoff = 1.0
        while not self.stop_evt.is_set():
            if self._consume_force():
                self.rebuilds += 1
                self.state = "reconnecting"
                self._release()
                time.sleep(0.2)
            try:
                if self.decoder is None:
                    self._t_open = time.monotonic()
                    self._open()
                    self.state = "decoding"
                    self._maybe_log("opened")
                frame = self.decoder.decode_frame()
                if frame is None:
                    time.sleep(0.02)
                    continue
                if self.first_frame_latency is None:
                    self.first_frame_latency = time.monotonic() - self._t_open
                self.frames += 1
                reconnect_backoff = 1.0
            except RuntimeError as e:
                # 断流重连失败/异常 -> 释放并重建（等价 decoder.py 外层指数退避）
                self.errors += 1
                self.rebuilds += 1
                self.last_error = str(e)
                self.state = "error"
                self._release()
                self._maybe_log(f"error: {e}")
                self.stop_evt.wait(min(reconnect_backoff, 5.0))
                reconnect_backoff = min(reconnect_backoff * 2, 10.0)
            except Exception as e:  # noqa: BLE001
                self.errors += 1
                self.last_error = str(e)
                self.state = "error"
                self._release()
                self._maybe_log(f"error: {e}")
                self.stop_evt.wait(1.0)

    def _maybe_log(self, msg):
        if self.verbose:
            print(f"[w{self.idx:02d}] {msg}", flush=True)

    def snapshot(self):
        return {
            "idx": self.idx,
            "frames": self.frames,
            "errors": self.errors,
            "rebuilds": self.rebuilds,
            "state": self.state,
            "first_latency": self.first_frame_latency,
            "last_error": self.last_error,
        }


def load_urls(args):
    if args.urls_file:
        with open(args.urls_file, "r", encoding="utf-8") as f:
            urls = [l.strip() for l in f if l.strip()]
        if len(urls) < args.streams:
            print(f"[!] urls-file 只有 {len(urls)} 路，按 {len(urls)} 路压测",
                  file=sys.stderr)
        return urls[: args.streams]
    if args.url:
        return [args.url] * args.streams
    print("!! 必须提供 --url 或 --urls-file", file=sys.stderr)
    sys.exit(2)


def main():
    ap = argparse.ArgumentParser(description="60 路并发 + 断流注入压测")
    ap.add_argument("--url", default=None, help="单个 RTSP URL（本地压测，多路连同一路）")
    ap.add_argument("--urls-file", default=None, help="每行一个 RTSP URL 的文件")
    ap.add_argument("--streams", type=int, default=60, help="并发路数")
    ap.add_argument("--target-fps", type=float, default=2.0, help="每路解码帧率")
    ap.add_argument("--runtime", type=float, default=120.0, help="运行秒数")
    ap.add_argument("--inject-every", type=float, default=0.0,
                    help="每 N 秒强制重建一部分解码器模拟断流（0=关闭）")
    ap.add_argument("--inject-ratio", type=float, default=0.3, help="每次重建比例")
    ap.add_argument("--decoder", default=os.environ.get("PY_VIDEODEC_DECODER", "auto"),
                    help="auto|hw|sw")
    ap.add_argument("--device-id", type=int, default=0)
    ap.add_argument("--rss-log", type=float, default=5.0, help="RSS 采样间隔秒")
    ap.add_argument("--log-every", type=float, default=10.0, help="统计打印间隔秒")
    args = ap.parse_args()

    os.environ["PY_VIDEODEC_DECODER"] = args.decoder
    random.seed(2026)
    stop = threading.Event()
    urls = load_urls(args)
    n = len(urls)

    workers = [Worker(i, urls[i % len(urls)], args.target_fps, args.device_id, stop)
               for i in range(n)]
    print(f"[压测] 路数={n} target_fps={args.target_fps} 运行={args.runtime:.0f}s "
          f"decoder={args.decoder} inject_every={args.inject_every} device={args.device_id}")
    print(f"[压测] py_videodec={py_videodec.__file__}")

    t_start = time.monotonic()
    t0 = t_start
    t_last_inject = t_start
    t_last_log = t_start
    t_last_rss = t_start
    peak_rss = 0.0
    base_rss = rss_mb()

    try:
        while True:
            now = time.monotonic()
            if now - t_start >= args.runtime:
                break
            # 断流注入：随机选一部分 worker 重建
            if args.inject_every > 0 and now - t_last_inject >= args.inject_every:
                t_last_inject = now
                picks = random.sample(workers, max(1, int(n * args.inject_ratio)))
                for w in picks:
                    w.force_reconnect()
            # RSS 采样
            if now - t_last_rss >= args.rss_log:
                t_last_rss = now
                r = rss_mb()
                peak_rss = max(peak_rss, r)
            # 统计打印
            if now - t_last_log >= args.log_every:
                t_last_log = now
                snaps = [w.snapshot() for w in workers]
                total_frames = sum(s["frames"] for s in snaps)
                total_errors = sum(s["errors"] for s in snaps)
                total_rebuilds = sum(s["rebuilds"] for s in snaps)
                decoding = sum(1 for s in snaps if s["state"] == "decoding")
                err_states = sum(1 for s in snaps if s["state"] == "error")
                r = rss_mb()
                peak_rss = max(peak_rss, r)
                opened = sum(1 for s in snaps if s["first_latency"] is not None)
                print(
                    f"[{time.monotonic()-t_start:6.0f}s] 解码中={decoding} 出帧={opened} "
                    f"总帧={total_frames} 错误={total_errors} 重建={total_rebuilds} "
                    f"RSS={r:.1f}MB(峰值{peak_rss:.1f})", flush=True)
            time.sleep(0.2)
    finally:
        stop.set()
        # 有界等待收尾：decode_frame 可能在阻塞中（读超时/重连退避），
        # 逐个 join/_release 可能被阻塞拖慢；daemon 线程随进程退出由 OS 回收。
        deadline = time.monotonic() + 3.0
        for w in workers:
            remain = max(0.1, deadline - time.monotonic())
            w._th.join(timeout=remain)
        snaps = [w.snapshot() for w in workers]
        total_frames = sum(s["frames"] for s in snaps)
        total_errors = sum(s["errors"] for s in snaps)
        total_rebuilds = sum(s["rebuilds"] for s in snaps)
        opened = sum(1 for s in snaps if s["first_latency"] is not None)
        final_rss = rss_mb()
        print("=" * 60)
        print(f"[结果] 路数={n} 出帧路数={opened}/{n} 总帧={total_frames} "
              f"错误={total_errors} 重建={total_rebuilds}")
        errs = [s for s in snaps if s["errors"]]
        if errs:
            print("[结果] 有错误的路:")
            for s in errs[:20]:
                print(f"  w{s['idx']:02d} 错误={s['errors']} 重建={s['rebuilds']} "
                      f"last={s['last_error'][:80]}")
        print(f"[结果] RSS: 起点={base_rss:.1f}MB 结束={final_rss:.1f}MB "
              f"峰值={peak_rss:.1f}MB 增长={final_rss-base_rss:.2f}MB")
        print("=" * 60)


if __name__ == "__main__":
    main()
