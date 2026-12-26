#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""OPT-114b 回归：设备侧帧回调（零整帧 D2H）。

运行：
  SAMPLE_MP4=/path/sample.mp4 python3 -m pytest test/test_device_callback.py -q

未设置 SAMPLE_MP4、未构建 libvideodec-c++.so 或当前环境未走硬解时 skip。
"""

import json
import os
import subprocess
import sys

import pytest

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = os.path.join(REPO_ROOT, "build")
HARNESS_SRC = os.path.join(REPO_ROOT, "test", "test_device_callback.cpp")
HARNESS_BIN = os.path.join(BUILD_DIR, "test_device_callback")


def _sample_path():
    path = os.environ.get("SAMPLE_MP4")
    if not path or not os.path.isfile(path):
        pytest.skip("未提供 SAMPLE_MP4（本地 mp4 路径），跳过设备回调回归")
    return path


def _run_env():
    env = os.environ.copy()
    parts = [BUILD_DIR]
    toolkit = env.get("ASCEND_TOOLKIT_HOME", "/usr/local/Ascend/ascend-toolkit/latest")
    parts += [os.path.join(toolkit, "lib64"), os.path.join(toolkit, "runtime", "lib64")]
    old = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = ":".join(parts) + (":" + old if old else "")
    return env


def _ensure_harness():
    lib = os.path.join(BUILD_DIR, "libvideodec-c++.so")
    if not os.path.isfile(lib):
        pytest.skip("未找到 build/libvideodec-c++.so（先执行 bash build.sh cli）")
    deps = [HARNESS_SRC, os.path.join(REPO_ROOT, "include", "decoder.h"),
            os.path.join(REPO_ROOT, "include", "log.hpp"), lib]
    if os.path.isfile(HARNESS_BIN) and all(
            os.path.isfile(d) and os.path.getmtime(d) <= os.path.getmtime(HARNESS_BIN)
            for d in deps):
        return HARNESS_BIN
    modules = ["libavcodec", "libavformat", "libavutil", "libswscale"]
    cflags = subprocess.check_output(["pkg-config", "--cflags"] + modules, text=True).split()
    libs = subprocess.check_output(["pkg-config", "--libs"] + modules, text=True).split()
    cc = os.environ.get("CXX", "g++")
    cmd = ([cc, "-O2", "-std=c++14", "-I" + os.path.join(REPO_ROOT, "include")] +
           cflags + [HARNESS_SRC, "-L" + BUILD_DIR, "-lvideodec-c++"] + libs +
           ["-lpthread", "-ldl", "-Wl,-rpath," + BUILD_DIR, "-o", HARNESS_BIN])
    proc = subprocess.run(cmd, capture_output=True, text=True)
    if proc.returncode != 0:
        pytest.skip("编译 test_device_callback 失败: %s" % proc.stderr[-1000:])
    return HARNESS_BIN


def test_device_frame_callback_zero_d2h(tmp_path):
    sample = _sample_path()
    harness = _ensure_harness()
    log_path = os.path.join(str(tmp_path), "dec.jsonl")
    env = _run_env()
    env.update({
        "ASCEND_DEC_LOG": "frames",
        "ASCEND_DEC_LOG_SAMPLE": "1",
        "ASCEND_DEC_LOG_INTERVAL": "0.05",
        "ASCEND_DEC_LOG_FILE": log_path,
        "PY_VIDEODEC_DECODER": "auto",
    })
    proc = subprocess.run([harness, sample], env=env, capture_output=True,
                          text=True, timeout=120)
    if proc.returncode == 77:
        pytest.skip("当前环境未走硬解，跳过设备回调回归：%s" % proc.stderr.strip())
    assert proc.returncode == 0, "harness failed rc=%d\nstdout=%s\nstderr=%s" % (
        proc.returncode, proc.stdout[-2000:], proc.stderr[-2000:])
    assert "RESULT" in proc.stdout

    rows = []
    with open(log_path, encoding="utf-8") as f:
        for line in f:
            line = line.strip()
            if line:
                rows.append(json.loads(line))
    frames = [r for r in rows if r.get("kind") == "frame"]
    summaries = [r for r in rows if r.get("kind") == "summary"]
    assert frames, "日志无 frame 记录"
    assert all(r.get("d2h_bytes") == 0 for r in frames), "回调模式不应产生整帧 D2H"
    assert summaries, "日志无 summary 记录"
    s = summaries[-1]
    assert s.get("device_callback") is True, s.get("device_callback")
    assert s.get("d2h_bytes_per_s") == 0.0, s.get("d2h_bytes_per_s")
