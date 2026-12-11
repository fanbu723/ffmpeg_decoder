#!/usr/bin/env bash
# =============================================================================
# check_sophon_env.sh — 校验 Sophon FFmpeg / libsophon 环境是否满足构建与运行
#
# Sophon 平台的 FFmpeg 由官方 SDK 预装（/opt/sophon/sophon-ffmpeg-latest），
# 与本项目一起使用的 libsophon 运行时位于 /opt/sophon/libsophon-current，
# 均不需要从源码编译。本脚本只做只读检查：
#   1) 头文件 / 动态库是否存在；
#   2) FFmpeg 是否为带 bmcodec 的 Sophon 版（含 h264_bm / hevc_bm 解码器）；
#   3) libsophon 运行时库能否被动态链接器找到；
#   4) 设备节点（/dev/bmdev-ctl、/dev/bm-vpp 等）是否就绪；
#   5) c++14 / cmake / python3 / pybind11（仅在构建 py 模块时需要）。
#
# 用法:
#   bash ffmpeg/check_sophon_env.sh
#   FFMPEG_ROOT=/opt/sophon/sophon-ffmpeg-latest bash ffmpeg/check_sophon_env.sh
# =============================================================================
set -u

FFMPEG_ROOT=${FFMPEG_ROOT:-/opt/sophon/sophon-ffmpeg-latest}
LIBSOPHON_ROOT=${LIBSOPHON_ROOT:-/opt/sophon/libsophon-current}
fail=0

say()  { printf '%s\n' "$*"; }
ok()   { printf '  [ OK ] %s\n' "$*"; }
bad()  { printf '  [FAIL] %s\n' "$*"; fail=1; }
warn() { printf '  [warn] %s\n' "$*"; }

say "== FFmpeg =="
say "FFMPEG_ROOT=$FFMPEG_ROOT"
if [ -f "$FFMPEG_ROOT/include/libavcodec/avcodec.h" ]; then
  ok "头文件 $FFMPEG_ROOT/include/libavcodec/avcodec.h"
else
  bad "缺少头文件 $FFMPEG_ROOT/include/libavcodec/avcodec.h"
fi
if ls "$FFMPEG_ROOT/lib"/libavcodec.so* >/dev/null 2>&1; then
  ok "动态库 $FFMPEG_ROOT/lib/libavcodec.so*"
else
  bad "缺少 $FFMPEG_ROOT/lib/libavcodec.so*"
fi
if [ -x "$FFMPEG_ROOT/bin/ffmpeg" ]; then
  ver=$("$FFMPEG_ROOT/bin/ffmpeg" -hide_banner -version 2>/dev/null | head -1)
  ok "ffmpeg: $ver"
  if "$FFMPEG_ROOT/bin/ffmpeg" -hide_banner -decoders 2>/dev/null \
       | grep -qE '\bh264_bm\b'; then
    ok "含 h264_bm 解码器"
  else
    bad "未发现 h264_bm 解码器（不是 bmcodec 版 FFmpeg？）"
  fi
  if "$FFMPEG_ROOT/bin/ffmpeg" -hide_banner -decoders 2>/dev/null \
       | grep -qE '\bhevc_bm\b'; then
    ok "含 hevc_bm 解码器"
  else
    warn "未发现 hevc_bm 解码器（HEVC 硬解不可用）"
  fi
else
  warn "缺少 $FFMPEG_ROOT/bin/ffmpeg（仅编译库不需要，探测脚本会用到）"
fi

say "== libsophon =="
say "LIBSOPHON_ROOT=$LIBSOPHON_ROOT"
for lib in libbmvideo.so libbmlib.so; do
  if ls "$LIBSOPHON_ROOT/lib/$lib"* >/dev/null 2>&1; then
    ok "存在 $LIBSOPHON_ROOT/lib/$lib*"
  else
    bad "缺少 $LIBSOPHON_ROOT/lib/$lib*"
  fi
done
if command -v ldconfig >/dev/null 2>&1 && ldconfig -p 2>/dev/null | grep -q libbmvideo; then
  ok "动态链接器可解析 libbmvideo（ld.so.cache 已登记）"
else
  warn "ld.so.cache 未登记 libbmvideo，运行时需 LD_LIBRARY_PATH=$LIBSOPHON_ROOT/lib"
fi

say "== 设备节点 =="
for dev in /dev/bmdev-ctl /dev/bm-vpp /dev/bm-tpu0; do
  if [ -e "$dev" ]; then ok "$dev"; else warn "缺少 $dev（无硬解/无设备）"; fi
done

say "== 构建工具 =="
for c in cmake gcc g++; do
  if command -v "$c" >/dev/null 2>&1; then ok "$c $($c --version 2>/dev/null | head -1)"; else bad "缺少 $c"; fi
done
if command -v python3 >/dev/null 2>&1; then
  ok "python3 $(python3 --version 2>&1)"
  if python3 -c 'import pybind11; print(pybind11.get_cmake_dir())' >/dev/null 2>&1; then
    ok "pybind11 $(python3 -c 'import pybind11; print(pybind11.__version__)' 2>/dev/null)"
  else
    warn "未安装 pybind11（构建 py 模块需要：pip install 'pybind11>=2.6'）"
  fi
  if python3 -c 'import numpy' >/dev/null 2>&1; then
    ok "numpy $(python3 -c 'import numpy; print(numpy.__version__)' 2>/dev/null)"
  else
    warn "未安装 numpy（运行 py 模块需要）"
  fi
else
  bad "缺少 python3"
fi

say ""
if [ "$fail" -ne 0 ]; then
  say "结果：存在硬性问题，请先修复上面 [FAIL] 项。"
  exit 1
fi
say "结果：环境检查通过。"
