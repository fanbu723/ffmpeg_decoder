#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""解码核心冒烟测试：用 build/ascend_decoder 全解本地样本，与 ffprobe 帧数比对。

运行：
  SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_decoder_smoke.py -q

未设置 SAMPLE_MP4（或文件不存在）、未构建 build/ascend_decoder、找不到 ffprobe 时
均 skip 并说明原因。
"""

import glob
import os
import shutil
import subprocess

import pytest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
CLI = os.path.join(REPO_ROOT, "build", "ascend_decoder")
FFPROBE = os.environ.get("FFPROBE") or shutil.which("ffprobe")


def _sample_path():
    path = os.environ.get("SAMPLE_MP4")
    if not path or not os.path.isfile(path):
        pytest.skip("未提供 SAMPLE_MP4（本地 mp4 路径），跳过解码核心冒烟测试")
    return path


def _expected_frames(sample):
    if not FFPROBE:
        pytest.skip("找不到 ffprobe，无法统计样本帧数")
    proc = subprocess.run(
        [FFPROBE, "-hide_banner", "-v", "error", "-select_streams", "v:0",
         "-count_frames", "-show_entries", "stream=nb_read_frames",
         "-of", "default=nokey=1:noprint_wrappers=1", sample],
        capture_output=True, text=True, timeout=60)
    out = proc.stdout.strip()
    if proc.returncode != 0 or not out.isdigit():
        pytest.skip("ffprobe 无法统计样本帧数（%s）" % (proc.stderr.strip() or out))
    return int(out)


@pytest.fixture(scope="module")
def sample():
    return _sample_path()


@pytest.mark.skipif(not os.path.isfile(CLI),
                    reason="未构建 build/ascend_decoder（先执行 bash build.sh cli）")
@pytest.mark.parametrize("extra_args", [
    pytest.param(["--sw"], id="sw"),
    pytest.param([], id="auto"),
])
def test_decoder_smoke_full_decode(sample, tmp_path, extra_args):
    expected = _expected_frames(sample)
    outdir = tmp_path / "captures"
    proc = subprocess.run(
        [CLI, "-i", sample, "-o", str(outdir), "-f", "0", "--decode-mode", "0"]
        + list(extra_args),
        capture_output=True, text=True, timeout=180)
    assert proc.returncode == 0, proc.stderr[-2000:]
    saved = sorted(glob.glob(str(outdir / "*.jpg")))
    assert len(saved) == expected, (
        "保存帧数 %d 与 ffprobe 帧数 %d 不一致\n%s"
        % (len(saved), expected, proc.stderr[-2000:]))
