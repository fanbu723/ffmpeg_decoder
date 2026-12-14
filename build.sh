#!/bin/bash
# =============================================================
# build.sh — 构建 sophon_decoder 项目（三种产物：cli / py / lib）
#
# 用法：
#   bash build.sh           # 默认 = cli
#   bash build.sh cli       # 构建 CLI：sophon_decoder + libsophon_decoder.so
#   bash build.sh py        # 构建 Python 模块：py_sophon_decoder.so + libsophon_decoder.so
#   bash build.sh lib       # 只构建共享解码核心：libsophon_decoder.so
#   bash build.sh all       # cli + py 都构建
#   FFMPEG_ROOT=/path/to/sophon-ffmpeg bash build.sh
#
# 构建树（中间文件，统一在 build/ 下，分 cpp / py 两个子目录）：
#   build/cpp             cli / lib 的 cmake 构建树
#   build/py              py 模块的 cmake 构建树
#
# 产物（统一输出到 build/ 根目录）：
#   build/sophon_decoder        CLI 可执行文件
#   build/libsophon_decoder.so  共享解码核心（cli / py 均链接它，外部 C++ 也可链接）
#   build/py_sophon_decoder.so  pybind11 模块
#
# 依赖：
#   - Sophon 官方 FFmpeg（FFmpeg 4.1.3-sophon，含 h264_bm/hevc_bm 硬解 + jpeg_bm），
#     默认 /opt/sophon/sophon-ffmpeg-latest（可用 FFMPEG_ROOT 覆盖）
#   - libsophon 运行时（默认 /opt/sophon/libsophon-current）
#   - py 模块额外需要 python3-dev + python3-numpy + pybind11（>=2.6，含 py::module_）
# =============================================================
set -e
cd "$(dirname "$0")"

# FFmpeg 路径解析：环境变量 FFMPEG_ROOT > Sophon SDK 默认路径
if [ -z "${FFMPEG_ROOT:-}" ]; then
    if [ -f "/opt/sophon/sophon-ffmpeg-latest/include/libavcodec/avcodec.h" ]; then
        FFMPEG_ROOT=/opt/sophon/sophon-ffmpeg-latest
    else
        FFMPEG_ROOT=/opt/sophon/sophon-ffmpeg-latest
    fi
fi
echo "==> 使用 FFmpeg: $FFMPEG_ROOT"
if [ ! -f "$FFMPEG_ROOT/include/libavcodec/avcodec.h" ]; then
    echo "ERROR: 未找到 $FFMPEG_ROOT/include/libavcodec/avcodec.h" >&2
    echo "       请确认已安装 Sophon SDK（sophon-ffmpeg-latest），或用 FFMPEG_ROOT 指定。" >&2
    exit 1
fi

build_lib() {
    echo "==> 构建共享库: libsophon_decoder.so"
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让本构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF \
      -DFFMPEG_ROOT="$FFMPEG_ROOT" -DSOPHON_OUTPUT_DIR="${PWD}/build" \
      -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    cmake --build build/cpp --target sophon_core -j"$(nproc)"
    echo "产物: ${PWD}/build/libsophon_decoder.so"
}

build_cli() {
    echo "==> 构建 CLI: sophon_decoder + libsophon_decoder.so"
    rm -rf build/cpp
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF \
      -DFFMPEG_ROOT="$FFMPEG_ROOT" -DSOPHON_OUTPUT_DIR="${PWD}/build" \
      -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    cmake --build build/cpp --target sophon_decoder -j"$(nproc)"
    echo "产物: ${PWD}/build/sophon_decoder, ${PWD}/build/libsophon_decoder.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_sophon_decoder.so + libsophon_decoder.so"
    PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"

    rm -rf build/py
    cmake -B build/py -S . \
      -DBUILD_PY_MODULE=ON \
      -DFFMPEG_ROOT="$FFMPEG_ROOT" \
      -Dpybind11_DIR="$PYBIND11_DIR" \
      -DSOPHON_OUTPUT_DIR="${PWD}/build" \
      -DCMAKE_EXPORT_COMPILE_COMMANDS=ON
    cmake --build build/py --target py_sophon_decoder -j"$(nproc)"

    echo "============================================================"
    echo "产物: ${PWD}/build/py_sophon_decoder.so, ${PWD}/build/libsophon_decoder.so"
    echo "部署：两者一起拷贝到目标机（libsophon_decoder.so 须与 py_sophon_decoder.so 同目录）。"
    echo "      构建产物已带 rpath 指向 ${FFMPEG_ROOT} 与 libsophon 的库目录；"
    echo "      若目录变化，需设置 LD_LIBRARY_PATH 包含该目录。"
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