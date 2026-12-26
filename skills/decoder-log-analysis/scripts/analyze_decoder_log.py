#!/usr/bin/env python3
"""自动分析 ASCEND_DEC_LOG JSONL 诊断日志并输出 Markdown 报告草稿。

用法示例：
  python3 skills/decoder-log-analysis/scripts/analyze_decoder_log.py \
      /path/dec_frames.jsonl --app-log /path/app.log --focus-camera 5 \
      --output /tmp/report.md
"""

from __future__ import print_function

import argparse
import datetime
import json
import math
import os
import re
import statistics
import sys
from bisect import bisect_left
from collections import Counter, defaultdict
from urllib.parse import urlparse


DEFAULT_STALL_MS = 200.0
DEFAULT_CPU_SPIKE_PCT = 400.0

# 每个 summary 窗口的常用统计字段；均取窗口内分位数/值的中位数或最大值。
SUMMARY_STATS = (
    ("local_e2e_ms", "p50", "e2e50"),
    ("local_e2e_ms", "p95", "e2e95"),
    ("local_e2e_ms", "p99", "e2e99"),
    ("local_e2e_ms", "max", "e2eMax"),
    ("demux_wait_ms", "p95", "demux95"),
    ("demux_wait_ms", "max", "demuxMax"),
    ("pkt_iat_ms", "p95", "iat95"),
    ("pkt_iat_ms", "max", "iatMax"),
    ("send_to_recv_ms", "p95", "str95"),
    ("decode_call_ms", "p95", "dcall95"),
    ("loop_ms", "p95", "loop95"),
    ("conv_ms", "p95", "conv95"),
    ("slot_age_ms", "p95", "slot95"),
    ("consumer_wait_ms", "p95", "cwait95"),
    ("vdec_frame_ms", "p95", "vdec95"),
    ("vdec_get_wait_ms", "p95", "getwait95"),
    ("d2h_ms", "p95", "d2h95"),
    ("device_jpeg_ms", "p95", "djpeg95"),
    ("worker_iter_ms", "p95", "witer95"),
    ("queue_wait_ms", "p95", "qwait95"),
    ("pkt_drift_stats_ms", "p95", "pdrift95"),
    ("dec_drift_stats_ms", "p95", "ddrift95"),
)

PRODUCER_RE = re.compile(
    r"\[Producer-(\d+)\][^\n]*?开始处理解码任务:\s*(\S+)"
)
INTERVAL_RE = re.compile(
    r"^(\d{4}-\d{2}-\d{2} \d{2}:\d{2}:\d{2})[^\n]*?"
    r"相机\s+(\d+):\s*解码(\d+)fps\s+"
    r"窗口\s+平均=([0-9.]+)s\s+最大=([0-9.]+)s@(\d{2}:\d{2}:\d{2})\s+\[([^\]]*)\]\s*\|\s*"
    r"累计\s+平均=([0-9.]+)s\s+最大=([0-9.]+)s@(\d{2}:\d{2}:\d{2})\s+\[([^\]]*)\]"
)


def is_num(x):
    return isinstance(x, (int, float)) and not isinstance(x, bool) and not math.isnan(x)


def median(values):
    vals = [float(v) for v in values if is_num(v)]
    return statistics.median(vals) if vals else None


def percentile(sorted_vals, p):
    if not sorted_vals:
        return None
    idx = int(round((len(sorted_vals) - 1) * p))
    return sorted_vals[max(0, min(idx, len(sorted_vals) - 1))]


def fmt(x, nd=1, default="-"):
    if x is None:
        return default
    if isinstance(x, float):
        return ("%." + str(nd) + "f") % x
    return str(x)


def fmt_bins(bins):
    if not bins:
        return "无"
    return " ".join("%s=%d" % (k, v) for k, v in bins.items())


def ts_str(ts_ms, with_date=False):
    if not is_num(ts_ms):
        return "-"
    dt = datetime.datetime.fromtimestamp(ts_ms / 1000.0)
    return dt.strftime("%m-%d %H:%M:%S" if with_date else "%H:%M:%S")


def ts_ms_str(ts_ms):
    if not is_num(ts_ms):
        return "-"
    dt = datetime.datetime.fromtimestamp(ts_ms / 1000.0)
    return dt.strftime("%H:%M:%S.%f")[:-3]


def stat_val(w, field, statname):
    x = w.get(field)
    if isinstance(x, dict):
        x = x.get(statname)
    return float(x) if is_num(x) else None


def num_val(w, field):
    x = w.get(field)
    return float(x) if is_num(x) else None


def md_table(headers, rows):
    out = []
    out.append("| " + " | ".join(headers) + " |")
    out.append("| " + " | ".join(["---"] * len(headers)) + " |")
    for row in rows:
        out.append("| " + " | ".join(str(c) for c in row) + " |")
    return out


def load_snapshot(path):
    """按打开时的文件大小读取一致快照，避免文件实时追加导致统计漂移。"""
    st = os.stat(path)
    size = st.st_size
    rows = []
    bad = 0
    bad_samples = []
    remaining = size
    lineno = 0
    with open(path, "rb") as fh:
        while remaining > 0:
            raw = fh.readline()
            if not raw:
                break
            if len(raw) > remaining:
                break
            remaining -= len(raw)
            lineno += 1
            if not raw.strip():
                continue
            try:
                rec = json.loads(raw.decode("utf-8", errors="replace"))
            except Exception:
                bad += 1
                if len(bad_samples) < 5:
                    bad_samples.append((lineno, raw[:160].decode("utf-8", errors="replace")))
                continue
            if isinstance(rec, dict):
                rows.append(rec)
            else:
                bad += 1
    meta = {
        "size": size,
        "mtime": st.st_mtime,
        "bad": bad,
        "bad_samples": bad_samples,
        "lines": lineno,
    }
    return rows, meta


def build_sessions(rows):
    sessions = defaultdict(lambda: {"summary": [], "frame": []})
    other_kinds = Counter()
    for r in rows:
        kind = r.get("kind")
        if kind in ("summary", "frame"):
            sessions[(r.get("pid"), r.get("inst"))][kind].append(r)
        else:
            other_kinds[str(kind)] += 1
    for key, item in sessions.items():
        item["summary"].sort(key=lambda r: (r.get("ts_ms") or 0, r.get("seq") or 0))
        item["frame"].sort(key=lambda r: (r.get("ts_ms") or 0, r.get("seq") or 0))
    return sessions, other_kinds


def parse_loc(url):
    if not url:
        return None, "", ""
    try:
        p = urlparse(url)
    except Exception:
        return None, "", ""
    host = p.hostname or ""
    port = str(p.port) if p.port is not None else ""
    path = p.path or ""
    m = re.search(r"/Channels/(\d+)", path)
    if m:
        channel = m.group(1)
    else:
        parts = [x for x in path.split("/") if x]
        channel = parts[-1] if parts else ""
    return host, port, channel


def parse_bins(text):
    bins = {}
    for tok in (text or "").split():
        if "=" not in tok:
            continue
        k, v = tok.split("=", 1)
        try:
            bins[k] = int(v)
        except ValueError:
            pass
    return bins


def parse_app_log(path):
    info = {
        "path": path,
        "mapping": defaultdict(list),
        "intervals": defaultdict(list),
    }
    if not path or not os.path.exists(path):
        return info
    with open(path, encoding="utf-8", errors="replace") as fh:
        for lineno, line in enumerate(fh, 1):
            line = line.rstrip("\n")
            m = PRODUCER_RE.search(line)
            if m:
                cam = int(m.group(1))
                host, port, ch = parse_loc(m.group(2))
                if ch:
                    loc = (host, port, ch)
                    if loc not in [(x[0], x[1], x[2]) for x in info["mapping"][cam]]:
                        info["mapping"][cam].append(loc)
                continue
            m = INTERVAL_RE.search(line)
            if not m:
                continue
            try:
                report_dt = datetime.datetime.strptime(m.group(1), "%Y-%m-%d %H:%M:%S")
            except ValueError:
                continue
            fps = int(m.group(3)) or 2
            entry = {
                "line": lineno,
                "report_dt": report_dt,
                "cam": int(m.group(2)),
                "fps": fps,
                "interval": 1.0 / fps,
                "win_avg": float(m.group(4)),
                "win_max": float(m.group(5)),
                "win_max_t": m.group(6),
                "win_bins": parse_bins(m.group(7)),
                "cum_avg": float(m.group(8)),
                "cum_max": float(m.group(9)),
                "cum_max_t": m.group(10),
                "cum_bins": parse_bins(m.group(11)),
            }
            info["intervals"][entry["cam"]].append(entry)
    return info


def event_ms(entry, which="win"):
    tstr = entry["win_max_t"] if which == "win" else entry["cum_max_t"]
    try:
        t = datetime.datetime.strptime(tstr, "%H:%M:%S").time()
    except ValueError:
        return None
    dt = datetime.datetime.combine(entry["report_dt"].date(), t)
    if dt > entry["report_dt"]:
        dt -= datetime.timedelta(days=1)
    return int(dt.timestamp() * 1000)


def loc_matches(sess_loc, app_loc):
    sh, sp, sc = sess_loc
    ah, ap, ac = app_loc
    if sh != ah or sc != ac:
        return False
    if sp and ap and sp != ap:
        return False
    return True


def infer_sampling(frames):
    seqs = [f.get("seq") for f in frames if isinstance(f.get("seq"), int)]
    diffs = Counter(b - a for a, b in zip(seqs, seqs[1:]) if b - a > 0)
    step = diffs.most_common(1)[0][0] if diffs else 1
    if step < 1:
        step = 1
    forced = []
    if step > 1:
        forced = [f for f in frames if (f.get("seq") or 0) % step != 0]
    forced_min = median([f.get("local_e2e_ms") for f in forced if is_num(f.get("local_e2e_ms")) and f.get("local_e2e_ms") >= 0])
    if forced_min is None:
        forced_vals = [f.get("local_e2e_ms") for f in forced if is_num(f.get("local_e2e_ms")) and f.get("local_e2e_ms") >= 0]
        forced_min = min(forced_vals) if forced_vals else None
    return {
        "step": step,
        "diffs_top": diffs.most_common(5),
        "forced": len(forced),
        "forced_min_e2e": forced_min,
    }


def frame_integrity(frames):
    epochs = Counter(f.get("epoch") for f in frames)
    pts_map_false = sum(1 for f in frames if f.get("pts_map") is False)
    key_true = sum(1 for f in frames if f.get("key"))
    types = Counter(f.get("type") for f in frames)
    nonmono = 0
    by_epoch = defaultdict(list)
    for f in frames:
        by_epoch[f.get("epoch")].append(f)
    for items in by_epoch.values():
        prev = None
        for f in sorted(items, key=lambda r: (r.get("ts_ms") or 0)):
            pts = f.get("pts")
            if isinstance(pts, int) and isinstance(prev, int) and pts < prev:
                nonmono += 1
            prev = pts
    e2es = sorted(
        float(f["local_e2e_ms"])
        for f in frames
        if is_num(f.get("local_e2e_ms")) and f["local_e2e_ms"] >= 0
    )
    return {
        "epochs": dict(epochs),
        "pts_map_false": pts_map_false,
        "pts_nonmono": nonmono,
        "key_true": key_true,
        "types": dict(types),
        "e2e_p50": percentile(e2es, 0.50),
        "e2e_p95": percentile(e2es, 0.95),
        "e2e_p99": percentile(e2es, 0.99),
        "e2e_max": e2es[-1] if e2es else None,
        "e2e_n": len(e2es),
    }


def summarize_sessions(sessions, app_info):
    # 先把应用日志映射到每个 (pid,inst)
    app_map = {}
    for cam, locs in app_info.get("mapping", {}).items():
        for loc in locs:
            app_map.setdefault(loc, []).append(cam)

    metrics = []
    for key in sorted(sessions, key=lambda k: (str(k[1]), str(k[0]))):
        pid, inst = key
        ss = sessions[key]["summary"]
        ff = sessions[key]["frame"]
        if not ss and not ff:
            continue
        src = ""
        for r in ss + ff:
            if r.get("src"):
                src = r.get("src")
                break
        host, port, channel = parse_loc(src)
        sess_loc = (host, port, channel)
        cams = sorted(set(app_map.get(sess_loc, [])))
        # 端口不一致时也尝试按 host+channel 匹配
        if not cams:
            for (ah, ap, ac), cam_list in app_map.items():
                if ah == host and ac == channel:
                    cams.extend(cam_list)
            cams = sorted(set(cams))

        first_ts = min([r.get("ts_ms") for r in ss + ff if is_num(r.get("ts_ms"))] or [None])
        last_ts = max([r.get("ts_ms") for r in ss + ff if is_num(r.get("ts_ms"))] or [None])
        if first_ts is None:
            first_ts = 0
        if last_ts is None:
            last_ts = 0

        m = {
            "pid": pid,
            "inst": inst,
            "src": src,
            "host": host,
            "port": port,
            "channel": channel,
            "cams": cams,
            "ss": ss,
            "ff": ff,
            "n_sum": len(ss),
            "n_frame": len(ff),
            "first_ts": first_ts,
            "last_ts": last_ts,
        }
        # 上下文取首个 summary（缺失时用 frame 兜底）
        ctx_src = (ss[0] if ss else ff[0])
        for field in ("decoder", "hw", "decode_mode", "live", "target_fps", "prefix", "src",
                      "width", "height", "pix_fmt", "out_width", "out_height", "device_id",
                      "device_jpeg", "jpeg_quality", "transport"):
            vals = Counter(r.get(field) for r in ss if r.get(field) is not None)
            m[field] = vals.most_common(1)[0][0] if vals else ctx_src.get(field)

        stat_med = {}
        stat_max = {}
        for field, statname, short in SUMMARY_STATS:
            vals = [stat_val(w, field, statname) for w in ss]
            stat_med[short] = median(vals)
            xs = [v for v in vals if v is not None]
            stat_max[short] = max(xs) if xs else None
        m["stat_med"] = stat_med
        m["stat_max"] = stat_max

        m["pkt_fps"] = median([num_val(w, "pkt_fps") for w in ss])
        m["dec_fps"] = median([num_val(w, "decoded_fps") for w in ss])
        m["pub_fps"] = median([num_val(w, "published_fps") for w in ss])
        m["inflight_med"] = median([num_val(w, "inflight") for w in ss])
        m["inflight_max"] = max([num_val(w, "inflight_max") for w in ss if num_val(w, "inflight_max") is not None] or [None])
        m["cpu_med"] = median([num_val(w, "cpu_pct") for w in ss if (num_val(w, "cpu_pct") or -1) >= 0])
        m["pkt_gap_med"] = median([num_val(w, "pkt_gap") for w in ss])
        m["d2h_bps_med"] = median([num_val(w, "d2h_bytes_per_s") for w in ss])
        m["d2h_gbps_med"] = median([num_val(w, "d2h_gbps") for w in ss])
        m["vdec_retry"] = sum((num_val(w, "send_buf_full_retry") or 0) for w in ss)
        m["vdec_retry_wait_ms"] = sum((num_val(w, "send_buf_full_wait_ms") or 0) for w in ss)
        m["vdec_send_err"] = sum((num_val(w, "send_error") or 0) for w in ss)
        m["vdec_get_err"] = sum((num_val(w, "get_error") or 0) for w in ss)
        m["vdec_get_empty"] = sum((num_val(w, "get_empty") or 0) for w in ss)
        m["vdec_display_skip"] = sum((num_val(w, "display_skip") or 0) for w in ss)
        m["err_total"] = sum((num_val(w, "error_count") or 0) for w in ss)
        errs = [w.get("last_error") for w in ss if w.get("last_error")]
        m["last_error"] = errs[-1] if errs else ""

        # 启动 30s 后的 media rate
        rate_vals = []
        for w in ss:
            ts = w.get("ts_ms")
            if not is_num(ts) or ts - first_ts <= 30000:
                continue
            rv = num_val(w, "decoded_media_rate")
            if rv is not None and rv >= 0:
                rate_vals.append(rv)
        m["rate_after30_n"] = len(rate_vals)
        m["rate_lt1"] = sum(1 for x in rate_vals if x < 0.999)
        m["rate_min_after30"] = min(rate_vals) if rate_vals else None

        # 硬条件/异常计数
        m["hw_false"] = sum(1 for w in ss if w.get("hw") is False)
        m["mode_nonzero"] = sum(1 for w in ss if w.get("decode_mode") not in (0, None))
        m["live_false"] = sum(1 for w in ss if w.get("live") is False)
        m["reconnect_nz"] = sum(1 for w in ss if (w.get("reconnect") or w.get("reconnect_total") or 0))
        m["eagain_nz"] = sum(1 for w in ss if (w.get("send_eagain") or w.get("send_eagain_total") or 0))
        m["late_reset_nz"] = sum(1 for w in ss if (w.get("pacing_late_reset") or 0))
        m["ptsm_miss"] = sum((w.get("pts_map_miss") or 0) for w in ss)
        m["sparse_nz"] = sum(1 for w in ss if (w.get("sparse_dropped") or 0))
        m["keyflt_nz"] = sum(1 for w in ss if (w.get("key_filtered") or 0))
        m["consumer_missed"] = sum((w.get("consumer_missed_frames") or 0) for w in ss)
        m["consumer_gap_nz"] = sum(1 for w in ss if (w.get("consumer_seq_gap_max") or 0) > 1)
        m["target_fps_vals"] = sorted(set(w.get("target_fps") for w in ss if w.get("target_fps") is not None))
        # 时间断档
        baseline_dt = median([num_val(w, "dt_s") for w in ss if num_val(w, "dt_s") is not None]) or 1.0
        gaps = []
        for a, b in zip(ss, ss[1:]):
            if b["ts_ms"] - a["ts_ms"] > max(5000.0, 3.0 * baseline_dt * 1000.0):
                gaps.append((a["ts_ms"], b["ts_ms"]))
        m["gaps"] = gaps
        m["sampling"] = infer_sampling(ff)
        m["frame_integrity"] = frame_integrity(ff)
        metrics.append(m)
    return metrics


def windows_near(ss, center_ts, radius_ms):
    lo, hi = center_ts - radius_ms, center_ts + radius_ms
    return [w for w in ss if is_num(w.get("ts_ms")) and lo <= w["ts_ms"] <= hi]


def detect_transitions(metrics):
    out = []
    for m in metrics:
        ss = m["ss"]
        if not ss:
            continue
        cand = None
        for i, w in enumerate(ss):
            if i > 0 and (w.get("inflight") or 0) >= 2:
                cand = i
                break
        if cand is None:
            continue
        pre, post = ss[:cand], ss[cand:]
        frac = sum(1 for w in post if (w.get("inflight") or 0) >= 2) / max(1, len(post))
        if frac < 0.5:
            continue
        tw = ss[cand]
        row = {
            "inst": m["inst"],
            "pid": m["pid"],
            "channel": m["channel"],
            "cams": m["cams"],
            "ts": tw.get("ts_ms"),
            "n_pre": len(pre),
            "n_post": len(post),
            "frac_post": frac,
        }
        for field, statname, short in (
            ("local_e2e_ms", "p50", "e2e50"),
            ("local_e2e_ms", "p95", "e2e95"),
            ("local_e2e_ms", "p99", "e2e99"),
            ("send_to_recv_ms", "p95", "str95"),
            ("decode_call_ms", "p95", "dcall95"),
            ("demux_wait_ms", "p95", "demux95"),
            ("conv_ms", "p95", "conv95"),
        ):
            row[short + "_pre"] = median([stat_val(w, field, statname) for w in pre])
            row[short + "_post"] = median([stat_val(w, field, statname) for w in post])
            a, b = row[short + "_pre"], row[short + "_post"]
            row[short + "_delta"] = (b - a) if (a is not None and b is not None) else None
        out.append(row)
    return out


def enrich_stall_events(metrics, stall_ms):
    events = []
    for m in metrics:
        for w in m["ss"]:
            dm = stat_val(w, "demux_wait_ms", "max")
            if dm is None or dm < stall_ms:
                continue
            events.append({
                "pid": m["pid"],
                "inst": m["inst"],
                "channel": m["channel"],
                "cams": m["cams"],
                "ts": w.get("ts_ms"),
                "demux_max": dm,
                "iat_max": stat_val(w, "pkt_iat_ms", "max"),
                "e2e_p50": stat_val(w, "local_e2e_ms", "p50"),
                "e2e_p95": stat_val(w, "local_e2e_ms", "p95"),
                "e2e_max": stat_val(w, "local_e2e_ms", "max"),
                "str95": stat_val(w, "send_to_recv_ms", "p95"),
                "dcall95": stat_val(w, "decode_call_ms", "p95"),
                "conv95": stat_val(w, "conv_ms", "p95"),
                "dec_fps": num_val(w, "decoded_fps"),
                "pkt_fps": num_val(w, "pkt_fps"),
                "pub_fps": num_val(w, "published_fps"),
                "consumer_calls": num_val(w, "consumer_calls"),
                "pkt_gap": num_val(w, "pkt_gap"),
                "cpu": num_val(w, "cpu_pct"),
                "inflight": num_val(w, "inflight"),
                "w": w,
            })
    events.sort(key=lambda e: e["demux_max"], reverse=True)
    # 计算每事件附近同时段其他实例的同级 demuxMax
    for e in events:
        threshold = max(100.0, 0.5 * e["demux_max"])
        others = []
        for m in metrics:
            if m["inst"] == e["inst"] and m["pid"] == e["pid"]:
                continue
            near = windows_near(m["ss"], e["ts"], 5000)
            mx = max([stat_val(w, "demux_wait_ms", "max") or 0.0 for w in near] or [0.0])
            if mx >= threshold:
                others.append((m["inst"], mx))
        e["other_insts_near"] = others
    return events


def collect_cpu(metrics, spike_pct):
    vals = []
    spikes = []
    for m in metrics:
        for w in m["ss"]:
            c = num_val(w, "cpu_pct")
            if c is None or c < 0:
                continue
            vals.append(c)
            if c >= spike_pct:
                spikes.append((w.get("ts_ms") or 0, m["inst"], c))
    spikes.sort()
    events = []
    for ts, inst, c in spikes:
        if not events or ts - events[-1]["t1"] > 10000:
            events.append({"t0": ts, "t1": ts, "peak": c, "insts": {inst}, "n": 1})
        else:
            ev = events[-1]
            ev["t1"] = max(ev["t1"], ts)
            ev["peak"] = max(ev["peak"], c)
            ev["insts"].add(inst)
            ev["n"] += 1
    periodic = None
    if len(events) >= 3:
        diffs = [ (b["t0"] - a["t0"]) / 1000.0 for a, b in zip(events, events[1:]) ]
        med = median(diffs)
        if med and 45.0 <= med <= 75.0:
            close = sum(1 for d in diffs if abs(d - med) <= 15.0)
            if close >= 0.6 * len(diffs):
                periodic = med
    return {
        "baseline_med": median(vals),
        "max": max(vals) if vals else None,
        "events": events,
        "periodic_sec": periodic,
        "n_windows": len(vals),
    }


def collect_vpu(metrics):
    by_core = defaultdict(lambda: {"inst": [], "long": [], "links": []})
    for m in metrics:
        for w in m["ss"]:
            for c in (w.get("vpu") or []):
                cid = c.get("id")
                if cid is None:
                    continue
                for field in ("inst", "long", "links"):
                    if is_num(c.get(field)):
                        by_core[cid][field].append(float(c[field]))
    return by_core


def trend_table(metrics, max_rows=15):
    all_ws = []
    for m in metrics:
        for w in m["ss"]:
            if is_num(w.get("ts_ms")):
                all_ws.append(w)
    if not all_ws:
        return []
    t0 = min(w["ts_ms"] for w in all_ws)
    t1 = max(w["ts_ms"] for w in all_ws)
    span_min = max(1.0, (t1 - t0) / 60000.0)
    bucket_min = max(1, int(math.ceil(span_min / float(max_rows))))
    buckets = defaultdict(list)
    for w in all_ws:
        b = int((w["ts_ms"] - t0) // (bucket_min * 60000))
        buckets[b].append(w)
    rows = []
    for b in sorted(buckets):
        ws = buckets[b]
        def med_s(field, statname):
            return median([stat_val(w, field, statname) for w in ws])
        cpu_vals = [num_val(w, "cpu_pct") for w in ws if (num_val(w, "cpu_pct") or -1) >= 0]
        start_ts = t0 + b * bucket_min * 60000
        label = "%s-%s" % (ts_str(start_ts), ts_str(start_ts + bucket_min * 60000))
        rows.append([
            label, str(len(ws)),
            fmt(med_s("local_e2e_ms", "p50")), fmt(med_s("local_e2e_ms", "p95")), fmt(med_s("local_e2e_ms", "p99")),
            fmt(med_s("demux_wait_ms", "p95")), fmt(med_s("send_to_recv_ms", "p95")), fmt(med_s("decode_call_ms", "p95")),
            fmt(median(cpu_vals)), fmt(max(cpu_vals) if cpu_vals else None),
            fmt(median([num_val(w, "inflight") for w in ws]), 2),
            fmt(median([num_val(w, "decoded_fps") for w in ws]), 2),
        ])
    return rows


def app_camera_overview(app_info):
    rows = []
    for cam in sorted(app_info.get("intervals", {})):
        entries = app_info["intervals"][cam]
        if not entries:
            continue
        latest = entries[-1]
        cum_entry = max(entries, key=lambda e: e["cum_max"])
        expected = latest["interval"]
        slow_thr = 1.2 * expected
        outliers = []
        seen = set()
        for e in entries:
            if e["win_max"] > slow_thr + 1e-9:
                key = (e["win_max_t"], round(e["win_max"], 3))
                if key not in seen:
                    seen.add(key)
                    outliers.append(e)
        rows.append({
            "cam": cam,
            "latest": latest,
            "cum_entry": cum_entry,
            "outliers": outliers,
            "max_outlier": max(outliers, key=lambda e: e["win_max"]) if outliers else None,
            "expected": expected,
        })
    rows.sort(key=lambda x: x["cum_entry"]["cum_max"], reverse=True)
    return rows


def classify_event_hint(near_ws, near_ff, focus_m, all_metrics, args):
    hints = []
    if not near_ws:
        return "事件附近窗口内无对应 decoder summary 数据（可能超出本日志时间范围）"
    max_demux = max([stat_val(w, "demux_wait_ms", "max") or 0.0 for w in near_ws] or [0.0])
    max_iat = max([stat_val(w, "pkt_iat_ms", "max") or 0.0 for w in near_ws] or [0.0])
    min_dec = min([num_val(w, "decoded_fps") for w in near_ws if num_val(w, "decoded_fps") is not None] or [999.0])
    base_dec = focus_m.get("dec_fps") or 25.0
    max_conv = max([stat_val(w, "conv_ms", "p95") or 0.0 for w in near_ws] or [0.0])
    max_cpu = max([num_val(w, "cpu_pct") or 0.0 for w in near_ws] or [0.0])
    ev_ts = near_ws[len(near_ws) // 2].get("ts_ms") or 0
    # 同刻其他相机是否也有 e2e 尾部异常
    other_tail = []
    for m in all_metrics:
        if m["inst"] == focus_m["inst"] and m["pid"] == focus_m["pid"]:
            continue
        for w in windows_near(m["ss"], ev_ts, 3000):
            if (stat_val(w, "local_e2e_ms", "p95") or 0.0) >= 150.0:
                other_tail.append((m["inst"], stat_val(w, "local_e2e_ms", "p95")))
                break
    if max_demux >= 150.0 and (max_iat >= 150.0 or min_dec < 0.8 * base_dec):
        hints.append("符合源端/到达停顿（demux_max=%.1fms, iat_max=%.1fms, decoded_fps_min=%.2f）" % (max_demux, max_iat, min_dec))
    elif max_conv >= 100.0:
        hints.append("符合本地转换/worker 延迟（conv_p95_max=%.1fms，demux_max=%.1fms）" % (max_conv, max_demux))
    elif max_cpu >= args.cpu_spike_pct or len(other_tail) >= 2:
        hints.append("符合 CPU/进程调度竞争或应用线程延迟（cpu_max=%.1f%%, 同时段其他路 e2e_p95>=150ms 路数=%d；本地 demux_max=%.1fms）"
                     % (max_cpu, len(other_tail), max_demux))
    else:
        hints.append("decoder 本地未见明显到达停顿或转换尖峰（demux_max=%.1fms, conv_p95_max=%.1fms, cpu_max=%.1f%%），需查应用线程调度/上游前段延迟"
                     % (max_demux, max_conv, max_cpu))
    return "；".join(hints)


def build_markdown(args, rows, meta, sessions, other_kinds, metrics, app_info, focus_m, focus_reason):
    lines = []
    def add(s=""):
        lines.append(s)

    total_ts = [r.get("ts_ms") for r in rows if is_num(r.get("ts_ms"))]
    t0 = min(total_ts) if total_ts else None
    t1 = max(total_ts) if total_ts else None
    kinds = Counter(r.get("kind") for r in rows)
    span_s = (t1 - t0) / 1000.0 if (t0 is not None and t1 is not None) else 0.0

    add("# 解码诊断日志自动分析报告（draft）")
    add()
    add("- **日志文件**：`%s`" % os.path.abspath(args.input))
    add("- **分析快照**：mtime %s，大小 %d bytes；按该大小截断读取一致快照（源文件若仍在追加，本报告只覆盖此快照）"
        % (datetime.datetime.fromtimestamp(meta["mtime"]).strftime("%Y-%m-%d %H:%M:%S"), meta["size"]))
    add("- **记录统计**：读取行数 %d，合法记录 %d，坏行 %d；kind=%s%s"
        % (meta["lines"], len(rows), meta["bad"], dict(kinds),
           ("；其他 kind=%s" % dict(other_kinds)) if other_kinds else ""))
    if meta["bad_samples"]:
        add("- **坏行样例**：%s" % "; ".join("L%d:%r" % (ln, txt) for ln, txt in meta["bad_samples"]))
    if t0 is not None:
        add("- **时间范围**：%s → %s，约 %.1f s（%.1f min）"
            % (datetime.datetime.fromtimestamp(t0 / 1000.0).strftime("%Y-%m-%d %H:%M:%S"),
               datetime.datetime.fromtimestamp(t1 / 1000.0).strftime("%Y-%m-%d %H:%M:%S"),
               span_s, span_s / 60.0))
    add("- **会话数**：%d（按 `(pid, inst)` 分组；实例号跨进程不稳定，跨日志请按 `src` 对齐）" % len(metrics))
    if args.app_log:
        add("- **关联应用日志**：`%s`" % os.path.abspath(args.app_log))
    if focus_m:
        cam_txt = ("/相机%s" % ",".join(str(c) for c in focus_m["cams"])) if focus_m["cams"] else ""
        add("- **焦点实例**：inst=%s %s（来源：%s）"
            % (focus_m["inst"], "%s%s" % (focus_m["channel"], cam_txt), focus_reason))
    add()

    # 自动摘要
    add("## 1. 自动摘要（启发式线索，需结合业务阈值复核）")
    add()
    all_rate_lt1 = sum(m["rate_lt1"] for m in metrics)
    all_reconn = sum(m["reconnect_nz"] for m in metrics)
    all_eagain = sum(m["eagain_nz"] for m in metrics)
    all_ptsm = sum(m["ptsm_miss"] for m in metrics)
    all_cmiss = sum(m["consumer_missed"] for m in metrics)
    all_cgap = sum(m["consumer_gap_nz"] for m in metrics)
    all_hwfalse = sum(m["hw_false"] for m in metrics)
    all_mode = sum(m["mode_nonzero"] for m in metrics)
    add("- **吞吐/稳定性**：全部会话启动 30s 后 `decoded_media_rate<1` 窗口数=%d；`reconnect` 非零=%d；`send_eagain` 非零=%d；`pts_map_miss` 合计=%d；`consumer_missed_frames` 合计=%d；`consumer_seq_gap>1` 窗口数=%d；`hw=false` 窗口数=%d；`decode_mode!=0` 窗口数=%d"
        % (all_rate_lt1, all_reconn, all_eagain, all_ptsm, all_cmiss, all_cgap, all_hwfalse, all_mode))
    fps_range = [m["dec_fps"] for m in metrics if m["dec_fps"] is not None]
    if fps_range:
        add("- **解码帧率**：各会话 `decoded_fps` 中位数范围 %.2f–%.2f，`published_fps` 中位数范围 %s"
            % (min(fps_range), max(fps_range),
               "%.2f–%.2f" % (min([m["pub_fps"] for m in metrics if m["pub_fps"] is not None] or [0]),
                              max([m["pub_fps"] for m in metrics if m["pub_fps"] is not None] or [0]))))
    transitions = detect_transitions(metrics)
    if transitions:
        parts = []
        for tr in transitions:
            parts.append("inst %s(%s%s)@%s: e2e p50 %s→%s ms, str p95 %s→%s ms" % (
                tr["inst"], tr["channel"],
                ("/相机%s" % ",".join(map(str, tr["cams"]))) if tr["cams"] else "",
                ts_str(tr["ts"]), fmt(tr["e2e50_pre"]), fmt(tr["e2e50_post"]),
                fmt(tr["str95_pre"]), fmt(tr["str95_post"]),
            ))
        add("- **`inflight 1→2` 跳变**：%d 路：%s（各会话跳变前后 summary 窗口中位数，量级约一个帧周期）"
            % (len(transitions), "；".join(parts)))
    else:
        add("- **`inflight` 跳变**：未检测到持续性的 `inflight>=2` 台阶")
    stalls = enrich_stall_events(metrics, args.stall_ms)
    multi_events = [e for e in stalls if len(e["other_insts_near"]) >= 2]
    if stalls:
        top = stalls[0]
        add("- **`demux_wait_ms.max>=%g ms` 窗口**：共 %d 个（聚焦实例 %d 个）；最大 %.1f ms 出现在 inst %s(%s%s)@%s；其中附近同时段≥2路同级的窗口 %d 个"
            % (args.stall_ms, len(stalls),
               sum(1 for e in stalls if focus_m and e["pid"] == focus_m["pid"] and e["inst"] == focus_m["inst"]),
               top["demux_max"], top["inst"], top["channel"],
               ("/相机%s" % ",".join(map(str, top["cams"]))) if top["cams"] else "",
               ts_str(top["ts"]), len(multi_events)))
    else:
        add("- **源端/demux 尖峰**：未发现 `demux_wait_ms.max>=%g ms` 的窗口" % args.stall_ms)
    cpu = collect_cpu(metrics, args.cpu_spike_pct)
    if cpu["baseline_med"] is not None:
        periodic_txt = "，近似周期约 %.0f s" % cpu["periodic_sec"] if cpu["periodic_sec"] else ""
        add("- **CPU**：`cpu_pct` 中位 %.1f%%，最大 %.1f%%（进程级）；>%g%% 的尖峰事件 %d 组%s"
            % (cpu["baseline_med"], cpu["max"] or 0, args.cpu_spike_pct, len(cpu["events"]), periodic_txt))
    vpu = collect_vpu(metrics)
    if vpu:
        vtxt = []
        for cid in sorted(vpu):
            d = vpu[cid]
            vtxt.append("core%d: inst中位%s/最大%s%%, long中位%s/最大%s%%" % (
                cid, fmt(median(d["inst"]), 0), fmt(max(d["inst"]) if d["inst"] else None, 0),
                fmt(median(d["long"]), 0), fmt(max(d["long"]) if d["long"] else None, 0),
            ))
        add("- **设备利用率（仅旧日志含 `vpu` 字段；昇腾日志不含，需 `npu-smi info -t usages` 另看）**：%s" % "；".join(vtxt))
    add("- **采样/逐帧限制**：见 §2；frame 级分位数受采样与慢帧强制记录影响偏保守（偏高），总体统计以 summary 为准。")
    add()

    # 2. 口径、完整性、采样
    add("## 2. 口径、完整性与采样推断")
    add()
    steps = sorted(set(m["sampling"]["step"] for m in metrics if m["n_frame"] > 0))
    forced_total = sum(m["sampling"]["forced"] for m in metrics if m["n_frame"] > 0)
    forced_min_vals = [m["sampling"]["forced_min_e2e"] for m in metrics if m["sampling"]["forced_min_e2e"] is not None]
    add("- **summary 周期**：主周期按各会话 `dt_s` 中位数；扫描 `demux_wait_ms`/`local_e2e_ms`/`.p95/.max` 时，`-1`/`null` 不作为 0 参与统计。")
    step_txt = (str(steps[0]) if len(steps) == 1 else str(steps)) if steps else "无 frame 记录"
    add("- **逐帧采样推断**：`seq` 差众数=%s；非采样强制记录合计 %d 条；其 `local_e2e_ms` 最小值范围 %s ms → 若存在强制记录，推断 `ASCEND_DEC_LOG_SLOW_MS≈%s`（仅推断，不保证配置值）"
        % (step_txt, forced_total,
           ("%.2f–%.2f" % (min(forced_min_vals), max(forced_min_vals))) if forced_min_vals else "无",
           fmt(min(forced_min_vals), 1) if forced_min_vals else "未知"))
    add("- **帧记录完整性**：所有 frame 记录 `pts_map=false` 合计 %d；`pts` 非单调回退 %d 次；epoch 分布：%s"
        % (sum(m["frame_integrity"]["pts_map_false"] for m in metrics),
           sum(m["frame_integrity"]["pts_nonmono"] for m in metrics),
           {str(m["inst"]): m["frame_integrity"]["epochs"] for m in metrics if m["n_frame"]}))
    gaps_any = [(m["inst"], g) for m in metrics for g in m["gaps"]]
    if gaps_any:
        add("- **summary 时间断档**：%d 处：%s" % (len(gaps_any), "; ".join("inst%s %s→%s" % (inst, ts_str(a), ts_str(b)) for inst, (a, b) in gaps_any[:10])))
    else:
        add("- **summary 时间断档**：未发现 >max(5s, 3×窗口) 的断档。")
    add("- **注意事项**：`local_e2e_ms` 不含摄像头/编码器到应用前的延迟；`cpu_pct` 是进程级；昇腾日志不含设备利用率（`npu-smi info -t usages` 另看）；逐帧采样按 `seq%N==0` 会欠采样关键帧，不能用 frame `type/key` 分布断言刷新/无关键帧。")
    add()

    # 3. 会话清单与基线
    add("## 3. 会话基线与异常汇总")
    add()
    headers = ["inst", "通道/相机", "win/frame", "fps(pkt/dec/pub)", "rate<1", "e2e p50/p95/p99 (ms)", "e2e max",
               "demux p95/max (ms)", "inflight med/max", "conv p95", "备注"]
    table = []
    for m in metrics:
        cam = ("/相机%s" % ",".join(map(str, m["cams"]))) if m["cams"] else ""
        tr = next((t for t in transitions if t["pid"] == m["pid"] and t["inst"] == m["inst"]), None)
        stalls_n = sum(1 for e in stalls if e["pid"] == m["pid"] and e["inst"] == m["inst"])
        remarks = []
        if tr:
            remarks.append("inflight1→2@%s" % ts_str(tr["ts"]))
        if stalls_n:
            remarks.append("demux≥%gms:%d" % (args.stall_ms, stalls_n))
        if m["rate_lt1"]:
            remarks.append("rate<1:%d" % m["rate_lt1"])
        if m["reconnect_nz"]:
            remarks.append("reconnect:%d" % m["reconnect_nz"])
        if m["eagain_nz"]:
            remarks.append("eagain:%d" % m["eagain_nz"])
        if m["hw_false"]:
            remarks.append("hw=false:%d" % m["hw_false"])
        if m["mode_nonzero"]:
            remarks.append("mode!=0:%d" % m["mode_nonzero"])
        if not remarks:
            remarks.append("-")
        table.append([
            str(m["inst"]), "%s%s" % (m["channel"], cam), "%d/%d" % (m["n_sum"], m["n_frame"]),
            "%.2f/%.2f/%.2f" % (m["pkt_fps"] or 0, m["dec_fps"] or 0, m["pub_fps"] or 0),
            str(m["rate_lt1"]),
            "%s/%s/%s" % (fmt(m["stat_med"]["e2e50"]), fmt(m["stat_med"]["e2e95"]), fmt(m["stat_med"]["e2e99"])),
            fmt(m["stat_max"]["e2eMax"]),
            "%s/%s" % (fmt(m["stat_med"]["demux95"]), fmt(m["stat_max"]["demuxMax"])),
            "%s/%s" % (fmt(m["inflight_med"], 1), fmt(m["inflight_max"], 1)),
            fmt(m["stat_med"]["conv95"]),
            "; ".join(remarks),
        ])
    lines.extend(md_table(headers, table))
    add()
    add("注：`e2e p50/p95/p99` 与 `demux p95`、`conv p95` 为各窗口统计值的中位数；`e2e max`、`demux max` 为所有窗口的最大值；`inflight med/max` 为窗口中位数与 `inflight_max` 最大值。")
    add()

    # 4. 焦点实例
    if focus_m is not None:
        add("## 4. 焦点实例与应用日志关联")
        add()
        if app_info and app_info.get("intervals"):
            overview = app_camera_overview(app_info)
            if overview:
                add("### 应用日志出图间隔概览（全部相机）")
                add()
                orows = []
                for item in overview[:20]:
                    latest = item["latest"]
                    cum = item["cum_entry"]
                    orows.append([
                        str(item["cam"]), latest["report_dt"].strftime("%H:%M:%S"),
                        fmt(item["expected"], 3),
                        "%ss@%s" % (fmt(latest["win_max"], 3), latest["win_max_t"]),
                        "%ss@%s" % (fmt(cum["cum_max"], 3), cum["cum_max_t"]),
                        fmt(cum["cum_avg"], 3), str(len(item["outliers"])),
                        fmt_bins(latest["cum_bins"]),
                    ])
                lines.extend(md_table(
                    ["相机", "最新报告", "期望间隔(s)", "最新窗口max@时间", "累计max@时间", "累计avg(s)", ">1.2×窗口数", "累计分档"],
                    orows))
                add()
        add("### 焦点实例详情")
        add()
        cam_txt = (" /相机%s" % ",".join(str(c) for c in focus_m["cams"])) if focus_m["cams"] else ""
        add("- **身份**：pid=%s, inst=%s, 通道=%s%s, src=`%s`, decoder=%s, hw=%s, decode_mode=%s, live=%s, target_fps=%s"
            % (focus_m["pid"], focus_m["inst"], focus_m["channel"], cam_txt, focus_m["src"],
               focus_m["decoder"], focus_m["hw"], focus_m["decode_mode"], focus_m["live"], focus_m["target_fps"]))
        add("- **基线（summary 窗口中位数）**：e2e p50/p95/p99=%s/%s/%s ms（max=%s）；demux p95/max=%s/%s ms；conv p95=%s ms；send_to_recv p95=%s ms；decode_call p95=%s ms；inflight=%s（max=%s）；decoded_fps=%s；published_fps=%s"
            % (fmt(focus_m["stat_med"]["e2e50"]), fmt(focus_m["stat_med"]["e2e95"]), fmt(focus_m["stat_med"]["e2e99"]),
               fmt(focus_m["stat_max"]["e2eMax"]), fmt(focus_m["stat_med"]["demux95"]), fmt(focus_m["stat_max"]["demuxMax"]),
               fmt(focus_m["stat_med"]["conv95"]), fmt(focus_m["stat_med"]["str95"]), fmt(focus_m["stat_med"]["dcall95"]),
               fmt(focus_m["inflight_med"], 2), fmt(focus_m["inflight_max"], 2),
               fmt(focus_m["dec_fps"], 2), fmt(focus_m["pub_fps"], 2)))
        sm = focus_m["stat_med"]
        if any(sm.get(k) is not None for k in ("vdec95", "getwait95", "d2h95", "qwait95")):
            add("- **硬解阶段（summary 窗口中位数 p95）**：vdec_frame=%s ms；vdec_get_wait=%s ms；d2h=%s ms；device_jpeg=%s ms；worker_iter=%s ms；queue_wait=%s ms；d2h=%s MB/s；send_buf_full_retry=%s（wait=%s ms）；send_error=%s；get_error=%s；get_empty=%s；display_skip=%s；error_count=%s%s"
                % (fmt(sm.get("vdec95")), fmt(sm.get("getwait95")), fmt(sm.get("d2h95")),
                   fmt(sm.get("djpeg95")), fmt(sm.get("witer95")), fmt(sm.get("qwait95")),
                   fmt((focus_m.get("d2h_bps_med") or 0.0) / 1e6, 2),
                   fmt(focus_m.get("vdec_retry"), 0), fmt(focus_m.get("vdec_retry_wait_ms"), 1),
                   fmt(focus_m.get("vdec_send_err"), 0), fmt(focus_m.get("vdec_get_err"), 0),
                   fmt(focus_m.get("vdec_get_empty"), 0), fmt(focus_m.get("vdec_display_skip"), 0),
                   fmt(focus_m.get("err_total"), 0),
                   ("；last_error=%s" % focus_m.get("last_error")) if focus_m.get("last_error") else ""))
        fi = focus_m["frame_integrity"]
        add("- **逐帧（采样参考）**：n=%d，e2e p50/p95/p99/max=%s/%s/%s/%s ms；pts_map=false=%d；pts 非单调=%d；key=true=%d；type=%s；采样推断 step=%s，强制慢帧=%d（最小 e2e %s ms）"
            % (fi["e2e_n"], fmt(fi["e2e_p50"], 2), fmt(fi["e2e_p95"], 2), fmt(fi["e2e_p99"], 2), fmt(fi["e2e_max"], 2),
               fi["pts_map_false"], fi["pts_nonmono"], fi["key_true"], fi["types"],
               focus_m["sampling"]["step"], focus_m["sampling"]["forced"], fmt(focus_m["sampling"]["forced_min_e2e"], 2)))
        focus_stalls = [e for e in stalls if e["pid"] == focus_m["pid"] and e["inst"] == focus_m["inst"]]
        if focus_stalls:
            add("- **焦点实例源端/demux 尖峰窗口（`demux_wait_ms.max>=%g ms`）**：" % args.stall_ms)
            frows = []
            for e in sorted(focus_stalls, key=lambda x: x["ts"]):
                frows.append([
                    ts_str(e["ts"]), str(e["inst"]), fmt(e["demux_max"]), fmt(e["iat_max"]), fmt(e["e2e_max"]),
                    fmt(e["dec_fps"], 2), fmt(e["pkt_fps"], 2), fmt(e["pub_fps"], 2),
                    fmt(e["consumer_calls"], 0), fmt(e["conv95"]), fmt(e["pkt_gap"], 0), fmt(e["cpu"]),
                    str(len(e["other_insts_near"])),
                ])
            add()
            lines.extend(md_table(
                ["time", "inst", "demuxMax", "iatMax", "e2eMax", "decFps", "pktFps", "pubFps", "consumer", "conv95", "pkt_gap", "cpu", "同时段同级路数"],
                frows))
            add()
        else:
            add("- **焦点实例源端/demux 尖峰窗口**：无 `demux_wait_ms.max>=%g ms` 窗口。" % args.stall_ms)
        # 焦点慢帧 Top
        fps = [f for f in focus_m["ff"] if is_num(f.get("local_e2e_ms")) and f["local_e2e_ms"] >= 0]
        fps.sort(key=lambda f: f["local_e2e_ms"], reverse=True)
        if fps:
            add("- **焦点实例慢帧 Top %d**（frame 记录含慢帧强制记录，分位数偏高）：" % min(args.top, len(fps)))
            add()
            rows_f = []
            for f in fps[:args.top]:
                rows_f.append([
                    ts_ms_str(f.get("ts_ms")), str(f.get("seq")), str(f.get("type")), str(f.get("key")),
                    fmt(f.get("local_e2e_ms"), 2), fmt(f.get("demux_wait_ms"), 2), fmt(f.get("pkt_iat_ms"), 2),
                    fmt(f.get("send_to_recv_ms"), 2), fmt(f.get("decode_call_ms"), 2), fmt(f.get("inflight"), 0),
                    fmt(f.get("loop_ms"), 2), fmt(f.get("conv_ms"), 2), str(f.get("published")), str(f.get("pts_map")),
                ])
            lines.extend(md_table(
                ["time", "seq", "type", "key", "e2e", "demux", "iat", "str", "dcall", "inflight", "loop", "conv", "published", "pts_map"],
                rows_f))
            add()
        # 关联应用日志出图间隔
        if app_info and focus_m["cams"] and app_info.get("intervals"):
            cam = focus_m["cams"][0]
            entries = sorted(app_info["intervals"].get(cam, []), key=lambda e: e["report_dt"])
            if entries:
                add("### 应用日志出图间隔关联（相机 %s）" % cam)
                add()
                latest = entries[-1]
                expected = latest["interval"]
                slow_thr = 1.2 * expected
                warn_thr = 2.0 * expected
                seen = set()
                outliers = []
                for e in entries:
                    if e["win_max"] > slow_thr + 1e-9:
                        key = (e["win_max_t"], round(e["win_max"], 3))
                        if key not in seen:
                            seen.add(key)
                            outliers.append(e)
                cum_entry = max(entries, key=lambda e: e["cum_max"])
                add("- **最新报告**（%s）：窗口 avg=%ss，max=%ss@%s [%s]；累计 avg=%ss，max=%ss@%s [%s]；期望间隔=%.3fs"
                    % (latest["report_dt"].strftime("%Y-%m-%d %H:%M:%S"),
                       fmt(latest["win_avg"], 3), fmt(latest["win_max"], 3), latest["win_max_t"], fmt_bins(latest["win_bins"]),
                       fmt(latest["cum_avg"], 3), fmt(latest["cum_max"], 3), latest["cum_max_t"], fmt_bins(latest["cum_bins"]),
                       expected))
                add("- **窗口超 1.2× 期望（>%.3fs）事件数**：%d；累计 Max 事件：%ss@%s（报告 %s）"
                    % (slow_thr, len(outliers), fmt(cum_entry["cum_max"], 3), cum_entry["cum_max_t"],
                       cum_entry["report_dt"].strftime("%H:%M:%S")))
                if outliers:
                    o_sorted = sorted(outliers, key=lambda e: e["win_max"], reverse=True)[:args.top]
                    add("- **应用日志窗口异常 Top（按窗口 max 排序）**：")
                    add()
                    orows = []
                    for e in o_sorted:
                        ev_ts = event_ms(e, "win")
                        orows.append([
                            e["report_dt"].strftime("%H:%M:%S"), e["win_max_t"], fmt(e["win_max"], 3),
                            fmt(e["win_avg"], 3), fmt_bins(e["win_bins"]),
                            ("alarm(≥2×)" if e["win_max"] >= warn_thr else "slow(>1.2×)"),
                            "是" if (ev_ts is not None and t0 is not None and t0 - 2000 <= ev_ts <= t1 + 2000) else "超出decoder日志期",
                        ])
                    lines.extend(md_table(["报告时间", "事件时间", "winMax(s)", "winAvg(s)", "窗口分档", "级别", "在decoder日志期内"], orows))
                    add()
                    # 关联最大异常事件
                    primary = o_sorted[0]
                    ev_ts = event_ms(primary, "win")
                    if ev_ts is not None and t0 is not None and t0 - 3000 <= ev_ts <= t1 + 3000:
                        near_ws = windows_near(focus_m["ss"], ev_ts, 3000)
                        near_ff = [f for f in focus_m["ff"] if is_num(f.get("ts_ms")) and abs(f["ts_ms"] - ev_ts) <= 3000]
                        add("#### 主异常事件 %s（winMax=%ss）与 decoder 窗口关联（±3s）" % (primary["win_max_t"], fmt(primary["win_max"], 3)))
                        add()
                        if near_ws:
                            wrows = []
                            for w in sorted(near_ws, key=lambda x: x.get("ts_ms") or 0):
                                wrows.append([
                                    ts_ms_str(w.get("ts_ms")), fmt(w.get("dt_s"), 2),
                                    "%s/%s" % (w.get("inflight"), w.get("inflight_max")),
                                    fmt(stat_val(w, "local_e2e_ms", "p50")), fmt(stat_val(w, "local_e2e_ms", "p95")),
                                    fmt(stat_val(w, "local_e2e_ms", "max")),
                                    fmt(stat_val(w, "demux_wait_ms", "p95")), fmt(stat_val(w, "demux_wait_ms", "max")),
                                    fmt(stat_val(w, "pkt_iat_ms", "max")),
                                    fmt(num_val(w, "decoded_fps"), 2), fmt(num_val(w, "published_fps"), 2),
                                    fmt(num_val(w, "consumer_calls"), 0), fmt(stat_val(w, "conv_ms", "p95")),
                                    fmt(num_val(w, "cpu_pct")), fmt(num_val(w, "pkt_gap"), 0),
                                ])
                            lines.extend(md_table(
                                ["time", "dt", "infl", "e2e50", "e2e95", "e2eMax", "demux95", "demuxMax", "iatMax", "decFps", "pubFps", "consumer", "conv95", "cpu", "gap"],
                                wrows))
                            add()
                        if near_ff:
                            slow_near = sorted(near_ff, key=lambda f: f.get("local_e2e_ms") or -1, reverse=True)[:5]
                            frows = []
                            for f in slow_near:
                                frows.append([
                                    ts_ms_str(f.get("ts_ms")), str(f.get("seq")), str(f.get("type")),
                                    fmt(f.get("local_e2e_ms"), 2), fmt(f.get("demux_wait_ms"), 2), fmt(f.get("pkt_iat_ms"), 2),
                                    fmt(f.get("send_to_recv_ms"), 2), fmt(f.get("decode_call_ms"), 2),
                                    fmt(f.get("inflight"), 0), fmt(f.get("loop_ms"), 2), fmt(f.get("conv_ms"), 2),
                                    str(f.get("published")), str(f.get("pts_map")), fmt(f.get("since_key_ms"), 1),
                                ])
                            add("事件附近慢帧（frame 记录 ±3s Top %d）：" % len(frows))
                            lines.extend(md_table(
                                ["time", "seq", "type", "e2e", "demux", "iat", "str", "dcall", "inflight", "loop", "conv", "published", "pts_map", "since_key"],
                                frows))
                            add()
                        add("- **自动线索（启发式，需复核）**：%s" % classify_event_hint(near_ws, near_ff, focus_m, metrics, args))
                        add()
        # 焦点 inflight transition
        tr = next((t for t in transitions if t["pid"] == focus_m["pid"] and t["inst"] == focus_m["inst"]), None)
        if tr:
            add("- **焦点实例 `inflight` 跳变**：%s 起持续 inflight>=2；跳变前 n=%d / 后 n=%d；e2e p50 %s→%s、p95 %s→%s、p99 %s→%s；str p95 %s→%s、dcall p95 %s→%s、demux p95 %s→%s、conv p95 %s→%s ms"
                % (ts_str(tr["ts"]), tr["n_pre"], tr["n_post"],
                   fmt(tr["e2e50_pre"]), fmt(tr["e2e50_post"]), fmt(tr["e2e95_pre"]), fmt(tr["e2e95_post"]),
                   fmt(tr["e2e99_pre"]), fmt(tr["e2e99_post"]), fmt(tr["str95_pre"]), fmt(tr["str95_post"]),
                   fmt(tr["dcall95_pre"]), fmt(tr["dcall95_post"]), fmt(tr["demux95_pre"]), fmt(tr["demux95_post"]),
                   fmt(tr["conv95_pre"]), fmt(tr["conv95_post"])))
            add()

    # 5. 跳变表
    if transitions:
        add("## 5. `inflight 1→2` 跳变明细")
        add()
        add("口径：每实例取启动首窗之后首个 `inflight>=2` 窗口，且其后 >=50% 窗口保持 `inflight>=2`；数值为跳变前/后全部 summary 窗口统计值的中位数。")
        add()
        trows = []
        for tr in transitions:
            trows.append([
                str(tr["inst"]),
                "%s%s" % (tr["channel"], ("/相机%s" % ",".join(map(str, tr["cams"]))) if tr["cams"] else ""),
                ts_str(tr["ts"]),
                "%d→%d" % (tr["n_pre"], tr["n_post"]),
                "%s/%s/%s → %s/%s/%s" % (fmt(tr["e2e50_pre"]), fmt(tr["e2e95_pre"]), fmt(tr["e2e99_pre"]),
                                          fmt(tr["e2e50_post"]), fmt(tr["e2e95_post"]), fmt(tr["e2e99_post"])),
                "%s→%s" % (fmt(tr["str95_pre"]), fmt(tr["str95_post"])),
                "%s→%s" % (fmt(tr["dcall95_pre"]), fmt(tr["dcall95_post"])),
                "%s→%s" % (fmt(tr["demux95_pre"]), fmt(tr["demux95_post"])),
                "%s→%s" % (fmt(tr["conv95_pre"]), fmt(tr["conv95_post"])),
            ])
        lines.extend(md_table(
            ["inst", "通道/相机", "跳变时间", "窗口数 pre→post", "e2e p50/p95/p99 (ms)", "str p95", "dcall p95", "demux p95", "conv p95"],
            trows))
        add()
        add("> 推断提示：若 `str p95`/`e2e` 增量约等于帧间隔，而 `dcall/demux/conv` 基本不变，通常对应解码送包→收帧管线多缓冲约 1 帧；具体需逐帧/驱动侧确认。")
        add()

    # 6. 源端/demux 尖峰窗口
    add("## 6. 源端/demux 尖峰窗口（`demux_wait_ms.max>=%g ms`）" % args.stall_ms)
    add()
    if stalls:
        add("共 %d 个窗口；按 `demux_wait_ms.max` 降序取 Top %d（完整计数见会话表备注）。" % (len(stalls), min(args.top * 2, len(stalls))))
        add()
        srows = []
        for e in stalls[:max(args.top, 10) * 2]:
            srows.append([
                ts_str(e["ts"]), str(e["inst"]),
                "%s%s" % (e["channel"], ("/相机%s" % ",".join(map(str, e["cams"]))) if e["cams"] else ""),
                fmt(e["demux_max"]), fmt(e["iat_max"]), fmt(e["e2e_max"]),
                fmt(e["dec_fps"], 2), fmt(e["pkt_fps"], 2), fmt(e["pub_fps"], 2),
                fmt(e["consumer_calls"], 0), fmt(e["conv95"]), fmt(e["pkt_gap"], 0), fmt(e["cpu"]),
                str(len(e["other_insts_near"])),
            ])
        lines.extend(md_table(
            ["time", "inst", "通道/相机", "demuxMax", "iatMax", "e2eMax", "decFps", "pktFps", "pubFps", "consumer", "conv95", "pkt_gap", "cpu", "同时段同级路数"],
            srows))
        multi = [e for e in stalls if len(e["other_insts_near"]) >= 2]
        if multi:
            add()
            add("- **多路同时段同级尖峰事件（≥3 路同窗/邻近 10s 内，占 %d 个窗口）**：%s"
                % (len(multi), "; ".join("%s(最大 %.0f ms)" % (ts_str(e["ts"]), e["demux_max"]) for e in multi[:10])))
        add()
    else:
        add("未发现达到阈值的窗口（可用 `--stall-ms` 调整阈值）。")
        add()

    # 7. CPU / 设备利用率
    add("## 7. CPU / 设备利用率")
    add()
    if cpu["baseline_med"] is not None:
        add("- `cpu_pct`（进程级，`getrusage`）：非负窗口 %d 个，中位 %.1f%%，最大 %.1f%%。"
            % (cpu["n_windows"], cpu["baseline_med"], cpu["max"] or 0))
        if cpu["events"]:
            event_text = "; ".join(
                "%s-%s 峰值%.0f%%(%d路)" % (ts_str(e["t0"]), ts_str(e["t1"]), e["peak"], len(e["insts"]))
                for e in cpu["events"][:args.top]
            )
            periodic_prefix = ("（近似周期约 %.0f s）" % cpu["periodic_sec"]) if cpu["periodic_sec"] else ""
            add("- >%g%% 尖峰事件 %d 组%s：%s"
                % (args.cpu_spike_pct, len(cpu["events"]), periodic_prefix, event_text))
        else:
            add("- 未发现 `cpu_pct>%g%%` 窗口。" % args.cpu_spike_pct)
    if vpu:
        for cid in sorted(vpu):
            d = vpu[cid]
            add("- VPU core%d（旧日志 `vpu` 字段；昇腾日志不含）：`inst` 中位 %s%%/最大 %s%%；`long` 中位 %s%%/最大 %s%%；links 中位 %s"
                % (cid, fmt(median(d["inst"]), 0), fmt(max(d["inst"]) if d["inst"] else None, 0),
                   fmt(median(d["long"]), 0), fmt(max(d["long"]) if d["long"] else None, 0),
                   fmt(median(d["links"]), 0)))
    add()

    # 8. 全局慢帧 Top-N
    all_frames = []
    for m in metrics:
        for f in m["ff"]:
            if is_num(f.get("local_e2e_ms")) and f["local_e2e_ms"] >= 0:
                all_frames.append((f, m))
    all_frames.sort(key=lambda x: x[0]["local_e2e_ms"], reverse=True)
    add("## 8. 全局慢帧 Top %d（frame 记录）" % min(args.top, len(all_frames)) if all_frames else "## 8. 全局慢帧 Top-N（无 frame 记录）")
    add()
    if all_frames:
        add("> 注意：sample=%s 推断下，frame 行被采样且慢帧会强制追加，不能按行数算 fps，frame 分位数偏高；`pts_map=false` 的逐帧匹配失败也应降低归因置信度。"
            % (steps or "未知"))
        add()
        frows = []
        for f, m in all_frames[:args.top]:
            cam = ("/相机%s" % ",".join(map(str, m["cams"]))) if m["cams"] else ""
            frows.append([
                ts_ms_str(f.get("ts_ms")), "%s(%s%s)" % (m["inst"], m["channel"], cam), str(f.get("seq")),
                str(f.get("type")), str(f.get("key")), fmt(f.get("local_e2e_ms"), 2),
                fmt(f.get("demux_wait_ms"), 2), fmt(f.get("pkt_iat_ms"), 2), fmt(f.get("send_to_recv_ms"), 2),
                fmt(f.get("decode_call_ms"), 2), fmt(f.get("inflight"), 0), fmt(f.get("loop_ms"), 2),
                fmt(f.get("conv_ms"), 2), str(f.get("published")), str(f.get("pts_map")),
            ])
        lines.extend(md_table(
            ["time", "inst(通道/相机)", "seq", "type", "key", "e2e", "demux", "iat", "str", "dcall", "inflight", "loop", "conv", "published", "pts_map"],
            frows))
        add()
    else:
        add("本日志没有 `kind=frame` 记录；无法做逐帧下钻与慢帧 Top-N。")
        add()

    # 9. 时间趋势
    add("## 9. 时间趋势（按分钟/自适应分桶，全实例窗口中位数）")
    add()
    trows = trend_table(metrics, max_rows=15)
    if trows:
        lines.extend(md_table(
            ["时段", "窗口数", "e2e50", "e2e95", "e2e99", "demux95", "str95", "dcall95", "cpu中位", "cpu最大", "inflight", "decFps"],
            trows))
    else:
        add("无 summary 数据。")
    add()

    # 10. 判定清单自动检查
    add("## 10. 判定清单自动检查（只罗列证据，不替代人工结论）")
    add()
    checks = []
    checks.append(["吞吐/实时性", "rate<1 窗口=%d；pkt/dec fps 中位范围=%s/%s" % (
        all_rate_lt1,
        fmt(min([m["pkt_fps"] for m in metrics if m["pkt_fps"] is not None] or [None]), 2),
        fmt(max([m["pkt_fps"] for m in metrics if m["pkt_fps"] is not None] or [None]), 2)),
        "异常" if all_rate_lt1 else "未见持续落后"])
    checks.append(["背压/重连", "send_eagain 非零=%d；reconnect 非零=%d" % (all_eagain, all_reconn),
                   "异常" if (all_eagain or all_reconn) else "未见"])
    checks.append(["软解/稀疏", "hw=false 窗口=%d；decode_mode!=0 窗口=%d；sparse=%d；key_filtered=%d" % (
        all_hwfalse, all_mode, sum(m["sparse_nz"] for m in metrics), sum(m["keyflt_nz"] for m in metrics)), "检查"]) 
    checks.append(["消费端", "consumer_missed=%d；seq_gap>1 窗口=%d；slot_age.p95 中位=%s ms" % (
        all_cmiss, all_cgap, fmt(median([m["stat_med"]["slot95"] for m in metrics]))), "检查"])
    checks.append(["源端/demux", "demux.max>=%g ms 窗口=%d（焦点 %d）；最大=%s ms" % (
        args.stall_ms, len(stalls),
        sum(1 for e in stalls if focus_m and e["pid"] == focus_m["pid"] and e["inst"] == focus_m["inst"]),
        fmt(stalls[0]["demux_max"] if stalls else None)), "见 §6"])
    checks.append(["转换/worker", "conv.p95 中位范围=%s–%s ms；cpu 中位=%s%%；最大=%s%%" % (
        fmt(median([m["stat_med"]["conv95"] for m in metrics])), fmt(max([m["stat_med"]["conv95"] or 0 for m in metrics] or [0])),
        fmt(cpu["baseline_med"]), fmt(cpu["max"])), "见 §3/§7"])
    checks.append(["inflight", "跳变实例数=%d（%s）" % (
        len(transitions), ",".join(str(t["inst"]) for t in transitions) or "无"), "见 §5"])
    checks.append(["逐帧完整性", "frame 记录=%d；pts_map=false=%d；pts 非单调=%d；epoch=%s" % (
        sum(m["n_frame"] for m in metrics),
        sum(m["frame_integrity"]["pts_map_false"] for m in metrics),
        sum(m["frame_integrity"]["pts_nonmono"] for m in metrics),
        {str(m["inst"]): m["frame_integrity"]["epochs"] for m in metrics if m["n_frame"]}), "检查"])
    lines.extend(md_table(["检查项", "自动检查结果", "提示"], checks))
    add()

    # 11. 建议下一步
    add("## 11. 自动生成的下一步建议")
    add()
    if stalls:
        add("- 对 `demux_wait_ms.max>=%g ms` 的窗口做源侧/抓包核对（NVR/摄像头发送、RTSP 重传、网络抖动）；重点时间：%s。"
            % (args.stall_ms, ", ".join("%s(inst%s)" % (ts_str(e["ts"]), e["inst"]) for e in stalls[:8])))
    if focus_m and focus_m["cams"] and app_info and app_info.get("intervals"):
        add("- 优先复核应用日志出图间隔主异常时间与 §4 焦点实例窗口的对应关系；若应用间隔异常而不伴 decoder `demux/iat` 尖峰，转查 producer 线程调度/GIL/CPU 尖峰。")
    if transitions:
        add("- 对 `inflight 1→2` 实例可短时开启 `ASCEND_DEC_LOG_SAMPLE=1` 抓过渡前后逐帧，确认是解码管线/驱动多缓冲一帧还是流参数/重排变化。")
    if not all_frames:
        add("- 当前为 summary-only 日志；如需逐帧因果链，请改用 `ASCEND_DEC_LOG=frames`（建议短时采样 `SAMPLE=10` + `SLOW_MS=200`）另存新文件。")
    add("- 复测时请使用新日志文件或记录快照时间；输出文件是追加写，混入旧轮日志会污染会话/时间范围。")
    add("- 业务阈值（可接受的 `local_e2e_ms` / 出图间隔 / 帧率）确认后，应将其作为本工具判定通过线的外部输入，而非硬编码在脚本中。")
    add()
    return "\n".join(lines) + "\n"


def resolve_focus(args, metrics, app_info):
    if args.focus_inst is not None:
        try:
            target = int(args.focus_inst)
        except ValueError:
            raise SystemExit("--focus-inst 需为整数")
        matches = [m for m in metrics if str(m["inst"]) == str(target)]
        if not matches:
            raise SystemExit("未找到 inst=%s 的会话" % target)
        return matches[0], "--focus-inst 指定"
    if args.focus_camera is not None:
        if not app_info.get("mapping"):
            raise SystemExit("--focus-camera 需要同时提供包含 [Producer-N] 映射的 --app-log")
        try:
            cam = int(args.focus_camera)
        except ValueError:
            raise SystemExit("--focus-camera 需为整数")
        locs = app_info["mapping"].get(cam, [])
        if not locs:
            raise SystemExit("应用日志中未找到相机 %s 的 Producer 映射" % cam)
        matches = []
        for m in metrics:
            sess_loc = (m["host"], m["port"], m["channel"])
            if any(loc_matches(sess_loc, loc) for loc in locs):
                matches.append(m)
        if not matches:
            raise SystemExit("相机 %s 映射 %s 未匹配到任何 decoder 会话" % (cam, locs))
        if len(matches) > 1:
            raise SystemExit("相机 %s 匹配到多个会话 inst=%s，请改用 --focus-inst 指定" % (cam, [m["inst"] for m in matches]))
        return matches[0], "--focus-camera %s + --app-log 映射" % cam
    if args.focus_channel is not None:
        ch = str(args.focus_channel)
        matches = [m for m in metrics if str(m["channel"]) == ch]
        if not matches:
            raise SystemExit("未找到通道 %s 的会话（可用 --focus-inst 或 --focus-camera）" % ch)
        if len(matches) > 1:
            raise SystemExit("通道 %s 匹配到多个会话 inst=%s，请改用 --focus-inst" % (ch, [m["inst"] for m in matches]))
        return matches[0], "--focus-channel %s" % ch
    # 自动选择：优先最大 e2e 单窗，其次最大 demux 单窗
    if not metrics:
        return None, "无会话"
    top = max(metrics, key=lambda m: (m["stat_max"]["e2eMax"] or -1, m["stat_max"]["demuxMax"] or -1))
    return top, "自动选择（未指定重点；按最大 e2e 窗口）"


def main(argv=None):
    parser = argparse.ArgumentParser(description="分析 ASCEND_DEC_LOG JSONL 并输出 Markdown 报告草稿")
    parser.add_argument("input", help="JSONL 日志路径")
    parser.add_argument("--app-log", default="", help="可选应用日志（解析 Producer 相机映射与解码出图间隔）")
    parser.add_argument("--focus-inst", default=None, help="重点 decoder inst")
    parser.add_argument("--focus-camera", default=None, help="重点应用相机编号（需配合 --app-log 映射）")
    parser.add_argument("--focus-channel", default=None, help="重点源通道号，如 1401/1701")
    parser.add_argument("--top", type=int, default=10, help="各 Top 表条数")
    parser.add_argument("--stall-ms", type=float, default=DEFAULT_STALL_MS, help="demux_wait.max 停顿告警阈值（ms）")
    parser.add_argument("--cpu-spike-pct", type=float, default=DEFAULT_CPU_SPIKE_PCT, help="CPU 尖峰告警阈值（%%）")
    parser.add_argument("--output", "-o", default="", help="输出 Markdown 文件；空则打印到 stdout")
    args = parser.parse_args(argv)
    if args.top < 1:
        raise SystemExit("--top 必须 >= 1")
    if not os.path.exists(args.input):
        raise SystemExit("日志文件不存在: %s" % args.input)

    rows, meta = load_snapshot(args.input)
    sessions, other_kinds = build_sessions(rows)
    app_info = parse_app_log(args.app_log) if args.app_log else {"mapping": {}, "intervals": {}}
    metrics = summarize_sessions(sessions, app_info)
    focus_m, focus_reason = resolve_focus(args, metrics, app_info)
    text = build_markdown(args, rows, meta, sessions, other_kinds, metrics, app_info, focus_m, focus_reason)
    if args.output:
        out_dir = os.path.dirname(os.path.abspath(args.output))
        if out_dir and not os.path.isdir(out_dir):
            os.makedirs(out_dir)
        with open(args.output, "w", encoding="utf-8") as fh:
            fh.write(text)
        print("report written: %s (%d chars)" % (args.output, len(text)))
    else:
        sys.stdout.write(text)
    return 0


if __name__ == "__main__":
    sys.exit(main())
