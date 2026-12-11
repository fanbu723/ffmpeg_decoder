#!/bin/bash
# =============================================================
# build.sh — 多后端统一构建（同一条源码树，编译期选择硬件后端）
#
# 用法：
#   bash build.sh                          # 默认 ascend + cli
#   bash build.sh sophon                   # 指定后端，默认 cli
#   bash build.sh sophon py                # 指定后端 + 产物（cli|py|lib|all）
#   bash build.sh jetson all               # cli + py
#   FFMPEG_ROOT=/path/to/ffmpeg bash build.sh sophon
#
# 后端：
#   ascend  昇腾（h264_ascend / h265_ascend，pkg-config 找 FFmpeg）
#   jetson  Jetson（h264_nvmpi / hevc_nvmpi，FFmpeg 6.0）
#   sophon  Sophon（h264_bm / hevc_bm，sophon-ffmpeg 4.1.3）
#
# 产物（统一输出到 build/ 根目录，按后端命名）：
#   build/<backend>_decoder        CLI 可执行文件
#   build/lib<backend>_decoder.so  共享解码核心（CLI / py 均链接）
#   build/py_<backend>_decoder.so  pybind11 模块
#
# 构建树（中间文件，按后端隔离）：
#   build/<backend>/cpp            cli / lib 的 cmake 构建树
#   build/<backend>/py             py 模块的 cmake 构建树
# =============================================================
set -e
cd "$(dirname "$0")"

BACKEND="ascend"
ACTION="cli"
for arg in "$@"; do
    case "$arg" in
        ascend|jetson|sophon) BACKEND="$arg" ;;
        cli|py|lib|all)       ACTION="$arg" ;;
        -h|--help|help)
            sed -n '3,25p' "$0"; exit 0 ;;
        *)
            echo "未知参数: $arg" >&2
            echo "用法: bash build.sh [ascend|jetson|sophon] [cli|py|lib|all]" >&2
            exit 1 ;;
    esac
done

echo "==> 后端: $BACKEND  产物: $ACTION"
[ -n "${FFMPEG_ROOT:-}" ] && echo "==> FFMPEG_ROOT=$FFMPEG_ROOT"

CMAKE_COMMON=(-DDECODER_BACKEND="$BACKEND" -DDECODER_OUTPUT_DIR="${PWD}/build")

build_lib() {
    echo "==> 构建共享库: lib${BACKEND}_decoder.so"
    rm -rf "build/${BACKEND}/cpp"
    cmake -B "build/${BACKEND}/cpp" -S . -DBUILD_PY_MODULE=OFF "${CMAKE_COMMON[@]}"
    cmake --build "build/${BACKEND}/cpp" --target "${BACKEND}_core" -j"$(nproc)"
    echo "产物: ${PWD}/build/lib${BACKEND}_decoder.so"
}

build_cli() {
    echo "==> 构建 CLI: ${BACKEND}_decoder + lib${BACKEND}_decoder.so"
    rm -rf "build/${BACKEND}/cpp"
    cmake -B "build/${BACKEND}/cpp" -S . -DBUILD_PY_MODULE=OFF "${CMAKE_COMMON[@]}"
    cmake --build "build/${BACKEND}/cpp" --target "${BACKEND}_decoder" -j"$(nproc)"
    echo "产物: ${PWD}/build/${BACKEND}_decoder, ${PWD}/build/lib${BACKEND}_decoder.so"
}

build_py() {
    echo "==> 构建 Python 模块: py_${BACKEND}_decoder.so + lib${BACKEND}_decoder.so"
    local pybind11_dir
    pybind11_dir="$(python3 -m pybind11 --cmakedir)"

    rm -rf "build/${BACKEND}/py"
    cmake -B "build/${BACKEND}/py" -S . \
        -DBUILD_PY_MODULE=ON \
        -Dpybind11_DIR="$pybind11_dir" \
        "${CMAKE_COMMON[@]}"
    cmake --build "build/${BACKEND}/py" --target "py_${BACKEND}_decoder" -j"$(nproc)"

    echo "============================================================"
    echo "产物: ${PWD}/build/py_${BACKEND}_decoder.so, ${PWD}/build/lib${BACKEND}_decoder.so"
    echo "部署：两者一起拷贝到目标机（lib${BACKEND}_decoder.so 须与 py 模块同目录）。"
    echo "      产物已带 rpath 指向 FFmpeg / 运行库目录；若目录变化，设置 LD_LIBRARY_PATH。"
    echo "============================================================"
}

case "$ACTION" in
    cli) build_cli ;;
    py)  build_py ;;
    lib) build_lib ;;
    all) build_cli; build_py ;;
esac