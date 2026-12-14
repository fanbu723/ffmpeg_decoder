#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""
decoder_utils.py — py_sophon_decoder 的小工具集

open_many(): 并行创建多路 RtspDecoder。

背景：单路构造包含打开 RTSP、读流信息、初始化 bm 解码器，约 0.9~1.1s。
RtspDecoder 构造期已释放 GIL，所以用线程并发构造可以线性加速：
实测 16 路顺序 15.5s → 并发 1.0s（约 15×）。

生产接入建议：启动阶段用本函数（或等价的线程/协程）批量开流，
不要在主线程里一路一路顺序构造。

用法：
    from decoder_utils import open_many
    decoders, errors = open_many(urls,
        decoder_type=0, timeout_reconnect=50, target_fps=1.0,
        only_key_frame=False, device_id=0, decode_mode=2)
"""

from concurrent.futures import ThreadPoolExecutor


def open_many(urls, max_workers=None, **kwargs):
    """并行构造 RtspDecoder。

    Args:
        urls: URL 列表（可重复；每项一个实例）。
        max_workers: 并发线程数，默认等于 urls 数量。
        **kwargs: 透传给 py_sophon_decoder.RtspDecoder 的命名参数。

    Returns:
        (decoders, errors)
        decoders: 成功构造的 RtspDecoder 列表（顺序不保证与 urls 一致）。
        errors: [(url, exception), ...]。
    """
    import py_sophon_decoder as pysv  # 延迟导入，便于仅测量时缺失报错更清晰

    urls = list(urls)
    if not urls:
        return [], []
    if max_workers is None:
        max_workers = len(urls)

    def _one(u):
        try:
            return pysv.RtspDecoder(u, **kwargs), None
        except Exception as exc:  # noqa: BLE001
            return None, (u, exc)

    with ThreadPoolExecutor(max_workers=max_workers) as ex:
        results = list(ex.map(_one, urls))

    decoders = [d for d, _ in results if d is not None]
    errors = [e for _, e in results if e is not None]
    return decoders, errors
