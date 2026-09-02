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


def open_one(url, device_id, idx, stagger_ms=0):
    """并发单路：构造解码器并取 1 帧，返回 (idx, device, hw/sw/err, decoder_name, frames, errmsg)。
    stagger_ms>0 时按 idx 错峰启动（避免同一瞬间全部冲击 DVPP 通道创建）。"""
    if stagger_ms > 0:
        time.sleep(idx * stagger_ms / 1000.0)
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
        return idx, device_id, ("hw" if hw else "sw"), name, frames, round(time.time() - t0, 2), None
    except Exception as exc:  # 构造/解码失败（含硬解彻底失败等）
        return idx, device_id, "err", "", 0, round(time.time() - t0, 2), str(exc)[:120]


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
    ap.add_argument("--streams", type=int, default=8, help="并发路数（默认 8，均分到各 device）")
    ap.add_argument("--device-id", type=int, default=0, help="昇腾设备号（默认 0）")
    ap.add_argument("--devices", default=None,
                    help="逗号分隔的昇腾设备号，多核心时把路数均分，如 0,1（默认用 --device-id）")
    ap.add_argument("--stagger-ms", type=int, default=0,
                    help="错峰启动间隔(毫秒/路，默认 0=同时全开)。瞬时并发竞争时加大到 80~150 可显著提升硬解命中")
    args = ap.parse_args()

    if not args.url and not args.indexes and not args.index_file:
        ap.error("请用 --url 或 --indexes/--index-file 提供流")

    # 要用的 device 列表（路数均分到各核心，轮询分配）
    devices = ([int(x) for x in args.devices.split(",") if x.strip()]
               if args.devices else [args.device_id])
    if not devices:
        ap.error("--devices 为空")

    # 取待测流并均分：providers = (label, url_or_None, device_id)
    # url_or_None 为 None 表示 indexCode，线程内现申请
    providers = []
    if args.url:
        for i in range(args.streams):
            providers.append((f"url{i}", args.url, devices[i % len(devices)]))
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
        if args.streams > 0:
            codes = codes[: args.streams]
        for i, c in enumerate(codes):
            providers.append((c, None, devices[i % len(devices)]))

    def _get_url(item):
        label, u, dev = item
        if u is None:  # indexCode
            u = api.get_cameras_preview_url(label)
        return label, u, dev

    print(f"并发 {len(providers)} 路，device 列表={devices}，"
          f"错峰={args.stagger_ms}ms/路，模块: {pyv.__file__}")

    started = time.time()
    results = []
    with ThreadPoolExecutor(max_workers=len(providers) or 1) as ex:
        futs = []
        for idx, item in enumerate(providers):
            _, u, dev = _get_url(item)
            futs.append(ex.submit(open_one, u, dev, idx, args.stagger_ms))
        for f in as_completed(futs):
            results.append(f.result())
    results.sort(key=lambda r: r[0])
    total = time.time() - started

    print("-" * 72)
    for idx, dev, kind, name, frames, cost, err in results:
        tag = "硬解" if kind == "hw" else ("软解" if kind == "sw" else "失败")
        print(f"[{idx + 1:>2}/{len(providers)}] dev{dev}  {tag:>3}  {name:<14} "
              f"帧={frames} 耗时={cost}s" + (f"  异常:{err}" if err else ""))
    print("-" * 72)
    per = {}
    for _, dev, kind, *_ in results:
        c = per.setdefault(dev, [0, 0, 0])
        if kind == "hw": c[0] += 1
        elif kind == "sw": c[1] += 1
        else: c[2] += 1
    for dev in sorted(per):
        h, s, e = per[dev]
        print(f"device {dev}: 硬解 {h} 路 | 软解 {s} 路 | 失败 {e} 路")
    nhw = sum(v[0] for v in per.values())
    print(f"合计硬解 {nhw}/{len(providers)} 路 | 全程 {total:.1f}s")
    print(f"提示：若某 device 硬解数 < 其分到的路数，即达该核心通道上限；"
          f"加大 --streams（均分到 {devices}）看各自硬解数是否增长可确认拐点。")


if __name__ == "__main__":
    main()
