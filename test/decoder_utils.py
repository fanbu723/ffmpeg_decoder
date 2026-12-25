#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
decoder_utils.py — py_videodec 的小工具集

open_many(): 并行创建多路 RtspDecoder。

背景：单路构造包含打开 RTSP、读流信息、初始化昇腾 VDEC 解码器，约 1s 上下。
RtspDecoder 构造期已释放 GIL，所以用线程并发构造可以线性加速：
实测（sophon 分支 16 路）顺序 15.5s → 并发 1.0s（约 15×）。

昇腾多路硬解建议给同一 device 上的每路分配互不相同的 channel_id（见
ARCHITECTURE「多路硬解与 channel_id」）。VisionSDK VDEC 未指定时会从 0 起
自动寻找空闲通道。本函数默认 channel_id="auto"：按 device 分组从 0 起递增分配；
也可显式传整数、列表或 -1（交 VDEC 自动分配）。

生产接入建议：启动阶段用本函数（或等价的线程/协程）批量开流，
不要在主线程里一路一路顺序构造。

用法：
    from decoder_utils import open_many
    decoders, errors = open_many(urls,
        decoder_type=0, timeout_reconnect=50, target_fps=1.0,
        only_key_frame=False, device_id=0, decode_mode=2)

    # 多 device 轮询 + 每 device 自动分配 channel_id：
    decoders, errors = open_many(urls, device_id=[0, 1], decode_mode=2)
"""

from concurrent.futures import ThreadPoolExecutor


def open_many(urls, max_workers=None, *, device_id=0, channel_id="auto", **kwargs):
    """并行构造 RtspDecoder。

    Args:
        urls: URL 列表（可重复；每项一个实例）。
        max_workers: 并发线程数，默认等于 urls 数量。
        device_id: 单个设备号，或设备号列表（列表时按顺序轮询分配）。
        channel_id: "auto"（默认，按 device 分组 0..N-1 递增）/ 整数（所有路共用，
                    仅单路场景）/ 列表（逐路指定）/ -1（不设置，交 VDEC 自动寻找空闲通道）。
        **kwargs: 透传给 py_videodec.RtspDecoder 的其余命名参数。

    Returns:
        (decoders, errors)
        decoders: 成功构造的 RtspDecoder 列表（顺序不保证与 urls 一致）。
        errors: [(url, exception), ...]。
    """
    import py_videodec as pysv  # 延迟导入，便于仅测量时缺失报错更清晰

    urls = list(urls)
    if not urls:
        return [], []
    if max_workers is None:
        max_workers = len(urls)

    devices = list(device_id) if isinstance(device_id, (list, tuple)) else [device_id]
    chans = list(channel_id) if isinstance(channel_id, (list, tuple)) else None
    next_chan = {}   # device -> 下一个 channel_id（"auto" 分配用）
    per_args = []
    for k, u in enumerate(urls):
        dev = devices[k % len(devices)] if len(devices) > 1 else devices[0]
        if chans is not None:
            ch = chans[k]
        elif channel_id == "auto":
            ch = next_chan.get(dev, 0)
            next_chan[dev] = ch + 1
        elif isinstance(channel_id, int):
            ch = channel_id
        else:   # None / -1：不设置
            ch = -1
        per_args.append((u, dev, ch))

    def _one(item):
        u, dev, ch = item
        try:
            return pysv.RtspDecoder(u, device_id=dev, channel_id=ch, **kwargs), None
        except Exception as exc:  # noqa: BLE001
            return None, (u, exc)

    with ThreadPoolExecutor(max_workers=max_workers) as ex:
        results = list(ex.map(_one, per_args))

    decoders = [d for d, _ in results if d is not None]
    errors = [e for _, e in results if e is not None]
    return decoders, errors
