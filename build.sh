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
# 产物：
#   ascend_decoder        CLI 可执行文件（项目根目录）
#   src/libascend_decoder.so  共享解码核心（cli / py 均链接它，外部 C++ 也可链接）
#   src/py_ascend_decoder.so  pybind11 模块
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
    rm -rf build
    # 显式关掉 py 模块：避免默认 ON 的 option 让本构建也去要 pybind11
    cmake -B build -S . -DBUILD_PY_MODULE=OFF
    cmake --build build --target ascend_core -j"$(nproc)"
    echo "产物: $(pwd)/libascend_decoder.so"
}

build_cli() {
    echo "==> 构建 CLI: ascend_decoder + libascend_decoder.so"
    rm -rf build
    # 显式关掉 py 模块：避免默认 ON 的 option 让 CLI 构建也去要 pybind11
    cmake -B build -S . -DBUILD_PY_MODULE=OFF
    cmake --build build --target ascend_decoder -j"$(nproc)"
    echo "产物: $(pwd)/ascend_decoder, $(pwd)/src/libascend_decoder.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_ascend_decoder.so + libascend_decoder.so"
    PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"
    export PKG_CONFIG_PATH="/app/ffmpeg-ascend/lib/pkgconfig:${PKG_CONFIG_PATH:-}"

    rm -rf build_py
    cmake -B build_py -S . \
      -DBUILD_PY_MODULE=ON \
      -Dpybind11_DIR="$PYBIND11_DIR"
    cmake --build build_py --target py_ascend_decoder -j"$(nproc)"

    echo "============================================================"
    echo "产物: $(pwd)/src/py_ascend_decoder.so, $(pwd)/src/libascend_decoder.so"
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
