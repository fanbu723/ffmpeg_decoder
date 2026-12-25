#!/bin/bash
# =============================================================
# build.sh — 构建 ascend_decoder 项目（三种产物：cli / py / lib）
#
# 用法：
#   bash build.sh           # 默认 = cli
#   bash build.sh cli       # 构建 CLI：ascend_decoder + libvideodec-c++.so
#   bash build.sh py        # 构建 Python 模块：py_videodec.so + libvideodec-c++.so
#   bash build.sh lib       # 只构建共享解码核心：libvideodec-c++.so
#   bash build.sh all       # cli + py 都构建
#
# 构建树（中间文件，统一在 build/ 下，分 cpp / py 两个子目录）：
#   build/cpp             cli / lib 的 cmake 构建树
#   build/py              py 模块的 cmake 构建树
#
# 产物（统一输出到 build/ 根目录）：
#   build/ascend_decoder        CLI 可执行文件
#   build/libvideodec-c++.so    共享解码核心（cli / py 均链接它，外部 C++ 也可链接）
#   build/py_videodec.so        pybind11 模块（import py_videodec）
#
# 可选独立 FFmpeg 前缀查找顺序（硬解由 VisionSDK DVPP VDEC 提供，
# 解码核心仍依赖 FFmpeg libav* 做解复用、软解回退、swscale 与 JPEG 编码）：
#   ASCEND_FFMPEG_PREFIX → /app/ffmpeg-ascend → temp/ffmpeg/build/ffmpeg-ascend
#   都找不到时使用系统 pkg-config FFmpeg。
# py 模块另需：python3 + numpy + pybind11（pip install pybind11）、gcc / cmake。
# =============================================================
set -e
cd "$(dirname "$0")"

# 选择独立 FFmpeg 安装前缀（目录需含 lib/pkgconfig）；找不到则使用系统 FFmpeg。
resolve_ffmpeg() {
    local cand
    for cand in "${ASCEND_FFMPEG_PREFIX:-}" /app/ffmpeg-ascend \
                "${PWD}/temp/ffmpeg/build/ffmpeg-ascend"; do
        [ -n "$cand" ] || continue
        [ -d "$cand/lib/pkgconfig" ] || continue
        export PKG_CONFIG_PATH="${cand}/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
        echo "==> 使用 FFmpeg: ${cand}"
        return 0
    done
    echo "==> 未找到独立 FFmpeg 前缀，使用系统 pkg-config FFmpeg"
    return 0
}

build_lib() {
    echo "==> 构建共享库: libvideodec-c++.so"
    resolve_ffmpeg
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让本构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF -DASCEND_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target ascend_core -j"$(nproc)"
    echo "产物: ${PWD}/build/libvideodec-c++.so"
}

build_cli() {
    echo "==> 构建 CLI: ascend_decoder + libvideodec-c++.so"
    resolve_ffmpeg
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让 CLI 构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF -DASCEND_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target ascend_decoder -j"$(nproc)"
    echo "产物: ${PWD}/build/ascend_decoder, ${PWD}/build/libvideodec-c++.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_videodec.so + libvideodec-c++.so"
    PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"
    resolve_ffmpeg

    rm -rf build/py
    cmake -B build/py -S . \
      -DBUILD_PY_MODULE=ON \
      -Dpybind11_DIR="$PYBIND11_DIR" \
      -DASCEND_OUTPUT_DIR="${PWD}/build"
    cmake --build build/py --target py_videodec -j"$(nproc)"

    echo "============================================================"
    echo "产物: ${PWD}/build/py_videodec.so, ${PWD}/build/libvideodec-c++.so"
    echo "部署：两者一起拷贝到盒子上（libvideodec-c++.so 须与 py_videodec.so 同目录），"
    echo "      并确保 LD_LIBRARY_PATH 含昇腾运行库（若使用独立 FFmpeg 前缀还需含其 lib）。"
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
