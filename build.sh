#!/bin/bash
# =============================================================
# build.sh — 构建 ascend_decoder 项目（三种产物：cli / py / lib）
#
# 用法：
#   bash build.sh           # 默认 = cli
#   bash build.sh cli       # 构建 CLI：ascend_decoder + libascend_decoder.so
#   bash build.sh py        # 构建 Python 模块：py_ascend_decoder.so + libascend_decoder.so
#   bash build.sh lib       # 只构建共享解码核心：libascend_decoder.so
#   bash build.sh all       # cli + py 都构建
#
# 构建树（中间文件，统一在 build/ 下，分 cpp / py 两个子目录）：
#   build/cpp             cli / lib 的 cmake 构建树
#   build/py              py 模块的 cmake 构建树
#
# 产物（统一输出到 build/ 根目录）：
#   build/ascend_decoder        CLI 可执行文件
#   build/libascend_decoder.so  共享解码核心（cli / py 均链接它，外部 C++ 也可链接）
#   build/py_ascend_decoder.so  pybind11 模块
#
# CLI/lib 构建可用系统 FFmpeg；py 模块须在昇腾容器内
# （如 nofar8.3RC1-20260811-df，链接 /app/ffmpeg-ascend）：
#   - python3 + numpy + pybind11（pip install pybind11）
#   - 昇腾 FFmpeg：/app/ffmpeg-ascend（含 h264_ascend/h265_ascend 硬解）
#   - gcc / cmake
# =============================================================
set -e
cd "$(dirname "$0")"

build_lib() {
    echo "==> 构建共享库: libascend_decoder.so"
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让本构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF -DASCEND_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target ascend_core -j"$(nproc)"
    echo "产物: ${PWD}/build/libascend_decoder.so"
}

build_cli() {
    echo "==> 构建 CLI: ascend_decoder + libascend_decoder.so"
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让 CLI 构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF -DASCEND_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target ascend_decoder -j"$(nproc)"
    echo "产物: ${PWD}/build/ascend_decoder, ${PWD}/build/libascend_decoder.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_ascend_decoder.so + libascend_decoder.so"
    PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"
    # 默认用容器内 /app/ffmpeg-ascend；可用 ASCEND_FFMPEG_PREFIX 指向
    # ffmpeg/ffmpeg_build.ascend.sh 编出的 temp/ffmpeg/build/ffmpeg-ascend。
    ASCEND_FFMPEG_PREFIX="${ASCEND_FFMPEG_PREFIX:-/app/ffmpeg-ascend}"
    echo "==> 使用 FFmpeg: ${ASCEND_FFMPEG_PREFIX}"
    export PKG_CONFIG_PATH="${ASCEND_FFMPEG_PREFIX}/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

    rm -rf build/py
    cmake -B build/py -S . \
      -DBUILD_PY_MODULE=ON \
      -Dpybind11_DIR="$PYBIND11_DIR" \
      -DASCEND_OUTPUT_DIR="${PWD}/build"
    cmake --build build/py --target py_ascend_decoder -j"$(nproc)"

    echo "============================================================"
    echo "产物: ${PWD}/build/py_ascend_decoder.so, ${PWD}/build/libascend_decoder.so"
    echo "部署：两者一起拷贝到盒子上（libascend_decoder.so 须与 py_ascend_decoder.so 同目录），"
    echo "      并确保 LD_LIBRARY_PATH 含 /app/ffmpeg-ascend/lib 与昇腾运行库。"
    echo "============================================================"
}

case "${1:-cli}" in
    cli)  build_cli ;;
    py)   build_py ;;
    lib)  build_lib ;;
    all)  build_cli; build_py ;;
    *)
        echo "用法: bash build.sh [cli|py|lib|all]  (默认 cli)"
        exit 1
        ;;
esac
