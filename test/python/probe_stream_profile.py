#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
probe_stream_profile.py — 单路 RTSP 码流指纹 + 能力/延迟诊断
============================================================
输入一个 RTSP，自动输出：
  codec / profile / pix_fmt / 分辨率 / 标称fps / 关键帧间隔(GOP秒 + GOP帧) /
  B帧占比 / 实际帧率 + 抖动 / 是否硬解 / 单路延迟 / 建议配置

判断依据：
  - ffprobe：静态码流参数、包级关键帧间隔(GOP)、帧类型(I/P/B)
  - py_jetson_decoder：能否 nvmpi 硬解、真实交付帧率、帧间隔抖动
  - cv2 + rapidocr（可选）：读画面水印算端到端延迟；无水印/无 OCR 自动跳过

用法（容器内，PYTHONPATH 需指向 py_jetson_decoder；LD_LIBRARY_PATH 含 FFmpeg lib）：
  python3 probe_stream_profile.py "rtsp://user:pass@host:port/path"
  python3 probe_stream_profile.py "URL" --target-fps 2 --sample-sec 8 --measure-sec 5
  python3 probe_stream_profile.py "URL" --no-ocr          # 不测延迟
  python3 probe_stream_profile.py "URL" --json            # 机器可读输出

ffprobe 自动定位顺序：--ffprobe / 环境 FFPROBE / FFMPEG_ROOT/bin / 仓库内自编 /
常见绝对路径 / PATH。
"""

import argparse
import json
import os
import re
import shutil
import statistics
import subprocess
import sys
import time

# ---------------- ffprobe 定位 ----------------
def find_ffprobe(explicit):
    cands = []
    if explicit:
        cands.append(explicit)
    if os.environ.get("FFPROBE"):
        cands.append(os.environ["FFPROBE"])
    root = os.environ.get("FFMPEG_ROOT")
    if root:
        cands.append(os.path.join(root, "bin", "ffprobe"))
    here = os.path.dirname(os.path.abspath(__file__))
    repo = os.path.dirname(os.path.dirname(here))
    cands += [
        os.path.join(repo, "temp/ffmpeg/build/ffmpeg-nvmpi/bin/ffprobe"),
        "/work/temp/ffmpeg/build/ffmpeg-nvmpi/bin/ffprobe",
        "/home/nvidia/jack/jetson-ffmpeg/build/install/bin/ffprobe",
    ]
    w = shutil.which("ffprobe")
    if w:
        cands.append(w)
    for c in cands:
        if c and os.path.isfile(c) and os.access(c, os.X_OK):
            return c
    return None


def ensure_ffprobe_libs(ffprobe):
    """若 ffprobe 同级有 ../lib，补进 LD_LIBRARY_PATH，避免 libav* 找不到。"""
    lib = os.path.join(os.path.dirname(os.path.dirname(ffprobe)), "lib")
    if os.path.isdir(lib):
        cur = os.environ.get("LD_LIBRARY_PATH", "")
        if lib not in cur.split(":"):
            os.environ["LD_LIBRARY_PATH"] = lib + (":" + cur if cur else "")


def run(cmd, timeout):
    try:
        p = subprocess.run(cmd, capture_output=True, text=True, timeout=timeout,
                           errors="replace")
        return p.stdout, p.stderr, p.returncode
    except subprocess.TimeoutExpired:
        return "", "timeout", -1
    except Exception as exc:  # noqa: BLE001
        return "", str(exc), -1


# ---------------- 解析工具 ----------------
TS_RE = re.compile(r"(\d{1,2})[:：](\d{2})[:：](\d{2})(?:[.,](\d{1,3}))?")


def parse_hms(text):
    """从 OCR 文本取一天内秒数。
    优先选【带毫秒】的 HH:MM:SS.mmm（同步水印通常带 ms；画面里可能还有另一个
    未校时的日期时钟，不能误取）；没有再退回无毫秒的 HH:MM:SS。"""
    if not text:
        return None
    t = re.sub(r"\s+", "", text).replace("O", "0").replace("o", "0")
    t = t.replace("l", "1").replace("I", "1").replace("|", "1")
    best_ms = None
    best_any = None
    for mm in TS_RE.finditer(t):
        h, mi, s, frac = mm.groups()
        h, mi, s = int(h), int(mi), int(s)
        if h > 23 or mi > 59 or s > 59:
            continue
        ms = int((frac or "0").ljust(3, "0")[:3])
        val = h * 3600 + mi * 60 + s + ms / 1000.0
        if frac:
            best_ms = val
        best_any = val
    return best_ms if best_ms is not None else best_any


def pct(vals, p):
    if not vals:
        return 0.0
    s = sorted(vals)
    k = max(0, min(len(s) - 1, int(round(p / 100.0 * (len(s) - 1)))))
    return s[k]


# ---------------- ffprobe：静态参数 ----------------
def probe_static(ffprobe, url):
    fields = ("codec_name,profile,width,height,pix_fmt,field_order,"
              "r_frame_rate,avg_frame_rate,bit_rate,color_range,color_space,"
              "color_transfer,color_primaries")
    cmd = [ffprobe, "-v", "error", "-rtsp_transport", "tcp", "-select_streams", "v:0",
           "-show_entries", "stream=" + fields, "-of", "default=nw=1", url]
    out, err, rc = run(cmd, timeout=25)
    d = {}
    for line in out.splitlines():
        if "=" in line:
            k, v = line.split("=", 1)
            d[k.strip()] = v.strip()
    if not d:
        d["_error"] = (err or "无输出").strip()[:200]
    return d


# ---------------- ffprobe：关键帧间隔 / 包率 ----------------
def probe_packets(ffprobe, url, sample_sec):
    cmd = [ffprobe, "-v", "error", "-rtsp_transport", "tcp", "-select_streams", "v:0",
           "-show_packets", "-read_intervals", "%%+%g" % sample_sec,
           "-show_entries", "packet=pts_time,flags", "-of", "csv=p=0", url]
    out, err, rc = run(cmd, timeout=sample_sec + 20)
    pts, keys = [], []
    for line in out.splitlines():
        parts = line.strip().split(",")
        if len(parts) < 2:
            continue
        try:
            t = float(parts[0])
        except ValueError:
            continue
        pts.append(t)
        if "K" in parts[1]:
            keys.append(t)
    res = {"packets": len(pts), "keys": len(keys)}
    if len(pts) >= 2 and pts[-1] > pts[0]:
        res["fps_pts"] = len(pts) / (pts[-1] - pts[0])
    if len(keys) >= 2:
        deltas = [b - a for a, b in zip(keys, keys[1:]) if b > a]
        if deltas:
            gop = statistics.median(deltas)
            res["gop_sec"] = gop
            res["gop_min"] = min(deltas)
            res["gop_max"] = max(deltas)
            res["keyframe_rate"] = 1.0 / gop if gop > 0 else 0.0
            res["gop_irregular"] = (max(deltas) - min(deltas)) > max(0.2 * gop, 0.15)
    return res


# ---------------- ffprobe：帧类型（B 帧占比） ----------------
def probe_frames(ffprobe, url, sample_sec=3):
    cmd = [ffprobe, "-v", "error", "-rtsp_transport", "tcp", "-select_streams", "v:0",
           "-show_frames", "-read_intervals", "%%+%g" % sample_sec,
           "-show_entries", "frame=pict_type", "-of", "csv=p=0", url]
    out, err, rc = run(cmd, timeout=sample_sec + 20)
    cnt = {"I": 0, "P": 0, "B": 0, "other": 0}
    for line in out.splitlines():
        t = line.strip()
        if t in ("I", "P", "B"):
            cnt[t] += 1
        elif t:
            cnt["other"] += 1
    total_dec = cnt["I"] + cnt["P"] + cnt["B"]
    if total_dec == 0:
        return {"_error": (err or "无帧输出").strip()[:150]}
    return {"I": cnt["I"], "P": cnt["P"], "B": cnt["B"],
            "b_ratio": cnt["B"] / float(total_dec), "frames": total_dec}


# ---------------- py 模块：硬解 / 真实帧率 / 抖动 ----------------
def probe_module(url, measure_sec):
    r = {"ok": False}
    try:
        import py_jetson_decoder
    except Exception as exc:  # noqa: BLE001
        r["error"] = "import py_jetson_decoder 失败: %s" % exc
        return r
    r["module"] = py_jetson_decoder.__file__
    try:
        d = py_jetson_decoder.RtspDecoder(url, 0, 50, 0.0, 0, 0, decode_mode=0)
    except Exception as exc:  # noqa: BLE001
        r["error"] = "打开解码器失败: %s" % exc
        return r
    r["ok"] = True
    r["hw"] = bool(d.used_hw())
    r["decoder"] = d.decoder_name()
    t0 = time.time()
    last = None
    frames = 0
    gaps = []
    first = None
    while time.time() - t0 < measure_sec:
        f = d.decode_frame()
        now = time.time()
        if f is None:
            time.sleep(0.005)
            continue
        if first is None:
            first = now - t0
        if last is not None:
            gaps.append(now - last)
        last = now
        frames += 1
    el = time.time() - t0
    r["actual_fps"] = frames / el if el > 0 else 0.0
    r["first_frame_sec"] = first
    if gaps:
        r["gap_p50_ms"] = pct(gaps, 50) * 1000
        r["gap_p95_ms"] = pct(gaps, 95) * 1000
    try:
        d.release()
    except Exception:  # noqa: BLE001
        pass
    return r


# ---------------- 可选：水印 OCR 端到端延迟 ----------------
def probe_latency(url, target_fps, dur):
    try:
        import cv2
        from rapidocr_onnxruntime import RapidOCR
        import py_jetson_decoder
    except Exception as exc:  # noqa: BLE001
        return {"skipped": "无 cv2/rapidocr 或模块: %s" % exc}
    try:
        d = py_jetson_decoder.RtspDecoder(url, 0, 50, float(target_fps), 0, 0,
                                          decode_mode=2)
    except Exception as exc:  # noqa: BLE001
        return {"skipped": "打开失败: %s" % exc}
    ocr = RapidOCR(det_limit_side_len=736, det_limit_type="max",
                   intra_op_num_threads=2)
    samples = []
    t0 = time.time()
    while time.time() - t0 < dur:
        f = d.decode_frame()
        if f is None:
            time.sleep(0.02)
            continue
        h, w = f.shape[:2]
        y1 = min(h, max(60, int(h * 0.12)))   # 全宽顶部区域，兼容左右/长短 OSD
        roi = cv2.resize(f[0:y1, 0:w], None, fx=2, fy=2, interpolation=cv2.INTER_CUBIC)
        try:
            res, _ = ocr(roi)
        except Exception:  # noqa: BLE001
            continue
        text = " ".join(r[1] for r in res) if res else ""
        osd = parse_hms(text)
        if osd is None:
            continue
        now = time.time()
        lt = time.localtime(now)
        sod = lt.tm_hour * 3600 + lt.tm_min * 60 + lt.tm_sec + (now - int(now))
        lat = sod - osd
        if lat > 43200:
            lat -= 86400
        elif lat < -43200:
            lat += 86400
        samples.append(lat * 1000.0)
    try:
        d.release()
    except Exception:  # noqa: BLE001
        pass
    if not samples:
        return {"skipped": "未识别到 OSD 时间戳（可能无水印/格式不支持）"}
    drift = None
    if len(samples) >= 9:
        k = max(3, len(samples) // 3)
        drift = sum(samples[-k:]) / k - sum(samples[:k]) / k
    return {"n": len(samples), "p50_ms": pct(samples, 50),
            "p95_ms": pct(samples, 95), "max_ms": max(samples),
            "drift_ms": drift}


# ---------------- 建议配置 ----------------
def recommend(st, pk, fr, mod, target_fps):
    width = int(st.get("width", 0) or 0)
    height = int(st.get("height", 0) or 0)
    pix = st.get("pix_fmt", "?")
    profile = st.get("profile", "?")
    field = st.get("field_order", "progressive")
    gop = pk.get("gop_sec")
    kf_rate = pk.get("keyframe_rate")
    b_ratio = fr.get("b_ratio")
    hw = mod.get("hw")

    notes = []
    warnings = []
    rec = {"transport": "tcp"}

    # 每路内存估算：nvmpi ~ 32 输出缓冲 + ~13 capture，按 yuv420p 帧大小折算
    if width and height:
        frame_mb = width * height * 1.5 / 1e6
        rec["mem_per_ch_mb"] = int(round(frame_mb * 45))

    # 硬解能力
    if hw is False:
        warnings.append("未走 nvmpi 硬解（软解）→ CPU 占用高、并发低，检查 pix_fmt/profile 是否支持")
    elif hw is None:
        warnings.append("未能验证硬解（模块打开失败，见上方错误）")

    # 位深/色度
    if pix and pix not in ("yuv420p", "yuvj420p", "nv12"):
        warnings.append("像素格式 %s 可能不被 nvmpi 支持（常见 10bit/4:2:2），需实测" % pix)
    if profile and ("10" in profile.lower()):
        warnings.append("profile=%s 疑似 10bit，nvmpi 兼容性需确认" % profile)

    # 隔行
    if field and field not in ("progressive", "unknown", "?"):
        warnings.append("field_order=%s（隔行），画面可能有梳状条纹，需反交错或请相机改逐行" % field)

    # 稀疏解码可行性
    sparse_ok = True
    if gop is None:
        sparse_ok = False
        warnings.append("未测到周期性关键帧（可能无 IDR / 智能编码 / 纯 intra-refresh）→ 不能用稀疏解码")
    else:
        rec["gop_sec"] = round(gop, 3)
        if pk.get("fps_pts") and pk["fps_pts"] > 0:
            rec["gop_frames"] = int(round(gop * pk["fps_pts"]))
        rec["keyframe_rate"] = round(kf_rate, 3)
        if pk.get("gop_irregular"):
            warnings.append("关键帧间隔不规律（%.2f~%.2fs），稀疏 tail 以中位数近似" %
                            (pk.get("gop_min", 0), pk.get("gop_max", 0)))
        if kf_rate and kf_rate < target_fps:
            notes.append("关键帧率 %.2f/s < 目标 %.1ffps，需靠 tail 补帧" % (kf_rate, target_fps))
        if gop > 5.0:
            sparse_ok = False
            warnings.append("GOP=%.1fs 过长，稀疏解码需解很多帧、收益低，建议请相机改 I 帧间隔≤2s 或走全解" % gop)

    if sparse_ok:
        rec["decode_mode"] = 2
        rec["sparse_tail"] = "auto (-1)"
        rec["target_fps"] = target_fps
        if gop:
            # auto: N=ceil(target*GOP)+1, tail=N-1
            import math
            n = int(math.ceil(target_fps * gop - 1e-6)) + 1
            notes.append("自动 tail 预期每 GOP 解 %d 帧（约 %.2ffps 交付）" %
                         (n, n / gop if gop else 0))
    else:
        rec["decode_mode"] = 0
        rec["sparse_tail"] = "n/a"
        notes.append("建议全解（decode_mode=0），并发按 NVDEC/内存重新评估")

    # B 帧
    if b_ratio is not None and b_ratio > 0.01:
        notes.append("含 B 帧（占比 %.0f%%），编解码延迟略高" % (b_ratio * 100))

    return rec, notes, warnings


# ---------------- 输出 ----------------
def main():
    ap = argparse.ArgumentParser(description="单路 RTSP 码流指纹 + 能力/延迟诊断")
    ap.add_argument("url", help="RTSP 地址")
    ap.add_argument("--target-fps", type=float, default=2.0, help="产品目标取帧率（默认 2）")
    ap.add_argument("--sample-sec", type=float, default=8.0,
                    help="采包时长秒（测 GOP/包率，默认 8）")
    ap.add_argument("--measure-sec", type=float, default=5.0,
                    help="实测真实帧率/抖动时长秒（默认 5）")
    ap.add_argument("--latency-sec", type=float, default=12.0,
                    help="延迟采样时长秒（默认 12）")
    ap.add_argument("--ffprobe", default=None, help="指定 ffprobe 路径")
    ap.add_argument("--no-ocr", action="store_true", help="不测水印延迟")
    ap.add_argument("--no-frames", action="store_true", help="不测 B 帧（省时间）")
    ap.add_argument("--json", action="store_true", help="输出 JSON")
    args = ap.parse_args()

    ffprobe = find_ffprobe(args.ffprobe)
    if ffprobe:
        ensure_ffprobe_libs(ffprobe)

    t_start = time.time()
    st = probe_static(ffprobe, args.url) if ffprobe else {"_error": "未找到 ffprobe"}
    pk = probe_packets(ffprobe, args.url, args.sample_sec) if ffprobe else {}
    fr = ({} if args.no_frames else probe_frames(ffprobe, args.url)) if ffprobe else {}
    mod = probe_module(args.url, args.measure_sec)
    lat = ({"skipped": "--no-ocr"} if args.no_ocr
           else probe_latency(args.url, args.target_fps, args.latency_sec))
    rec, notes, warns = recommend(st, pk, fr, mod, args.target_fps)

    result = {
        "url": re.sub(r"//[^@/]+@", "//***@", args.url),  # 脱敏账号密码
        "elapsed_sec": round(time.time() - t_start, 1),
        "static": st, "packets": pk, "frames": fr,
        "module": mod, "latency": lat,
        "recommend": rec, "notes": notes, "warnings": warns,
    }

    if args.json:
        print(json.dumps(result, ensure_ascii=False, indent=2))
        return

    def g(k, d="?"):
        v = st.get(k, d)
        return v if v not in (None, "", "N/A") else d

    print("=" * 64)
    print("RTSP 码流指纹诊断：", result["url"])
    print("=" * 64)
    print("[码流] codec=%s profile=%s pix_fmt=%s %s  fps(标称)=%s  色彩=%s/%s" % (
        g("codec_name"), g("profile"), g("pix_fmt"),
        ("%sx%s" % (g("width"), g("height"))),
        g("r_frame_rate"), g("color_space"), g("color_range")))
    if st.get("_error"):
        print("       ffprobe 错误:", st["_error"])
    if st.get("bit_rate") and st["bit_rate"] not in ("N/A", ""):
        try:
            print("       bit_rate=%.2f Mbps" % (int(st["bit_rate"]) / 1e6))
        except ValueError:
            pass

    # GOP / 关键帧
    if "gop_sec" in pk:
        print("[GOP]  关键帧间隔=%.3fs  约 %s 帧  (min=%.2fs max=%.2fs, %s)  关键帧率=%.2f/s" % (
            pk["gop_sec"],
            (pk.get("gop_frames") or (rec.get("gop_frames", "?"))),
            pk.get("gop_min", 0), pk.get("gop_max", 0),
            "不规律" if pk.get("gop_irregular") else "规律",
            pk.get("keyframe_rate", 0)))
    else:
        print("[GOP]  未测到周期性关键帧（keys=%s / packets=%s）" %
              (pk.get("keys", "?"), pk.get("packets", "?")))
    if "fps_pts" in pk:
        print("       包率(按PTS)=%.2f fps" % pk["fps_pts"])

    # B 帧
    if "b_ratio" in fr:
        print("[帧型] I=%d P=%d B=%d  B帧占比=%.1f%%" %
              (fr["I"], fr["P"], fr["B"], fr["b_ratio"] * 100))
    elif fr.get("_error"):
        print("[帧型] 未测（%s）" % fr["_error"])

    # 模块
    if mod.get("ok"):
        print("[解码] 硬解=%s 解码器=%s 真实交付=%.2ffps 首帧=%.2fs 帧间隔 p50=%.0fms p95=%.0fms" % (
            mod.get("hw"), mod.get("decoder"), mod.get("actual_fps", 0),
            mod.get("first_frame_sec") or 0,
            mod.get("gap_p50_ms", 0), mod.get("gap_p95_ms", 0)))
    else:
        print("[解码] 失败：%s" % mod.get("error", "?"))

    # 延迟
    if "p50_ms" in lat:
        drift = lat.get("drift_ms")
        dtxt = "" if drift is None else "  漂移(首尾1/3)=%+.0fms" % drift
        print("[延迟] 端到端 n=%d  p50=%.0fms  p95=%.0fms  max=%.0fms%s"
              "（绝对值含本机与推流机时钟偏差，看漂移/量级）" % (
                  lat["n"], lat["p50_ms"], lat["p95_ms"], lat["max_ms"], dtxt))
    else:
        print("[延迟] 跳过：%s" % lat.get("skipped", "?"))

    # 建议
    print("-" * 64)
    print("[建议配置] " + json.dumps(rec, ensure_ascii=False))
    for n in notes:
        print("  · " + n)
    for w in warns:
        print("  ⚠ " + w)
    print("=" * 64)


if __name__ == "__main__":
    main()
