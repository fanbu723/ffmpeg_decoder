#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OPT-005 回归：同 device 多次创建/释放 VDEC 通道（默认与固定 channel_id）。

运行：
  SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_channel_release.py -q

未设置 SAMPLE_MP4、未构建 py_videodec 或当前环境未走硬解时 skip。
可选环境变量：CHANNEL_RELEASE_ITERS（默认 20）、DEVICE_ID（默认 0）。
"""

import os
import sys
import time

import pytest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = os.path.join(REPO_ROOT, "build")
if BUILD_DIR not in sys.path:
    sys.path.insert(0, BUILD_DIR)


def _sample_path():
    path = os.environ.get("SAMPLE_MP4")
    if not path or not os.path.isfile(path):
        pytest.skip("未提供 SAMPLE_MP4（本地 mp4 路径），跳过通道释放回归")
    return path


def _make_decoder(py_videodec, sample, channel_id):
    device_id = int(os.environ.get("DEVICE_ID", "0"))
    return py_videodec.RtspDecoder(
        sample, target_fps=2.0, device_id=device_id, channel_id=channel_id)


def _run_release_loop(py_videodec, sample, channel_id):
    iters = int(os.environ.get("CHANNEL_RELEASE_ITERS", "20"))
    max_release_s = 0.0
    for i in range(iters):
        dec = _make_decoder(py_videodec, sample, channel_id)
        if not dec.used_hw():
            dec.release()
            pytest.skip("当前环境未走硬解（未创建 VDEC 通道），跳过 channel_id=%s" % channel_id)
        frame = dec.decode_frame()
        t0 = time.perf_counter()
        dec.release()
        release_s = time.perf_counter() - t0
        max_release_s = max(max_release_s, release_s)
        assert frame is not None, "第 %d 次迭代未取到帧" % i
        assert release_s < 2.0, "第 %d 次 release 耗时 %.3fs 超过 2s" % (i, release_s)
    return max_release_s


@pytest.mark.parametrize("channel_id", [pytest.param(-1, id="default"), pytest.param(5, id="fixed5")])
def test_release_same_channel_repeatedly(channel_id):
    pytest.importorskip("py_videodec")
    sample = _sample_path()
    import py_videodec  # noqa: E402
    _run_release_loop(py_videodec, sample, channel_id)
