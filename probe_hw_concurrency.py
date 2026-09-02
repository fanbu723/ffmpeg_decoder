#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
并发硬解通道上限探针：同时开 N 路，统计每路是否昇腾硬解（used_hw），
用于找到 310P3 等型号单 device 的 VDEC 硬解通道拐点。

用法（盒子上）：
  # 方式 A：同一个 URL 并发开 N 路（最快，每路占 1 个 vdec channel）
  python3 probe_hw_concurrency.py --url "rtsp://10.201.1.53:554/openUrl/xxxx" \
      --streams 8 --device-id 0

  # 方式 B：现申请不同摄像头 indexCode（更接近真实，需业务 modules）
  python3 probe_hw_concurrency.py --indexes 0001,0002,... --streams 16 --device-id 1

说明：
  - 每路并发：申请 URL -> 构造 RtspDecoder -> 等 1 帧 -> 记录 used_hw/decoder_name -> 释放
  - Auto 下硬解失败会回退软解（used_hw=False 且 decoder_name=hevc/h264），
    所以 "hw 路数" 的拐点即该 device 能同时硬解的上限
  - 建议 N 从小到大（4/8/16/24/32）逐次跑，观察 hw 数不再增长即为上限
"""
import argparse
import os
import sys
import time
from concurrent.futures import ThreadPoolExecutor, as_completed

try:
    import py_ascend_decoder as pyv
except ImportError:
    # 与 repro 脚本一致：从上层目录补路径（盒子通常已配 PYTHONPATH）
    sys.path.insert(0, os.path.dirname(os.path.dirname(os.path.abspath(__file__))))
    import py_ascend_decoder as pyv


def open_one(url, device_id, idx):
    """并发单路：构造解码器并取 1 帧，返回 (idx, hw/sw/err, decoder_name, frames, errmsg)。"""
    t0 = time.time()
    try:
        dec = pyv.RtspDecoder(url, 0, 50, 0, 0, device_id)
        frames = 0
        deadline = time.time() + 8.0
        while time.time() < deadline:
            f = dec.decode_frame()
            if f is not None and getattr(f, "size", 0):
                frames += 1
                break
        hw = dec.used_hw()
        name = dec.decoder_name()
        dec.release()
        return idx, ("hw" if hw else "sw"), name, frames, round(time.time() - t0, 2), None
    except Exception as exc:  # 构造/解码失败（含硬解彻底失败等）
        return idx, "err", "", 0, round(time.time() - t0, 2), str(exc)[:120]


def load_indexes(path):
    with open(path, "r", encoding="utf-8") as f:
        return [ln.strip() for ln in f if ln.strip()]


def main():
    ap = argparse.ArgumentParser(description="并发硬解通道上限探针")
    ap.add_argument("--url", default=None,
                    help="单个 RTSP URL，--streams 并发开 N 路（无需海康 API）")
    ap.add_argument("--index-file", default=None,
                    help="每行一个 indexCode 的文件（需业务 modules.utils.hik_rtsp）")
    ap.add_argument("--indexes", default=None,
                    help="逗号分隔 indexCode（需业务 modules.utils.hik_rtsp）")
    ap.add_argument("--streams", type=int, default=8, help="并发路数（默认 8）")
    ap.add_argument("--device-id", type=int, default=0, help="昇腾设备号（默认 0）")
    args = ap.parse_args()

    if not args.url and not args.indexes and not args.index_file:
        ap.error("请用 --url 或 --indexes/--index-file 提供流")

    # 取 N 个流的“url 提供器”：indexCode 模式并发内各自现申请
    providers = []
    if args.url:
        providers = [(f"url{i}", args.url) for i in range(args.streams)]
    else:
        try:
            from modules.utils.hik_rtsp import hik_api_init
        except ImportError:
            sys.exit("需在业务目录运行以 import modules.utils.hik_rtsp，或用 --url")
        api = hik_api_init()
        if args.indexes:
            codes = [x.strip() for x in args.indexes.split(",") if x.strip()]
        else:
            codes = load_indexes(args.index_file)
        codes = codes[: args.streams]
        providers = [(c, None) for c in codes]  # None = 线程内现申请

    def _get_url(code_or_url):
        if code_or_url[1] is None:  # indexCode
            u = api.get_cameras_preview_url(code_or_url[0])
            return code_or_url[0], u
        return code_or_url

    print(f"并发 {len(providers)} 路，device_id={args.device_id}，"
          f"模块: {pyv.__file__}")

    started = time.time()
    results = []
    with ThreadPoolExecutor(max_workers=args.streams) as ex:
        futs = []
        for idx, item in enumerate(providers):
            code, u = _get_url(item)
            futs.append(ex.submit(open_one, u, args.device_id, idx))
        for f in as_completed(futs):
            results.append(f.result())
    results.sort(key=lambda r: r[0])
    total = time.time() - started

    nhw = nsw = nerr = 0
    print("-" * 70)
    for idx, kind, name, frames, cost, err in results:
        tag = "硬解" if kind == "hw" else ("软解" if kind == "sw" else "失败")
        if kind == "hw": nhw += 1
        elif kind == "sw": nsw += 1
        else: nerr += 1
        print(f"[{idx + 1:>2}/{len(providers)}] {tag:>3}  {name:<14} "
              f"帧={frames} 耗时={cost}s" + (f"  异常:{err}" if err else ""))
    print("-" * 70)
    print(f"硬解 {nhw} 路 | 软解 {nsw} 路 | 失败 {nerr} 路 | 全程 {total:.1f}s")
    print(f"提示：若 nhw < {len(providers)}，该 device 硬解通道上限约为 {nhw} 路；"
          f"继续加大 --streams 观察 nhw 是否增长即可确认拐点。")


if __name__ == "__main__":
    main()
