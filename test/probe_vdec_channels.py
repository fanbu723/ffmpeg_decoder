#!/usr/bin/env python3
# -*- coding: utf-8 -*-
"""轻量 VDEC 通道上限/泄漏探针（每 device 创建 0..N-1 通道后统计）。

用法：
  source scripts/env.sh
  python3 test/probe_vdec_channels.py --devices 0,1 --channels 256 --json

输出字段：device / requested / created / existent / not_ready / other /
leaked_hint（EXIST 或 SYS_NOT_READY 的疑似残留/异常通道）。
"""
import argparse
import json
import os
import subprocess
import sys

REPO_ROOT = os.path.dirname(os.path.dirname(os.path.abspath(__file__)))
BUILD_DIR = os.path.join(REPO_ROOT, "build")
SRC = os.path.join(REPO_ROOT, "test", "probe_vdec_channels.cpp")
BIN = os.path.join(BUILD_DIR, "probe_vdec_channels")


def _ascend_toolkit():
    return os.environ.get("ASCEND_TOOLKIT_HOME") or "/usr/local/Ascend/ascend-toolkit/latest"


def _env():
    env = os.environ.copy()
    tk = _ascend_toolkit()
    libs = [os.path.join(tk, "lib64"), os.path.join(tk, "runtime", "lib64")]
    old = env.get("LD_LIBRARY_PATH", "")
    env["LD_LIBRARY_PATH"] = ":".join(libs) + (":" + old if old else "")
    return env, tk


def ensure_bin(force=False):
    if (not force and os.path.isfile(BIN) and
            os.path.getmtime(BIN) >= os.path.getmtime(SRC)):
        return
    env, tk = _env()
    inc = os.path.join(tk, "include")
    libdir = os.path.join(tk, "lib64")
    cc = os.environ.get("CXX", "g++")
    cmd = [cc, "-O2", "-std=c++14", "-I" + inc, SRC, "-L" + libdir,
           "-lascendcl", "-lacl_dvpp_mpi", "-Wl,-rpath," + libdir, "-o", BIN]
    proc = subprocess.run(cmd, env=env, capture_output=True, text=True)
    if proc.returncode != 0:
        sys.exit("编译 probe_vdec_channels 失败:\n%s" % proc.stderr[-3000:])


def main():
    ap = argparse.ArgumentParser(description="VDEC 通道上限/泄漏探针")
    ap.add_argument("--devices", default="0")
    ap.add_argument("--channels", type=int, default=256)
    ap.add_argument("--width", type=int, default=1920)
    ap.add_argument("--height", type=int, default=1080)
    ap.add_argument("--json", action="store_true")
    ap.add_argument("--rebuild", action="store_true")
    args = ap.parse_args()

    ensure_bin(force=args.rebuild)
    env, _ = _env()
    results = []
    for dev in [int(x) for x in args.devices.split(",") if x.strip() != ""]:
        cmd = [BIN, "--device", str(dev), "--channels", str(args.channels),
               "--width", str(args.width), "--height", str(args.height)]
        proc = subprocess.run(cmd, env=env, capture_output=True, text=True, timeout=120)
        line = next((l for l in reversed(proc.stdout.splitlines())
                     if l.strip().startswith("{")), None)
        if line is None:
            results.append({"device": dev, "created": 0, "error":
                            (proc.stderr or proc.stdout)[-300:]})
        else:
            results.append(json.loads(line))

    if args.json:
        print(json.dumps(results, ensure_ascii=False, indent=2))
    else:
        for r in results:
            print("dev%s: created=%s/%s existent=%s not_ready=%s other=%s leaked_hint=%s" % (
                r.get("device"), r.get("created"), r.get("requested"),
                r.get("existent"), r.get("not_ready"), r.get("other"),
                r.get("leaked_hint", r.get("error", ""))))
    return 0


if __name__ == "__main__":
    sys.exit(main())
