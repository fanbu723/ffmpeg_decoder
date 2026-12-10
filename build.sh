#!/bin/bash
# =============================================================
# build.sh — 构建 jetson_decoder 项目（三种产物：cli / py / lib）
#
# 用法：
#   bash build.sh           # 默认 = cli
#   bash build.sh cli       # 构建 CLI：jetson_decoder + libjetson_decoder.so
#   bash build.sh py        # 构建 Python 模块：py_jetson_decoder.so + libjetson_decoder.so
#   bash build.sh lib       # 只构建共享解码核心：libjetson_decoder.so
#   bash build.sh all       # cli + py 都构建
#   FFMPEG_ROOT=/path/to/ffmpeg_nvmpi_aarch64 bash build.sh
#
# 构建树（中间文件，统一在 build/ 下，分 cpp / py 两个子目录）：
#   build/cpp             cli / lib 的 cmake 构建树
#   build/py              py 模块的 cmake 构建树
#
# 产物（统一输出到 build/ 根目录）：
#   build/jetson_decoder        CLI 可执行文件
#   build/libjetson_decoder.so  共享解码核心（cli / py 均链接它，外部 C++ 也可链接）
#   build/py_jetson_decoder.so  pybind11 模块
#
# 依赖：
#   - Jetson nvmpi FFmpeg（FFmpeg 6.0，含 h264_nvmpi/hevc_nvmpi 硬解）
#     默认优先本仓库自编的 temp/ffmpeg/build/ffmpeg-nvmpi，
#     否则回退 /home/nvidia/dongfan/nfr-alg-rt/3rdlibs/arm/ffmpeg_nvmpi_aarch64
#   - py 模块额外需要 python3-dev + python3-numpy + pybind11-dev + g++/make
# =============================================================
set -e
cd "$(dirname "$0")"

# FFmpeg 路径解析：
#   1) 环境变量 FFMPEG_ROOT
#   2) 本仓库自编 FFmpeg：temp/ffmpeg/ffmpeg_build.jetson.sh 的产物
#      （容器内即 /work/temp/ffmpeg/build/ffmpeg-nvmpi）
#   3) 旧默认预编译包路径
if [ -z "${FFMPEG_ROOT:-}" ]; then
    if [ -f "$PWD/temp/ffmpeg/build/ffmpeg-nvmpi/include/libavcodec/avcodec.h" ]; then
        FFMPEG_ROOT="$PWD/temp/ffmpeg/build/ffmpeg-nvmpi"
    else
        FFMPEG_ROOT=/home/nvidia/dongfan/nfr-alg-rt/3rdlibs/arm/ffmpeg_nvmpi_aarch64
    fi
fi
echo "==> 使用 FFmpeg: $FFMPEG_ROOT"

build_lib() {
    echo "==> 构建共享库: libjetson_decoder.so"
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让本构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF \
      -DFFMPEG_ROOT="$FFMPEG_ROOT" -DJETSON_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target jetson_core -j"$(nproc)"
    echo "产物: ${PWD}/build/libjetson_decoder.so"
}

build_cli() {
    echo "==> 构建 CLI: jetson_decoder + libjetson_decoder.so"
    rm -rf build/cpp
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF \
      -DFFMPEG_ROOT="$FFMPEG_ROOT" -DJETSON_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target jetson_decoder -j"$(nproc)"
    echo "产物: ${PWD}/build/jetson_decoder, ${PWD}/build/libjetson_decoder.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_jetson_decoder.so + libjetson_decoder.so"
    PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"

    rm -rf build/py
    cmake -B build/py -S . \
      -DBUILD_PY_MODULE=ON \
      -DFFMPEG_ROOT="$FFMPEG_ROOT" \
      -Dpybind11_DIR="$PYBIND11_DIR" \
      -DJETSON_OUTPUT_DIR="${PWD}/build"
    cmake --build build/py --target py_jetson_decoder -j"$(nproc)"

    echo "============================================================"
    echo "产物: ${PWD}/build/py_jetson_decoder.so, ${PWD}/build/libjetson_decoder.so"
    echo "部署：两者一起拷贝到目标机（libjetson_decoder.so 须与 py_jetson_decoder.so 同目录）。"
    echo "      构建产物已带 rpath 指向 ${FFMPEG_ROOT} 的库目录；"
    echo "      若目录变化，需设置 LD_LIBRARY_PATH 包含该目录及 Jetson multimedia 库。"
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
