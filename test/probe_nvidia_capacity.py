#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
probe_nvidia_capacity.py — NVIDIA RTX 平台 RTSP 硬解容量 / 延迟 / 内存探针
=====================================================================
基于 py_videodec（NVIDIA NVDEC h264_cuvid/hevc_cuvid 硬解）对真实 RTSP 流做：

  1) info      — 逐路码流信息：编码/分辨率/帧率/像素格式/GOP（关键帧间隔）/码率
  2) latency   — 端到端延迟：保存带 OSD 时间水印的帧，OCR 水印时间与保存墙钟比对；
                 同时给出“首帧出图耗时”与“单帧解码耗时”
  3) capacity  — 并发路数阶梯：N = 1,2,4,8,... 逐级开流，统计成功路数、每路交付
                 帧率、进程 RSS / 每路内存、CPU 占用、fd 数；找出稳定支持的最大路数
  4) all       — info + latency + capacity

约定：
  - 这是“稀疏取帧”场景的容量（decode_mode=2 只解关键帧 + sparse_tail，target_fps
    限速转 BGR），也正是本项目生产用法；可用 --decode-mode 0 测全量解码对比。
  - 内存以进程 VmRSS / VmHWM 计。NVDEC 硬解输出帧由 FFmpeg 分配/拷贝在进程内存，RSS 可反映；
    GPU/NVDEC 利用率与显存用 `nvidia-smi --query-gpu=...` 另行采样，本脚本在每级测量结束时
    追加采样一次（可用 --no-npu/--no-gpu 关闭）。
  - 端到端延迟包含：摄像头编码 + 网络 + 解复用缓冲 + NVDEC 解码 + 转 BGR，以 OSD 为准。
  - device_id 为 NVIDIA GPU 序号；channel_id 仅为旧 API 兼容（NVDEC 忽略）。

用法示例：
  # 1) 全部流的码流信息
  python3 test/probe_nvidia_capacity.py info --urls temp/rtsp_urls

  # 2) 单路端到端延迟（需 cv2 + rapidocr_onnxruntime，可用 --no-ocr 跳过 OCR）
  python3 test/probe_nvidia_capacity.py latency --url "rtsp://..." --saves 20 --device-id 0

  # 3) 并发容量阶梯（用同一路本地摄像头重复开，隔离网络带宽影响）
  python3 test/probe_nvidia_capacity.py capacity --url "rtsp://192.168.2.32:8554/..." \
      --channels 1,2,4,8,16 --duration 20 --target-fps 1

  # 4) 用清单里的 16 路不同流做容量阶梯，双 GPU 轮询
  python3 test/probe_nvidia_capacity.py capacity --urls temp/rtsp_urls \
      --channels 8,16,24 --devices 0,1 --duration 20

环境：
  export PYTHONPATH="$PWD/build:$PYTHONPATH"
  export LD_LIBRARY_PATH="/app/ffmpeg-nvidia/lib:${LD_LIBRARY_PATH:-}"
  FFPROBE 自动查找：FFMPEG_ROOT/bin → /app/ffmpeg-nvidia/bin → temp/ffmpeg/build/ffmpeg-nvidia/bin → PATH
"""

import argparse
import glob
import json
import os
import re
import statistics
import subprocess
import sys
import time

# 同目录工具（decoder_utils：并行开流参考实现）
sys.path.insert(0, os.path.dirname(os.path.abspath(__file__)))

BASE = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
FFMPEG_ROOT = os.environ.get("FFMPEG_ROOT", "")


def _find_ffprobe():
    cands = []
    if FFMPEG_ROOT:
        cands.append(os.path.join(FFMPEG_ROOT, "bin", "ffprobe"))
    cands += ["/app/ffmpeg-nvidia/bin/ffprobe",
              os.path.join(BASE, "temp/ffmpeg/build/ffmpeg-nvidia/bin/ffprobe")]
    for c in cands:
        if os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    return "ffprobe"


FFPROBE = _find_ffprobe()


# ---------------- 基础工具 ----------------
def read_proc_status():
    """返回进程级指标：RSS/HWM(KB)、线程数、fd 数、CPU 秒数。"""
    out = {"rss_kb": 0, "hwm_kb": 0, "threads": 0, "fds": 0, "cpu_s": 0.0}
    try:
        with open("/proc/self/status") as f:
            for line in f:
                if line.startswith("VmRSS:"):
                    out["rss_kb"] = int(line.split()[1])
                elif line.startswith("VmHWM:"):
                    out["hwm_kb"] = int(line.split()[1])
                elif line.startswith("Threads:"):
                    out["threads"] = int(line.split()[1])
    except OSError:
        pass
    try:
        out["fds"] = len(os.listdir("/proc/self/fd"))
    except OSError:
        pass
    try:
        with open("/proc/self/stat") as f:
            parts = f.read().split()
            out["cpu_s"] = (int(parts[13]) + int(parts[14])) / os.sysconf("SC_CLK_TCK")
    except (OSError, IndexError, ValueError):
        pass
    return out


def load_urls(path):
    urls = []
    with open(path) as f:
        for line in f:
            u = line.strip()
            if u and not u.startswith("#"):
                urls.append(u)
    return urls


def run_ffprobe(args, timeout=25):
    try:
        p = subprocess.run([FFPROBE, "-hide_banner", "-v", "error"] + args,
                           capture_output=True, text=True, timeout=timeout)
        return p.stdout, p.returncode
    except (subprocess.TimeoutExpired, FileNotFoundError) as exc:
        return "", str(exc)


def nvidia_gpu_usage(devices):
    """采样各 GPU 的利用率/显存（gpu_pct / vdec_pct / mem_pct）；失败返回 error。

    `utilization.decoder` 即 NVDEC 利用率（旧驱动可能不支持，则自动降级只采 GPU/显存）。
    """
    res = {dev: {"device_id": dev} for dev in devices}
    queries = [
        "index,utilization.gpu,utilization.decoder,utilization.memory,memory.used,memory.total",
        "index,utilization.gpu,utilization.memory,memory.used,memory.total",
    ]
    out = ""
    has_decoder = True
    for qi, q in enumerate(queries):
        try:
            p = subprocess.run(
                ["nvidia-smi", "--query-gpu=" + q,
                 "--format=csv,noheader,nounits"],
                capture_output=True, text=True, timeout=10)
        except (OSError, subprocess.TimeoutExpired) as exc:
            for dev in devices:
                res[dev]["error"] = str(exc)
            return res
        if p.returncode == 0 and p.stdout.strip():
            out = p.stdout
            has_decoder = (qi == 0)
            break
    if not out:
        for dev in devices:
            res[dev]["error"] = "nvidia-smi 查询失败"
        return res

    for line in out.splitlines():
        parts = [x.strip() for x in line.split(",")]
        if len(parts) < 5:
            continue
        try:
            idx = int(parts[0])
        except ValueError:
            continue
        if idx not in res:
            continue
        item = res[idx]
        try:
            item["gpu_pct"] = float(parts[1])
            off = 0
            if has_decoder and len(parts) >= 6:
                item["vdec_pct"] = float(parts[2])
                off = 1
            item["mem_pct"] = float(parts[2 + off])
            item["mem_used_mb"] = float(parts[3 + off])
            item["mem_total_mb"] = float(parts[4 + off])
        except (ValueError, IndexError):
            item["error"] = "解析 nvidia-smi 输出失败"
    for dev in devices:
        if "gpu_pct" not in res[dev] and "error" not in res[dev]:
            res[dev]["error"] = "nvidia-smi 未返回该 GPU"
    return res


# ---------------- 1) 码流信息 ----------------
def probe_stream_info(url):
    """单路：编码/分辨率/帧率/像素格式 + 6 秒包统计（GOP/码率/关键帧间隔）。"""
    r = {"url": url}
    out, _ = run_ffprobe([
        "-rtsp_transport", "tcp", "-timeout", "5000000",
        "-select_streams", "v:0", "-show_entries",
        "stream=codec_name,profile,width,height,pix_fmt,r_frame_rate,avg_frame_rate",
        "-of", "default=nw=1", url])
    for line in out.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            r[k.strip()] = v.strip()
    # avg_frame_rate 可能为 0/0，回退 r_frame_rate
    fps = _fps(r.get("avg_frame_rate", "0/1"))
    if fps <= 0:
        fps = _fps(r.get("r_frame_rate", "0/1"))
    r["nominal_fps"] = fps

    pk, _ = run_ffprobe([
        "-rtsp_transport", "tcp", "-timeout", "5000000",
        "-select_streams", "v:0", "-read_intervals", "%+6",
        "-show_entries", "packet=flags,size", "-of", "csv=p=0", url], timeout=30)
    keys = total = 0
    nbytes = 0
    for line in pk.splitlines():
        # ffprobe 4.1 的 csv 字段顺序是 size,flags（不是请求顺序）
        parts = [p for p in line.split(",") if p != ""]
        if not parts:
            continue
        total += 1
        if any("K" in p for p in parts):
            keys += 1
        for p in parts:
            if p.isdigit():
                nbytes += int(p)
                break
    r["packets_6s"] = total
    r["key_packets_6s"] = keys
    if total and keys:
        r["gop_packets"] = round(total / max(keys, 1), 1)
        r["gop_sec"] = round((r["gop_packets"]) / r["nominal_fps"], 2) if r["nominal_fps"] else None
    if total:
        r["bitrate_kbps"] = round(nbytes * 8 / 6000.0, 1)
    return r


def _fps(s):
    try:
        if "/" in s:
            n, d = s.split("/")
            return round(float(n) / float(d), 2) if float(d) else 0.0
        return round(float(s), 2)
    except (ValueError, ZeroDivisionError):
        return 0.0


def cmd_info(args):
    urls = _urls_from_args(args)
    print("idx | codec/profile        | res        | fps  | pix_fmt | GOP(s) | bitrate | url")
    rows = []
    for i, u in enumerate(urls, 1):
        r = probe_stream_info(u)
        rows.append(r)
        print("%3d | %-18s | %-10s | %-4s | %-7s | %-6s | %-7s | %s" % (
            i,
            "%s/%s" % (r.get("codec_name", "?"), r.get("profile", "?")),
            "%sx%s" % (r.get("width", "?"), r.get("height", "?")),
            r.get("nominal_fps", "?"),
            r.get("pix_fmt", "?"),
            r.get("gop_sec", "?"),
            ("%.0fk" % r["bitrate_kbps"]) if "bitrate_kbps" in r else "?",
            u))
    if args.json:
        with open(args.json, "w") as f:
            json.dump(rows, f, ensure_ascii=False, indent=2)
        print("\nJSON 写入", args.json)
    return rows


def _urls_from_args(args):
    if getattr(args, "url", None):
        return [args.url]
    path = getattr(args, "urls", None) or "temp/rtsp_urls"
    return load_urls(path)


def _apply_dec_log(args):
    """把 --dec-log 参数写到环境变量；VideoDecoder 构造时读取 NVIDIA_DEC_LOG*。"""
    mode = getattr(args, "dec_log", None)
    if not mode or mode == "off":
        return
    os.environ["NVIDIA_DEC_LOG"] = mode
    if getattr(args, "dec_log_file", None):
        os.environ["NVIDIA_DEC_LOG_FILE"] = args.dec_log_file
    if getattr(args, "dec_log_interval", None):
        os.environ["NVIDIA_DEC_LOG_INTERVAL"] = str(args.dec_log_interval)
    if getattr(args, "dec_log_sample", None):
        os.environ["NVIDIA_DEC_LOG_SAMPLE"] = str(args.dec_log_sample)
    if getattr(args, "dec_log_slow_ms", None):
        os.environ["NVIDIA_DEC_LOG_SLOW_MS"] = str(args.dec_log_slow_ms)
    print("[dec-log] NVIDIA_DEC_LOG=%s file=%s interval=%s sample=%s slow_ms=%s" % (
        mode, os.environ.get("NVIDIA_DEC_LOG_FILE", "(stderr)"),
        os.environ.get("NVIDIA_DEC_LOG_INTERVAL", "default"),
        os.environ.get("NVIDIA_DEC_LOG_SAMPLE", "default"),
        os.environ.get("NVIDIA_DEC_LOG_SLOW_MS", "default")))


# ---------------- 2) 延迟 ----------------
def import_decoder():
    import py_videodec  # noqa: E402
    return py_videodec


def load_ocr():
    try:
        import cv2  # noqa: F401
        from rapidocr_onnxruntime import RapidOCR
        return RapidOCR()
    except Exception as exc:  # noqa: BLE001
        print("[latency] 无法加载 OCR（%s），跳过端到端延迟，仅报首帧/解码耗时。" % exc)
        return None


_OSD_RE = re.compile(r"(\d{2})\s*[:：]\s*(\d{2})\s*[:：]\s*(\d{2})")


def ocr_osd(ocr, image_path):
    import cv2
    img = cv2.imread(image_path)
    if img is None:
        return None
    h, w = img.shape[:2]
    crop = img[0:int(h * 0.12), 0:w]
    # 缩小到宽 960 再 OCR：1080p 原尺寸 OCR 在本机约 4-5s，缩小后 ~0.5-1s。
    if crop.shape[1] > 960:
        scale = 960.0 / crop.shape[1]
        crop = cv2.resize(crop, (960, max(1, int(crop.shape[0] * scale))))
    res, _ = ocr(crop)
    if not res:
        return None
    txt = " ".join(seg[1] for seg in res)
    m = _OSD_RE.search(txt)
    if not m:
        return None
    hh, mm, ss = (int(x) for x in m.groups())
    return hh * 3600 + mm * 60 + ss


def cmd_latency(args):
    pysv = import_decoder()
    ocr = None if args.no_ocr else load_ocr()
    outdir = args.save_dir or "temp/latency_shots"
    os.makedirs(outdir, exist_ok=True)

    base = read_proc_status()
    t_open0 = time.time()
    dec = pysv.RtspDecoder(args.url, decoder_type=0, timeout_reconnect=50,
                           target_fps=args.target_fps, only_key_frame=0,
                           device_id=args.device_id,
                           decode_mode=args.decode_mode,
                           sparse_tail=args.sparse_tail)
    open_cost = time.time() - t_open0
    decoder_name = dec.decoder_name()
    used_hw = bool(dec.used_hw())

    print("[latency] 解码器=%s 硬解=%s 打开耗时=%.2fs" % (
        decoder_name, used_hw, open_cost))

    try:
        import cv2
    except ImportError:
        cv2 = None
    if cv2 is None:
        print("[latency] 未安装 cv2，跳过存图/OCR，仅统计首帧与 decode_frame 耗时")
        ocr = None
    samples = []
    first_frame_cost = None
    decode_costs = []
    t_start = time.time()
    i = 0
    while i < args.saves and time.time() - t_start < args.timeout:
        t0 = time.time()
        frame = dec.decode_frame()
        cost = time.time() - t0
        if frame is None:
            continue
        decode_costs.append(cost)
        if first_frame_cost is None:
            first_frame_cost = cost
        # 用 BGR numpy 写图，保存时刻即“本机拿到该帧”的墙钟
        wall = time.time()
        if cv2 is not None:
            name = os.path.join(outdir, "shot_%03d_%d.jpg" % (i, int(wall * 1000)))
            cv2.imwrite(name, frame)
            samples.append({"file": name, "wall": wall})
        else:
            samples.append({"file": None, "wall": wall})
        i += 1
        # 按采集间隔推进（-f 语义：每 interval 秒存一张）
        dt = (time.time() - t0)
        if args.interval > dt:
            time.sleep(args.interval - dt)

    dec.release()
    after = read_proc_status()

    lat = []
    if ocr:
        for s in samples:
            osd = ocr_osd(ocr, s["file"])
            if osd is None:
                continue
            # 绝对时间差（秒）：本机墙钟 - 画面 OSD 秒。
            # OSD 为摄像头时钟的“秒取整”，所以 raw = 真实延迟 + 摄像头时钟偏差
            #   + 秒内相位 [0,1)。多帧均值可把秒内相位平均掉。
            lt = time.localtime(s["wall"])
            wall_sec = lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec + \
                (s["wall"] - int(s["wall"]))
            lat.append(wall_sec - osd)
    print("\n[latency] 采样 %d 帧，首帧耗时=%.3fs，平均 decode_frame=%.3fs，进程 RSS=%.0fMB" % (
        len(samples), first_frame_cost or 0,
        statistics.mean(decode_costs) if decode_costs else 0,
        after["rss_kb"] / 1024.0))
    result = {
        "url": args.url, "decoder": decoder_name, "used_hw": used_hw,
        "device_id": args.device_id,
        "open_cost_s": open_cost, "first_frame_s": first_frame_cost,
        "decode_frame_mean_s": statistics.mean(decode_costs) if decode_costs else None,
        "samples": len(samples), "rss_mb": after["rss_kb"] / 1024.0,
        "rss_delta_mb": (after["rss_kb"] - base["rss_kb"]) / 1024.0,
        "decode_mode": args.decode_mode,
    }
    if lat:
        mean_raw = statistics.mean(lat)
        # OSD 秒取整 → raw ∈ [L+offset, L+offset+1)，均值在中点。
        est = mean_raw - 0.5
        result.update({
            "e2e_raw_mean_s": round(mean_raw, 3),
            "e2e_latency_est_ms": round(est * 1000.0),
            "e2e_raw_min_s": round(min(lat), 3),
            "e2e_raw_max_s": round(max(lat), 3),
            "e2e_samples": len(lat),
            "note": "含摄像头时钟偏差；同源不同模式的相对差异可靠",
        })
        print("[latency] 端到端(OSD) 估计≈%.0fms（raw 均值 %.0fms，区间 %.0f..%.0fms，n=%d，含摄像头时钟偏差）" % (
            est * 1000.0, mean_raw * 1000.0, min(lat) * 1000.0, max(lat) * 1000.0, len(lat)))
    else:
        print("[latency] 未获得 OSD 样本（无 OCR / 画面无水印 / 识别失败）。")
    if args.json:
        with open(args.json, "w") as f:
            json.dump(result, f, ensure_ascii=False, indent=2)
        print("JSON 写入", args.json)
    return result


# ---------------- 3) 并发容量 ----------------
def cmd_capacity(args):
    import threading

    pysv = import_decoder()
    urls = _urls_from_args(args)
    levels = [int(x) for x in args.channels.split(",") if x.strip()]
    devices = [int(x) for x in args.devices.split(",") if x.strip()] or [0]
    duration = args.duration
    proc_baseline = read_proc_status()   # 进程基线（import 之后、开流之前）

    print("[capacity] 输入流 %d 路；阶梯 %s；devices=%s；每级 warmup %.1fs + 测量 %.1fs；"
          "decode_mode=%s target_fps=%s"
          % (len(urls), levels, args.devices, args.warmup, duration,
             args.decode_mode, args.target_fps))

    results = []
    for n in levels:
        t_open_ms = int(time.time() * 1000)
        t_open0 = time.time()
        # 并行开流（参考实现见 decoder_utils.open_many）：
        # 单路构造含打开 RTSP + 读流信息 + 初始化 NVDEC，构造期已释放 GIL，
        # 线程并发可线性加速。channel_id 仅为旧 API 兼容（NVDEC 忽略）。
        open_urls = [urls[k % len(urls)] for k in range(n)]
        from decoder_utils import open_many
        decoders, errors = open_many(
            open_urls, decoder_type=0, timeout_reconnect=50,
            target_fps=args.target_fps, only_key_frame=False,
            device_id=devices, channel_id="auto",
            decode_mode=args.decode_mode, sparse_tail=args.sparse_tail)
        opened = len(decoders)
        failed = len(errors)
        hw = sum(1 for d in decoders if d.used_hw())
        for k, (u, exc) in enumerate(errors[:3]):
            print("  [open-fail] #%d %s" % (k, exc))
        open_cost = time.time() - t_open0
        after_open = read_proc_status()
        cpu_at_open = after_open["cpu_s"]

        time.sleep(args.warmup)

        # 每路一个消费线程（贴近生产：各通道独立取帧；模块内部释放 GIL）。
        counts = [0] * len(decoders)
        errors = [0] * len(decoders)
        lock = threading.Lock()
        stop = [False]

        def consume(i):
            while not stop[0]:
                try:
                    f = decoders[i].decode_frame()
                    if f is not None:
                        with lock:
                            counts[i] += 1
                except Exception:  # noqa: BLE001
                    with lock:
                        errors[i] += 1
                    return

        threads = [threading.Thread(target=consume, args=(i,), daemon=True)
                   for i in range(len(decoders))]
        t_measure_start_ms = int(time.time() * 1000)
        t0 = time.time()
        cpu_at_start = read_proc_status()["cpu_s"]
        for t in threads:
            t.start()
        try:
            while time.time() - t0 < duration:
                time.sleep(0.2)
        finally:
            elapsed = time.time() - t0
            t_measure_end_ms = int(time.time() * 1000)
            # 释放前采样：线程数 / fd / RSS / CPU / 设备利用率均为“运行中”状态
            after = read_proc_status()
            gpu = {} if args.no_npu else nvidia_gpu_usage(devices)
            stop[0] = True
            for d in decoders:
                try:
                    d.release()
                except Exception:  # noqa: BLE001
                    pass
            for t in threads:
                t.join(timeout=5.0)

        delivered = [c / elapsed for c in counts]
        ok = sum(1 for c in delivered if c >= args.min_fps)
        rss_per = (after["rss_kb"] - proc_baseline["rss_kb"]) / 1024.0 / max(opened, 1)
        cpu_used = after["cpu_s"] - cpu_at_start
        row = {
            "channels": n, "opened": opened, "failed": failed, "hw": hw,
            "devices": devices, "gpu": gpu,
            "t_open_ms": t_open_ms,
            "t_measure_start_ms": t_measure_start_ms,
            "t_measure_end_ms": t_measure_end_ms,
            "t_release_ms": int(time.time() * 1000),
            "open_cost_s": round(open_cost, 2),
            "elapsed_s": round(elapsed, 2),
            "fps_mean": round(statistics.mean(delivered), 2) if delivered else 0,
            "fps_min": round(min(delivered), 2) if delivered else 0,
            "fps_max": round(max(delivered), 2) if delivered else 0,
            "channels_meeting_fps": ok,
            "decode_errors": sum(errors),
            "rss_mb": round(after["rss_kb"] / 1024.0, 1),
            "hwm_mb": round(after["hwm_kb"] / 1024.0, 1),
            "rss_per_channel_mb": round(rss_per, 1),
            "rss_after_open_mb": round(after_open["rss_kb"] / 1024.0, 1),
            "fds": after["fds"], "threads": after["threads"],
            "cpu_pct": round(100.0 * cpu_used / max(elapsed, 0.01), 1),
        }
        vdec_txt = ", ".join(
            "gpu%s GPU=%s%%/NVDEC=%s%%/MEM=%s%%" % (
                d, gpu[d].get("gpu_pct", "?"), gpu[d].get("vdec_pct", "?"),
                gpu[d].get("mem_pct", "?")) for d in devices
            if d in gpu and "gpu_pct" in gpu[d])
        results.append(row)
        print("  N=%-3d 开流 %d/%d (硬解 %d) | fps 均 %.2f (%.2f..%.2f) | 达标 %d/%d | "
              "开流 %.1fs | RSS %.0fMB (每路 %.1fMB) HWM %.0fMB | fd %d thr %d | CPU %.0f%%%s"
              % (n, opened, n, hw, row["fps_mean"], row["fps_min"], row["fps_max"],
                 ok, opened, open_cost, row["rss_mb"], rss_per, row["hwm_mb"],
                 row["fds"], row["threads"], row["cpu_pct"],
                 (" | " + vdec_txt) if vdec_txt else ""))

        row["t_release_ms"] = int(time.time() * 1000)
        time.sleep(1.0)   # 等析构/回收
        rel = read_proc_status()
        print("    释放后 RSS=%.0fMB fd=%d" % (rel["rss_kb"] / 1024.0, rel["fds"]))

    if args.json:
        with open(args.json, "w") as f:
            json.dump({"baseline_rss_mb": round(proc_baseline["rss_kb"] / 1024.0, 1),
                       "devices": devices, "levels": results}, f, ensure_ascii=False, indent=2)
        print("\nJSON 写入", args.json)
    return results


def cmd_latency_frames(args):
    """对已有截图目录做 OSD 延迟分析（供 C++ 探针/官方库存图复用）。

    文件名需包含 10 或 13 位保存墙钟（秒 / 毫秒），如 shot_000_1796984646123.jpg。
    """
    ocr = load_ocr()
    if not ocr:
        print("[latency-frames] 无 OCR，退出。")
        return None
    files = sorted(glob.glob(os.path.join(args.dir, "*.jpg")))
    if not files:
        print("[latency-frames] 目录下没有 .jpg：", args.dir)
        return None
    lat = []
    names = []
    for path in files:
        m = re.search(r"_(\d{10,13})\.[A-Za-z]+$", os.path.basename(path))
        if m:
            ms = int(m.group(1))
            if len(m.group(1)) == 10:
                ms *= 1000
        else:
            ms = int(os.path.getmtime(path) * 1000)
        osd = ocr_osd(ocr, path)
        if osd is None:
            continue
        wall = time.localtime(ms / 1000.0)
        wall_sec = wall.tm_hour * 3600 + wall.tm_min * 60 + wall.tm_sec + \
            (ms % 1000) / 1000.0
        lat.append(wall_sec - osd)
        names.append(os.path.basename(path))
    if not lat:
        print("[latency-frames] 未识别到 OSD 时间（画面无水印/OCR 失败）。")
        return None
    mean_raw = statistics.mean(lat)
    est = mean_raw - 0.5
    result = {
        "dir": args.dir, "samples": len(lat),
        "e2e_raw_mean_s": round(mean_raw, 3),
        "e2e_latency_est_ms": round(est * 1000.0),
        "e2e_raw_min_s": round(min(lat), 3),
        "e2e_raw_max_s": round(max(lat), 3),
        "note": "含摄像头时钟偏差；同源不同实现的相对差异可靠",
    }
    print("[latency-frames] n=%d 端到端(OSD) 估计≈%.0fms（raw 均值 %.0fms，区间 %.0f..%.0fms）"
          % (len(lat), est * 1000.0, mean_raw * 1000.0, min(lat) * 1000.0, max(lat) * 1000.0))
    if args.json:
        with open(args.json, "w") as f:
            json.dump(result, f, ensure_ascii=False, indent=2)
        print("JSON 写入", args.json)
    return result


# ---------------- main ----------------
def main():
    ap = argparse.ArgumentParser(description="NVIDIA RTX RTSP 硬解容量/延迟/内存探针")
    sub = ap.add_subparsers(dest="cmd", required=True)

    def add_common(p):
        p.add_argument("--url", help="单个 RTSP URL")
        p.add_argument("--urls", help="URL 清单文件（每行一个），默认 temp/rtsp_urls")
        p.add_argument("--json", help="结果写入 JSON 文件")
        p.add_argument("--dec-log", choices=["off", "summary", "frames"], default="off",
                       help="打开解码诊断日志 NVIDIA_DEC_LOG（off/summary/frames，默认 off）")
        p.add_argument("--dec-log-file", default=None,
                       help="诊断日志输出文件（追加写）；不指定则按 NVIDIA_DEC_LOG_FILE/默认 stderr")
        p.add_argument("--dec-log-interval", type=float, default=None,
                       help="summary 周期秒（透传 NVIDIA_DEC_LOG_INTERVAL）")
        p.add_argument("--dec-log-sample", type=int, default=None,
                       help="frames 模式每 N 帧输出一条（透传 NVIDIA_DEC_LOG_SAMPLE）")
        p.add_argument("--dec-log-slow-ms", type=float, default=None,
                       help="慢帧阈值 ms（透传 NVIDIA_DEC_LOG_SLOW_MS）")

    p_info = sub.add_parser("info", help="逐路码流信息")
    add_common(p_info)

    p_lat = sub.add_parser("latency", help="端到端延迟（OSD OCR）")
    add_common(p_lat)
    p_lat.add_argument("--saves", type=int, default=20, help="保存/测样张数")
    p_lat.add_argument("--interval", type=float, default=0.2,
                       help="采帧间隔秒（非 1s 整数倍才能去除 OSD 秒量化模糊，默认 0.2）")
    p_lat.add_argument("--timeout", type=float, default=120.0)
    p_lat.add_argument("--target-fps", type=float, default=0.0,
                       help="后台转 BGR 限速（0=不限，建议 0 以便高频采样）")
    p_lat.add_argument("--device-id", type=int, default=0,
                       help="NVIDIA GPU 序号（默认 0）")
    p_lat.add_argument("--decode-mode", type=int, default=2)
    p_lat.add_argument("--sparse-tail", type=int, default=-1)
    p_lat.add_argument("--save-dir")
    p_lat.add_argument("--no-ocr", action="store_true")

    p_cap = sub.add_parser("capacity", help="并发路数阶梯")
    add_common(p_cap)
    p_cap.add_argument("--channels", default="1,2,4,8,16", help="逗号分隔的路数阶梯")
    p_cap.add_argument("--devices", default="0",
                       help="逗号分隔的 GPU 序号列表，按顺序轮询分配（默认 0；如 0,1）")
    p_cap.add_argument("--no-npu", "--no-gpu", dest="no_npu", action="store_true",
                       help="不在每级结束时用 nvidia-smi 采样 GPU/NVDEC 利用率")
    p_cap.add_argument("--duration", type=float, default=15.0, help="每级测量秒数")
    p_cap.add_argument("--warmup", type=float, default=3.0, help="每级预热秒数")
    p_cap.add_argument("--target-fps", type=float, default=1.0,
                       help="每路目标交付帧率（0=不限速）")
    p_cap.add_argument("--decode-mode", type=int, default=2,
                       help="0=全解 1=跳B 2=仅关键帧稀疏")
    p_cap.add_argument("--sparse-tail", type=int, default=-1)
    p_cap.add_argument("--min-fps", type=float, default=0.8,
                       help="判定该路达标的每路帧率下限")

    p_latf = sub.add_parser("latency-frames", help="对已有截图目录做 OSD 延迟分析")
    p_latf.add_argument("--dir", required=True, help="截图目录（文件名含 10/13 位墙钟）")
    p_latf.add_argument("--json", help="结果写入 JSON 文件")

    args = ap.parse_args()
    _apply_dec_log(args)
    if args.cmd == "latency" and not args.url:
        ap.error("latency 模式需要 --url")
    if args.cmd == "info":
        cmd_info(args)
    elif args.cmd == "latency":
        cmd_latency(args)
    elif args.cmd == "latency-frames":
        cmd_latency_frames(args)
    else:
        cmd_capacity(args)


if __name__ == "__main__":
    main()
