#!/usr/bin/env python3
"""analyze_decoder_log.py 的标准库自测。

运行：
  python3 skills/decoder-log-analysis/scripts/test_analyze_decoder_log.py
"""

import datetime
import json
import os
import sys
import tempfile
import unittest

HERE = os.path.dirname(os.path.abspath(__file__))
sys.path.insert(0, HERE)
import analyze_decoder_log as ad  # noqa: E402


def local_ms(y, mo, d, h, mi, s):
    return int(datetime.datetime(y, mo, d, h, mi, s).timestamp() * 1000)


def make_summary(ts_ms, inst, channel, host, *, dt=1.0, inflight=1, e2e=(40.0, 80.0, 100.0, 90.0),
                 demux=(70.0, 80.0), iat=(70.0, 80.0), conv95=20.0, dec_fps=25.0, pub_fps=2.0,
                 cpu=230.0, consumer_calls=2, pkt_gap=0, st95=80.0, dcall95=80.0,
                 reconnect=0, eagain=0, pts_map_miss=0, late_reset=0):
    return {
        "kind": "summary", "pid": 100, "inst": inst, "ts_ms": ts_ms, "dt_s": dt,
        "src": "rtsp://***@%s/Streaming/Channels/%s" % (host, channel),
        "prefix": "[test] ", "decoder": "h265_visionsdk", "hw": True, "channel_id": -1,
        "decode_mode": 0, "target_fps": 0.0, "sparse_tail": 0, "live": True,
        "pkt_fps": dec_fps, "decoded_fps": dec_fps, "published_fps": pub_fps, "saved_fps": 0.0,
        "decoded_media_rate": 1.0, "pkt_drift_ms": -800.0, "dec_drift_ms": -500.0,
        "demux_wait_ms": {"n": 1, "avg": demux[0], "p50": demux[0], "p95": demux[0], "p99": demux[1], "min": 0.0, "max": demux[1]},
        "pkt_iat_ms": {"n": 1, "avg": iat[0], "p50": iat[0], "p95": iat[0], "p99": iat[1], "min": 0.0, "max": iat[1]},
        "pkt_delta_ms": {"n": 1, "avg": 40.0, "p50": 40.0, "p95": 40.0, "p99": 40.0, "min": 40.0, "max": 40.0},
        "pkt_jitter_ms": {"n": 1, "avg": 0.0, "p50": 0.0, "p95": 0.0, "p99": 0.0, "min": 0.0, "max": 0.0},
        "pkt_gap": pkt_gap,
        "send_to_recv_ms": {"n": 1, "avg": st95, "p50": st95, "p95": st95, "p99": st95, "min": 0.0, "max": st95},
        "decode_call_ms": {"n": 1, "avg": dcall95, "p50": dcall95, "p95": dcall95, "p99": dcall95, "min": 0.0, "max": dcall95},
        "loop_ms": {"n": 1, "avg": 90.0, "p50": 90.0, "p95": 90.0, "p99": 90.0, "min": 0.0, "max": 90.0},
        "local_e2e_ms": {"n": 1, "avg": e2e[0], "p50": e2e[0], "p95": e2e[1], "p99": e2e[2], "min": 0.0, "max": e2e[3]},
        "conv_ms": {"n": 1, "avg": conv95, "p50": conv95, "p95": conv95, "p99": conv95, "min": 0.0, "max": conv95},
        "encode_ms": None, "write_ms": None, "save_ms": None,
        "inflight": inflight, "inflight_max": inflight + 1,
        "send_eagain": eagain, "send_eagain_total": eagain, "pts_map_miss": pts_map_miss,
        "sparse_dropped": 0, "pacing_skip": 22, "pacing_late_reset": late_reset, "key_filtered": 0,
        "conv_sws": 2, "consumer_calls": consumer_calls,
        "consumer_missed_frames": 0, "consumer_seq_gap_max": 0,
        "slot_age_ms": {"n": 1, "avg": 1.0, "p50": 1.0, "p95": 1.0, "p99": 1.0, "min": 0.0, "max": 1.0},
        "consumer_wait_ms": {"n": 1, "avg": 500.0, "p50": 500.0, "p95": 500.0, "p99": 500.0, "min": 0.0, "max": 500.0},
        "reconnect": reconnect, "reconnect_total": reconnect, "gop_ms": 2000.0,
        "cpu_pct": cpu,
        "width": 1920, "height": 1080, "pix_fmt": "nv12",
        "out_width": 0, "out_height": 0, "device_id": 0, "transport": "tcp",
        "device_jpeg": False, "jpeg_quality": 90,
        "vdec_frame_ms": {"n": 1, "avg": 10.0, "p50": 10.0, "p95": 10.0, "p99": 10.0, "min": 0.0, "max": 10.0},
        "vdec_get_wait_ms": {"n": 1, "avg": 0.2, "p50": 0.2, "p95": 0.2, "p99": 0.2, "min": 0.0, "max": 0.2},
        "d2h_ms": {"n": 1, "avg": 0.5, "p50": 0.5, "p95": 0.5, "p99": 0.5, "min": 0.0, "max": 0.5},
        "device_jpeg_ms": None,
        "worker_iter_ms": {"n": 1, "avg": 0.7, "p50": 0.7, "p95": 0.7, "p99": 0.7, "min": 0.0, "max": 0.7},
        "queue_wait_ms": {"n": 1, "avg": 2.0, "p50": 2.0, "p95": 2.0, "p99": 2.0, "min": 0.0, "max": 2.0},
        "d2h_bytes_per_s": 1000000.0, "d2h_gbps": 0.001,
        "send_buf_full_retry": 0, "send_buf_full_wait_ms": 0.0,
        "send_error": 0, "get_error": 0, "get_empty": 0, "display_skip": 0,
        "pkt_drift_stats_ms": {"n": 1, "avg": -1.0, "p50": -1.0, "p95": -1.0, "p99": -1.0, "min": -2.0, "max": 0.0},
        "dec_drift_stats_ms": {"n": 1, "avg": -1.0, "p50": -1.0, "p95": -1.0, "p99": -1.0, "min": -2.0, "max": 0.0},
        "error_count": 0, "error_total": 0, "last_error": "", "last_error_age_ms": -1.0,
        "rss_mb": 120.0, "hwm_mb": 130.0, "threads": 10, "fds": 30,
        "mono_ms": 1000.0, "schema_v": 2,
    }


def make_frame(ts_ms, inst, seq, e2e, *, demux=30.0, iat=40.0, st=35.0, dcall=35.0,
               inflight=1, loop=40.0, conv=-1.0, published=False, pts=None, pts_map=True):
    return {
        "kind": "frame", "pid": 100, "inst": inst, "epoch": 2, "seq": seq,
        "ts_ms": ts_ms, "pts": pts if pts is not None else 90000 + seq * 3600,
        "pts_ms": 1000.0 + seq * 40.0, "type": "B", "key": False, "pkt_size": 13000,
        "arr_wall_ms": ts_ms - demux, "demux_wait_ms": demux, "pkt_iat_ms": iat,
        "pkt_delta_ms": 40.0, "pkt_jitter_ms": iat - 40.0, "pkt_drift_ms": -800.0,
        "send_to_recv_ms": st, "decode_call_ms": dcall, "dec_drift_ms": -500.0,
        "since_key_ms": 600.0, "inflight": inflight, "pts_map": pts_map,
        "loop_ms": loop, "conv_ms": conv, "conv_path": "sws" if conv >= 0 else "none",
        "encode_ms": -1.0, "write_ms": -1.0, "save_ms": -1.0,
        "published": published, "saved": False, "pacing_skip": not published,
        "pacing_late_reset": False, "key_filtered": False, "local_e2e_ms": e2e,
    }


class AnalyzeDecoderLogTest(unittest.TestCase):
    def setUp(self):
        self.tmp = tempfile.TemporaryDirectory()
        base = local_ms(2026, 12, 16, 14, 10, 0)
        self.base = base
        self.rows = []
        # inst=1 local 1701 (相机5): 前3窗 inflight=1，第4窗起 inflight=2；第6窗源端停顿；其中一窗 CPU 尖峰
        for i in range(8):
            ts = base + i * 1000
            if i < 3:
                w = make_summary(ts, 1, "1701", "192.168.2.32:8554")
            else:
                w = make_summary(ts, 1, "1701", "192.168.2.32:8554", inflight=2,
                                 e2e=(82.0, 122.0, 142.0, 130.0), st95=122.0)
            if i == 5:  # 14:10:05 模拟源端停顿窗口
                w.update({
                    "decoded_fps": 8.0, "pkt_fps": 8.5, "published_fps": 0.8,
                    "consumer_calls": 1, "pkt_gap": 2,
                    "demux_wait_ms": {"n": 1, "avg": 500.0, "p50": 500.0, "p95": 500.0, "p99": 500.0, "min": 0.0, "max": 500.0},
                    "pkt_iat_ms": {"n": 1, "avg": 500.0, "p50": 500.0, "p95": 500.0, "p99": 500.0, "min": 0.0, "max": 500.0},
                    "local_e2e_ms": {"n": 1, "avg": 520.0, "p50": 520.0, "p95": 520.0, "p99": 520.0, "min": 0.0, "max": 520.0},
                })
            if i == 7:
                w["cpu_pct"] = 410.0
            self.rows.append(w)
        # inst=2 remote 1401 (相机1): 始终 inflight=1
        for i in range(8):
            self.rows.append(make_summary(base + 500 + i * 1000, 2, "1401", "221.226.147.226:6655"))
        # 一条坏行
        self.bad_line = "{bad json"
        # frames: 采样步长 10 + 一条强制慢帧 seq=55
        for seq, ts_off, e2e in [(10, 50, 35.0), (20, 450, 40.0), (30, 850, 40.0),
                                 (40, 1250, 42.0), (50, 1650, 40.0), (55, 1900, 250.0),
                                 (60, 2050, 40.0)]:
            self.rows.append(make_frame(base + ts_off, 1, seq, e2e))
        self.dec_path = os.path.join(self.tmp.name, "dec.jsonl")
        with open(self.dec_path, "w", encoding="utf-8") as f:
            for r in self.rows:
                f.write(json.dumps(r, ensure_ascii=False) + "\n")
            f.write(self.bad_line + "\n")

        self.app_path = os.path.join(self.tmp.name, "app.log")
        with open(self.app_path, "w", encoding="utf-8") as f:
            f.write("2026-12-16 14:10:01 - INFO - decoder.py:229 - [Producer-5] 开始处理解码任务: "
                    "rtsp://admin:secret@192.168.2.32:8554/Streaming/Channels/1701\n")
            f.write("2026-12-16 14:10:01 - INFO - decoder.py:229 - [Producer-1] 开始处理解码任务: "
                    "rtsp://admin:secret@221.226.147.226:6655/Streaming/Channels/1401\n")
            f.write("2026-12-16 14:10:33 - INFO - pipeline.py:952 -   相机 5: 解码2fps 窗口 平均=0.500s "
                    "最大=0.955s@14:10:06 [0-0.5=31 0.5-0.6=28 0.9-1=1] | 累计 平均=0.500s "
                    "最大=0.955s@14:10:06 [0-0.5=548 0.5-0.6=521 0.6-0.7=8 0.7-0.8=2 0.9-1=1]\n")

    def tearDown(self):
        self.tmp.cleanup()

    def test_parsers_and_metrics(self):
        rows, meta = ad.load_snapshot(self.dec_path)
        self.assertEqual(meta["bad"], 1)
        self.assertEqual(len(rows), len(self.rows))
        sessions, _ = ad.build_sessions(rows)
        app = ad.parse_app_log(self.app_path)
        self.assertEqual(app["mapping"][5][0], ("192.168.2.32", "8554", "1701"))
        self.assertEqual(len(app["intervals"][5]), 1)
        self.assertAlmostEqual(app["intervals"][5][0]["win_max"], 0.955)
        metrics = ad.summarize_sessions(sessions, app)
        by_inst = {m["inst"]: m for m in metrics}
        self.assertEqual(by_inst[1]["cams"], [5])
        self.assertEqual(by_inst[2]["cams"], [1])
        sampling = by_inst[1]["sampling"]
        self.assertEqual(sampling["step"], 10)
        self.assertEqual(sampling["forced"], 1)
        self.assertAlmostEqual(sampling["forced_min_e2e"], 250.0)
        transitions = ad.detect_transitions(metrics)
        self.assertEqual(len(transitions), 1)
        tr = transitions[0]
        self.assertEqual(tr["inst"], 1)
        self.assertEqual(tr["ts"], self.base + 3000)
        self.assertGreater(tr["e2e50_delta"], 35.0)
        stalls = ad.enrich_stall_events(metrics, 200.0)
        self.assertEqual(len(stalls), 1)
        self.assertEqual(stalls[0]["inst"], 1)
        self.assertAlmostEqual(stalls[0]["demux_max"], 500.0)
        cpu = ad.collect_cpu(metrics, 400.0)
        self.assertEqual(len(cpu["events"]), 1)
        self.assertAlmostEqual(cpu["events"][0]["peak"], 410.0)

    def test_focus_camera_and_markdown(self):
        rows, meta = ad.load_snapshot(self.dec_path)
        sessions, other_kinds = ad.build_sessions(rows)
        app = ad.parse_app_log(self.app_path)
        metrics = ad.summarize_sessions(sessions, app)
        args = ad.argparse.Namespace(
            input=self.dec_path, app_log=self.app_path, focus_inst=None, focus_camera="5",
            focus_channel=None, top=5, stall_ms=200.0, cpu_spike_pct=400.0, output="",
        )
        focus, reason = ad.resolve_focus(args, metrics, app)
        self.assertEqual(focus["inst"], 1)
        self.assertIn("--focus-camera 5", reason)
        text = ad.build_markdown(args, rows, meta, sessions, other_kinds, metrics, app, focus, reason)
        self.assertIn("自动分析报告", text)
        self.assertIn("`inflight 1→2` 跳变", text)
        self.assertIn("硬解阶段", text)
        self.assertIn("vdec_frame=10.0 ms", text)
        self.assertIn("相机5", text)
        # 应用日志主异常事件 14:10:06 落在停顿窗口附近（±3s 捕获 14:10:05/06/07）
        self.assertIn("源端/到达停顿", text)
        self.assertIn("0.955", text)
        self.assertNotIn("secret", text)  # 不外泄 URL 凭据
        # 输出文件模式
        out_path = os.path.join(self.tmp.name, "report.md")
        args.output = out_path
        rc = ad.main([
            self.dec_path, "--app-log", self.app_path, "--focus-camera", "5",
            "--top", "5", "--output", out_path,
        ])
        self.assertEqual(rc, 0)
        with open(out_path, encoding="utf-8") as f:
            data = f.read()
        self.assertIn("解码诊断日志自动分析报告", data)
        self.assertIn("源端/到达停顿", data)


if __name__ == "__main__":
    unittest.main()
