#!/bin/bash
# =============================================================
# 在容器 nofar8.3RC1-20260811-df 中构建 py_videodec.so（pybind11 模块）
#
# 用法：
#   1) 进入/执行于容器（/data 已挂载，源码在 /data/dongfan/ascend_decoder）
#   2) bash build_py.sh
#
# 依赖（容器内）：
#   - python3.8 + numpy + pybind11（pip install pybind11）
#   - 昇腾 FFmpeg：/app/ffmpeg-ascend（含 h264_ascend/h265_ascend 硬解）
#   - gcc / cmake
# =============================================================
set -e
cd "$(dirname "$0")"

PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"
export PKG_CONFIG_PATH="/app/ffmpeg-ascend/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

rm -rf build_py
cmake -B build_py -S . \
  -DBUILD_PY_MODULE=ON \
  -Dpybind11_DIR="$PYBIND11_DIR"
cmake --build build_py -j"$(nproc)"

echo "============================================================"
echo "产物: $(pwd)/py_videodec.so"
echo "部署：拷贝到盒子上 PYTHONPATH 目录（如 /app/ascend/cpp-libs/）替换旧 py_videodec.so，"
echo "      并确保 LD_LIBRARY_PATH 含 /app/ffmpeg-ascend/lib 与昇腾运行库。"
echo "============================================================"
