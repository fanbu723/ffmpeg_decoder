#!/bin/bash
# =============================================================
# build.sh — 构建 nvidia_decoder 项目（三种产物：cli / py / lib）
#
# 用法：
#   bash build.sh           # 默认 = cli
#   bash build.sh cli       # 构建 CLI：nvidia_decoder + libvideodec-c++.so
#   bash build.sh py        # 构建 Python 模块：py_videodec.so + libvideodec-c++.so
#   bash build.sh lib       # 只构建共享解码核心：libvideodec-c++.so
#   bash build.sh all       # cli + py 都构建
#
# 构建树（中间文件，统一在 build/ 下，分 cpp / py 两个子目录）：
#   build/cpp             cli / lib 的 cmake 构建树
#   build/py              py 模块的 cmake 构建树
#
# 产物（统一输出到 build/ 根目录）：
#   build/nvidia_decoder        CLI 可执行文件
#   build/libvideodec-c++.so    共享解码核心（cli / py 均链接它，外部 C++ 也可链接）
#   build/py_videodec.so        pybind11 模块（import py_videodec）
#
# FFmpeg 选择顺序（含 nvdec/cuvid 的 NVIDIA 硬解 FFmpeg，可用
# ffmpeg/ffmpeg_build.nvidia.sh 编译）：
#   NVIDIA_FFMPEG_PREFIX → /app/ffmpeg-nvidia → temp/ffmpeg/build/ffmpeg-nvidia
#   都找不到时：cli/lib 回退系统 pkg-config FFmpeg，py 模块报错退出。
# py 模块另需：python3 + numpy + pybind11（pip install pybind11）、gcc / cmake。
# =============================================================
set -e
cd "$(dirname "$0")"

# 选择带 nvdec/cuvid 的 FFmpeg（目录需含 lib/pkgconfig）；required=1 时找不到则失败。
resolve_ffmpeg() {
    local required="${1:-0}" cand
    for cand in "${NVIDIA_FFMPEG_PREFIX:-}" /app/ffmpeg-nvidia \
                "${PWD}/temp/ffmpeg/build/ffmpeg-nvidia"; do
        [ -n "$cand" ] || continue
        [ -d "$cand/lib/pkgconfig" ] || continue
        export PKG_CONFIG_PATH="${cand}/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
        echo "==> 使用 FFmpeg: ${cand}"
        return 0
    done
    if [ "${required}" = "1" ]; then
        echo "ERROR: 找不到 NVIDIA FFmpeg（NVIDIA_FFMPEG_PREFIX / /app/ffmpeg-nvidia / temp/ffmpeg/build/ffmpeg-nvidia）" >&2
        return 1
    fi
    echo "==> 未找到 NVIDIA FFmpeg，回退系统 pkg-config FFmpeg"
    return 0
}

build_lib() {
    echo "==> 构建共享库: libvideodec-c++.so"
    resolve_ffmpeg 0
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让本构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF -DNVIDIA_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target nvidia_core -j"$(nproc)"
    echo "产物: ${PWD}/build/libvideodec-c++.so"
}

build_cli() {
    echo "==> 构建 CLI: nvidia_decoder + libvideodec-c++.so"
    resolve_ffmpeg 0
    rm -rf build/cpp
    # 显式关掉 py 模块：避免默认 ON 的 option 让 CLI 构建也去要 pybind11
    cmake -B build/cpp -S . -DBUILD_PY_MODULE=OFF -DNVIDIA_OUTPUT_DIR="${PWD}/build"
    cmake --build build/cpp --target nvidia_decoder -j"$(nproc)"
    echo "产物: ${PWD}/build/nvidia_decoder, ${PWD}/build/libvideodec-c++.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_videodec.so + libvideodec-c++.so"
    PYBIND11_DIR="$(python3 -m pybind11 --cmakedir)"
    resolve_ffmpeg 1 || exit 1

    rm -rf build/py
    cmake -B build/py -S . \
      -DBUILD_PY_MODULE=ON \
      -Dpybind11_DIR="$PYBIND11_DIR" \
      -DNVIDIA_OUTPUT_DIR="${PWD}/build"
    cmake --build build/py --target py_videodec -j"$(nproc)"

    echo "============================================================"
    echo "产物: ${PWD}/build/py_videodec.so, ${PWD}/build/libvideodec-c++.so"
    echo "部署：两者一起拷贝到目标机（libvideodec-c++.so 须与 py_videodec.so 同目录），"
    echo "      并确保目标机已安装 NVIDIA 驱动（libcuda/libnvcuvid）及所用 FFmpeg 的 lib。"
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
