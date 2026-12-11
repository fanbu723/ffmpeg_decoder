cmake_minimum_required(VERSION 3.10)
project(JetsonDecoder)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 最终构建产物（.so / CLI 可执行文件）统一输出目录。
# 默认输出到各构建树内（不污染源码树）；build.sh 通过 -DJETSON_OUTPUT_DIR 指向
# 项目根的 build/，让 build/cpp 与 build/py 两个构建树的产物都落到同一个 build/ 目录。
set(JETSON_OUTPUT_DIR "${CMAKE_BINARY_DIR}" CACHE PATH
    "最终构建产物输出目录（.so / 可执行文件）")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${JETSON_OUTPUT_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${JETSON_OUTPUT_DIR})

# ---- FFmpeg（Jetson nvmpi 定制版，FFmpeg 6.0）----
# FFMPEG_ROOT 解析顺序：
#   1) -DFFMPEG_ROOT=...
#   2) 环境变量 FFMPEG_ROOT
#   3) 本仓库内自编 FFmpeg：temp/ffmpeg/build/ffmpeg-nvmpi
#      （由 ffmpeg/ffmpeg_build.jetson.sh 生成；容器内挂载为 /work）
#   4) 旧默认路径（nfr-alg-rt 的预编译包）
if(NOT FFMPEG_ROOT)
    if(DEFINED ENV{FFMPEG_ROOT})
        set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
    elseif(EXISTS
           "${CMAKE_CURRENT_SOURCE_DIR}/temp/ffmpeg/build/ffmpeg-nvmpi/include/libavcodec/avcodec.h")
        set(FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/temp/ffmpeg/build/ffmpeg-nvmpi")
    else()
        set(FFMPEG_ROOT
            "/home/nvidia/dongfan/nfr-alg-rt/3rdlibs/arm/ffmpeg_nvmpi_aarch64")
    endif()
endif()
message(STATUS "使用 FFmpeg: ${FFMPEG_ROOT}")

set(FFMPEG_INCLUDE_DIR "${FFMPEG_ROOT}/include")

# 库目录布局：预编译包用 new-libs/，本仓库自编 FFmpeg 用 lib/，两者都支持。
set(FFMPEG_LIB_DIR "")
foreach(_ff_lib_candidate "${FFMPEG_ROOT}/new-libs" "${FFMPEG_ROOT}/lib")
    if(EXISTS "${_ff_lib_candidate}")
        file(GLOB _ff_probe "${_ff_lib_candidate}/libavcodec.so*")
        if(_ff_probe)
            set(FFMPEG_LIB_DIR "${_ff_lib_candidate}")
            break()
        endif()
    endif()
endforeach()

if(NOT EXISTS "${FFMPEG_INCLUDE_DIR}/libavcodec/avcodec.h")
    message(FATAL_ERROR "找不到 FFmpeg 头文件: ${FFMPEG_INCLUDE_DIR}")
endif()
if(NOT FFMPEG_LIB_DIR)
    message(FATAL_ERROR
        "在 ${FFMPEG_ROOT} 下找不到 new-libs/ 或 lib/（libavcodec.so*）")
endif()
message(STATUS "使用 FFmpeg 库目录: ${FFMPEG_LIB_DIR}")

find_library(AVCODEC_LIB avcodec PATHS "${FFMPEG_LIB_DIR}" NO_DEFAULT_PATH)
find_library(AVFORMAT_LIB avformat PATHS "${FFMPEG_LIB_DIR}" NO_DEFAULT_PATH)
find_library(AVUTIL_LIB avutil PATHS "${FFMPEG_LIB_DIR}" NO_DEFAULT_PATH)
find_library(SWSCALE_LIB swscale PATHS "${FFMPEG_LIB_DIR}" NO_DEFAULT_PATH)

if(NOT AVCODEC_LIB OR NOT AVFORMAT_LIB OR NOT AVUTIL_LIB OR NOT SWSCALE_LIB)
    message(FATAL_ERROR "在 ${FFMPEG_LIB_DIR} 找不到 libav* 共享库")
endif()

set(FFMPEG_LIBS
    ${AVCODEC_LIB}
    ${AVFORMAT_LIB}
    ${AVUTIL_LIB}
    ${SWSCALE_LIB}
)
include_directories(${FFMPEG_INCLUDE_DIR})

# 运行时定位：优先同目录（$ORIGIN，libjetson_decoder.so），再找 nvmpi FFmpeg。
set(MY_RPATH "\$ORIGIN;${FFMPEG_LIB_DIR}")

# ---- 共享解码核心：libjetson_decoder.so ----
# 编译 decoder.cpp 为共享库，CLI 与 py_jetson_decoder 模块共用，也可被外部 C++ 程序直接链接。
add_library(jetson_core SHARED src/core/decoder.cpp)
target_include_directories(jetson_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(jetson_core PUBLIC
    ${FFMPEG_LIBS}
    pthread dl m
)
set_target_properties(jetson_core PROPERTIES
    OUTPUT_NAME jetson_decoder           # -> libjetson_decoder.so
    BUILD_RPATH "${FFMPEG_LIB_DIR}"
    INSTALL_RPATH "${FFMPEG_LIB_DIR}"
)

# ---- CLI：jetson_decoder（链接共享解码核心）----
add_executable(jetson_decoder src/cli/jetson_decoder.cpp)
target_link_libraries(jetson_decoder PRIVATE jetson_core)
set_target_properties(jetson_decoder PROPERTIES
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- pybind11 模块：py_jetson_decoder.so（API 兼容旧 py_videodec）----
option(BUILD_PY_MODULE "Build pybind11 py_jetson_decoder module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_jetson_decoder src/python/py_jetson_decoder_bind.cpp)
    target_link_libraries(py_jetson_decoder PRIVATE jetson_core)
    # 去掉 pybind11 默认的 Python ABI 后缀（.cpython-38-aarch64-linux-gnu.so），
    # 固定输出为 py_jetson_decoder.so，便于按固定文件名部署。
    set_target_properties(py_jetson_decoder PROPERTIES
        PREFIX ""
        SUFFIX ".so"
        BUILD_RPATH "${MY_RPATH}"
        INSTALL_RPATH "${MY_RPATH}"
    )
endif()
