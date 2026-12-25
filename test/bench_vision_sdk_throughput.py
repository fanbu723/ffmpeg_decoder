#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""VisionSDK VDEC（h264_visionsdk / h265_visionsdk）吞吐基准。

与 test/bench_ffmpeg_throughput.py（旧 FFmpeg 插件）不同，本脚本直接链接共享解码
核心 libvideodec-c++.so，测量「解复用 → VisionSDK VDEC → 完整 NV12 D2H」吞吐，
并支持多设备、同步开跑、硬件 resize、D2H 前限频与 pinned 回退等 OPT-112/113/115/117
验收场景。

用法：
  source scripts/env.sh
  python3 test/bench_vision_sdk_throughput.py \\
      --input temp/test_1080p25_30s.mp4 --devices 0,1 --parallel 64 --window 5
  python3 test/bench_vision_sdk_throughput.py \\
      --input temp/test_1080p25_30s.mp4 --devices 0,1 --parallel 8 --resize 1280x720
  python3 test/bench_vision_sdk_throughput.py \\
      --input temp/test_1080p25_30s.mp4 --available 0,2 --parallel 8 --window 5

输出字段（--json）：
  fps / total_frames / elapsed / by_device / d2h_bytes_per_s / errors / workers
  by_device[dev] = {workers, fps, frames, d2h_bytes_per_s}
"""
import argparse
import json
import os
import shutil
import subprocess
import sys
import tempfile
import time

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = os.path.join(REPO_ROOT, "build")
HARNESS_SRC = os.path.join(REPO_ROOT, "test", "bench_visionsdk.cpp")
HARNESS_BIN = os.path.join(BUILD_DIR, "bench_visionsdk")
HARNESS_DEPS = [HARNESS_SRC,
                os.path.join(REPO_ROOT, "include", "decoder.h"),
                os.path.join(REPO_ROOT, "include", "log.hpp"),
                os.path.join(BUILD_DIR, "libvideodec-c++.so")]


def _ffmpeg_prefix():
    cands = [
        os.environ.get("FFMPEG_ASCEND"),
        os.environ.get("ASCEND_FFMPEG_PREFIX"),
        "/app/ffmpeg-ascend",
        os.path.join(REPO_ROOT, "temp", "ffmpeg", "build", "ffmpeg-ascend"),
    ]
    for cand in cands:
        if cand and os.path.isdir(os.path.join(cand, "lib", "pkgconfig")):
            return cand
    return None


def _pkg_config_env():
    env = os.environ.copy()
    prefix = _ffmpeg_prefix()
    if prefix:
        pc = os.path.join(prefix, "lib", "pkgconfig")
        old = env.get("PKG_CONFIG_PATH", "")
        env["PKG_CONFIG_PATH"] = pc + (":" + old if old else "")
    return env


def _run_libs_env():
    env = os.environ.copy()
    parts = [BUILD_DIR]
    prefix = _ffmpeg_prefix()
    if prefix:
        parts.append(os.path.join(prefix, "lib"))
    toolkit = env.get("ASCEND_TOOLKIT_HOME", "/usr/local/Ascend/ascend-toolkit/latest")
    parts += [os.path.join(toolkit, "lib64"), os.path.join(toolkit, "runtime", "lib64")]
    old = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = ":".join(parts) + (":" + old if old else "")
    return env


def ensure_harness(force=False):
    """编译 test/bench_visionsdk.cpp（源码更新或产物缺失时）。"""
    if not force and os.path.isfile(HARNESS_BIN):
        bin_mtime = os.path.getmtime(HARNESS_BIN)
        if all(os.path.isfile(dep) and os.path.getmtime(dep) <= bin_mtime
               for dep in HARNESS_DEPS):
            return HARNESS_BIN
    if not os.path.isfile(os.path.join(BUILD_DIR, "libvideodec-c++.so")):
        sys.exit("未找到 build/libvideodec-c++.so，请先执行 bash build.sh cli")
    env = _pkg_config_env()
    modules = ["libavcodec", "libavformat", "libavutil", "libswscale"]
    try:
        cflags = subprocess.check_output(
            ["pkg-config", "--cflags"] + modules, env=env, text=True).split()
        libs = subprocess.check_output(
            ["pkg-config", "--libs"] + modules, env=env, text=True).split()
    except Exception as exc:  # noqa: BLE001
        sys.exit("pkg-config 获取 FFmpeg 失败: %s" % exc)
    os.makedirs(BUILD_DIR, exist_ok=True)
    cc = os.environ.get("CXX", "g++")
    cmd = ([cc, "-O2", "-std=c++14", "-I" + os.path.join(REPO_ROOT, "include")]
           + cflags + [HARNESS_SRC, "-L" + BUILD_DIR, "-lvideodec-c++"]
           + libs + ["-lpthread", "-ldl", "-Wl,-rpath," + BUILD_DIR,
                     "-o", HARNESS_BIN])
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if proc.returncode != 0:
        sys.exit("编译 bench_visionsdk 失败:\n$ %s\n%s" %
                 (" ".join(cmd), proc.stderr[-3000:]))
    return HARNESS_BIN


def parse_resize(spec):
    if not spec:
        return ""
    try:
        w, h = spec.lower().split("x")
        w, h = int(w), int(h)
    except Exception:  # noqa: BLE001
        sys.exit("--resize 需为 WxH，例如 1280x720")
    return "%dx%d" % (w, h)


def run_bench(args):
    harness = ensure_harness(force=args.rebuild)
    devices = [int(x) for x in args.devices.split(",") if x.strip() != ""]
    if not devices:
        sys.exit("--devices 为空")
    if args.parallel <= 0:
        sys.exit("--parallel 必须 > 0")
    resize = parse_resize(args.resize)

    env = _run_libs_env()
    env["PY_VIDEODEC_D2H_PINNED"] = "1" if args.pinned else "0"
    if args.pool_mb is not None:
        env["PY_VIDEODEC_PINNED_POOL_MB"] = str(args.pool_mb)

    sync_dir = tempfile.mkdtemp(prefix="visionsdk_bench_")
    procs = []
    try:
        for w in range(args.parallel):
            dev = devices[w % len(devices)]
            cmd = [harness, "--input", os.path.abspath(args.input),
                   "--device", str(dev), "--worker", str(w),
                   "--decode-mode", str(args.decode_mode),
                   "--window", str(args.window),
                   "--loops", str(args.loops),
                   "--sync-dir", sync_dir]
            if resize:
                cmd += ["--output", resize]
            if args.display_fps > 0:
                cmd += ["--display-fps", str(args.display_fps)]
            if args.device_jpeg:
                cmd += ["--device-jpeg", "--jpeg-quality", str(args.jpeg_quality)]
            if args.decode_mode == 2:
                cmd += ["--sparse-tail", str(args.sparse_tail)]
            procs.append((w, dev, subprocess.Popen(
                cmd, stdout=subprocess.PIPE, stderr=subprocess.PIPE,
                text=True, env=env)))

        # 等待所有 worker 完成 decoder open（或报错），再统一放行。
        ready_deadline = time.time() + args.open_timeout
        while time.time() < ready_deadline:
            markers = 0
            for name in os.listdir(sync_dir):
                if name.startswith("ready.") or name.startswith("error."):
                    markers += 1
            if markers >= args.parallel:
                break
            time.sleep(0.05)
        with open(os.path.join(sync_dir, "go"), "w") as f:
            f.write("go\n")

        timeout = args.timeout if args.timeout > 0 else (120 + max(args.window, 0))
        results = []
        for w, dev, proc in procs:
            try:
                out, err = proc.communicate(timeout=timeout)
            except subprocess.TimeoutExpired:
                proc.kill()
                out, err = proc.communicate()
                err = (err or "") + " timeout"
            rec = None
            for line in reversed((out or "").splitlines()):
                line = line.strip()
                if line.startswith("{"):
                    try:
                        rec = json.loads(line)
                        break
                    except Exception:  # noqa: BLE001
                        pass
            if rec is None:
                rec = {"worker": w, "device": dev, "frames": 0, "elapsed": 0.0,
                       "fps": 0.0, "width": 0, "height": 0,
                       "bytes_per_frame": 0.0, "d2h_bytes": 0.0, "loops": 0,
                       "decoder": "none", "hw": False, "errors": 1,
                       "error": (err or out or "no output")[-300:]}
            rec.setdefault("stderr_tail", (err or "")[-300:])
            results.append(rec)
    finally:
        shutil.rmtree(sync_dir, ignore_errors=True)

    total_frames = sum(r.get("frames", 0) for r in results)
    total_errors = sum(r.get("errors", 0) for r in results)
    elapsed = max([r.get("elapsed", 0.0) for r in results] or [0.0])
    d2h_bytes = sum(r.get("bytes_per_frame", 0.0) * r.get("frames", 0)
                    for r in results)
    by_device = {}
    for r in results:
        dev = str(r.get("device"))
        d = by_device.setdefault(dev, {"workers": 0, "frames": 0,
                                       "bytes": 0.0, "elapsed": 0.0})
        d["workers"] += 1
        d["frames"] += r.get("frames", 0)
        d["bytes"] += r.get("bytes_per_frame", 0.0) * r.get("frames", 0)
        d["elapsed"] = max(d["elapsed"], r.get("elapsed", 0.0))
    for dev, d in by_device.items():
        d["fps"] = d["frames"] / d["elapsed"] if d["elapsed"] > 0 else 0.0
        d["d2h_bytes_per_s"] = d["bytes"] / d["elapsed"] if d["elapsed"] > 0 else 0.0
        d.pop("bytes", None)

    summary = {
        "input": os.path.abspath(args.input),
        "devices": devices,
        "parallel": args.parallel,
        "window": args.window,
        "loops": args.loops,
        "decode_mode": args.decode_mode,
        "resize": resize or None,
        "display_fps": args.display_fps,
        "device_jpeg": bool(args.device_jpeg),
        "jpeg_quality": args.jpeg_quality if args.device_jpeg else None,
        "pinned": bool(args.pinned),
        "fps": total_frames / elapsed if elapsed > 0 else 0.0,
        "total_frames": total_frames,
        "elapsed": elapsed,
        "d2h_bytes_per_s": d2h_bytes / elapsed if elapsed > 0 else 0.0,
        "by_device": by_device,
        "errors": total_errors,
        "workers": results,
    }
    return summary


def main():
    ap = argparse.ArgumentParser(
        description="VisionSDK VDEC 吞吐基准（h264_visionsdk / h265_visionsdk）")
    ap.add_argument("--input", required=True, help="本地 mp4 样本")
    ap.add_argument("--devices", default="0", help="逗号分隔设备号，如 0,1 或 0,2")
    ap.add_argument("--parallel", type=int, default=8, help="总并行路数（轮询分配到设备）")
    ap.add_argument("--window", type=float, default=5.0,
                    help="每个 worker 的同步测量窗口秒数（0=按 --loops 循环全解）")
    ap.add_argument("--loops", type=int, default=1,
                    help="--window 0 时的循环解码次数")
    ap.add_argument("--decode-mode", type=int, default=0, help="0=全解 2=稀疏")
    ap.add_argument("--sparse-tail", type=int, default=-1, help="decode-mode=2 的 tail")
    ap.add_argument("--resize", default="", help="输出尺寸 WxH（VDEC 硬件 resize）")
    ap.add_argument("--display-fps", type=float, default=0.0,
                    help=">0 时在 D2H 前只输出约该帧率（OPT-115 验收）")
    ap.add_argument("--device-jpeg", action="store_true",
                    help="CLI 同款设备侧 JPEGE：只回传压缩 JPEG（OPT-114 验收）")
    ap.add_argument("--jpeg-quality", type=int, default=90,
                    help="--device-jpeg 质量 1..99（默认 90）")
    ap.add_argument("--pinned", action="store_true", default=True,
                    help="使用 pinned host buffer（默认开启）")
    ap.add_argument("--no-pinned", dest="pinned", action="store_false",
                    help="回退 pageable D2H（对比/排障）")
    ap.add_argument("--pool-mb", type=int, default=None,
                    help="pinned buffer 池上限 MB（默认 64，0=不复用）")
    ap.add_argument("--open-timeout", type=float, default=120.0)
    ap.add_argument("--timeout", type=float, default=0.0,
                    help="单 worker 超时秒数（0=按 window 自动）")
    ap.add_argument("--rebuild", action="store_true", help="强制重新编译 harness")
    ap.add_argument("--json", action="store_true", help="输出 JSON 汇总")
    args = ap.parse_args()

    s = run_bench(args)
    if args.json:
        print(json.dumps(s, ensure_ascii=False, indent=2))
        return 0 if s["errors"] == 0 else 1

    print("[bench] input=%s devices=%s parallel=%d window=%.1fs loops=%d "
          "resize=%s pinned=%s display_fps=%s device_jpeg=%s" % (
              s["input"], ",".join(str(d) for d in s["devices"]),
              s["parallel"], s["window"], s["loops"], s["resize"], s["pinned"],
              s["display_fps"], s["device_jpeg"]))
    print("[result] frames=%d elapsed=%.3fs fps=%.2f d2h=%.2f GB/s errors=%d" % (
        s["total_frames"], s["elapsed"], s["fps"],
        s["d2h_bytes_per_s"] / 1e9, s["errors"]))
    for dev, d in sorted(s["by_device"].items(), key=lambda kv: int(kv[0])):
        print("  dev%s(workers=%d) frames=%d fps=%.2f d2h=%.2f GB/s" % (
            dev, d["workers"], d["frames"], d["fps"],
            d["d2h_bytes_per_s"] / 1e9))
    for r in s["workers"]:
        if r.get("errors") or not r.get("hw"):
            print("  [warn] worker %s dev=%s errors=%s hw=%s decoder=%s %s" % (
                r.get("worker"), r.get("device"), r.get("errors"), r.get("hw"),
                r.get("decoder"), r.get("error", "")))
    return 0 if s["errors"] == 0 else 1


if __name__ == "__main__":
    sys.exit(main())
