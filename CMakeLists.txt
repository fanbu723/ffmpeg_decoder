cmake_minimum_required(VERSION 3.10)
project(Decoder)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# =============================================================
# 统一构建：同一条源码树，通过 DECODER_BACKEND 选择硬件后端。
#
#   -DDECODER_BACKEND=ascend   昇腾 (h264_ascend / h265_ascend)
#   -DDECODER_BACKEND=jetson   Jetson (h264_nvmpi / hevc_nvmpi, FFmpeg 6.0)
#   -DDECODER_BACKEND=sophon   Sophon (h264_bm / hevc_bm, FFmpeg 4.1.3-sophon)
#
# 每个后端的实现（decoder.h/decoder.cpp + CLI + pybind11）完整放在
# src/backends/<backend>/，互不干扰；本文件只按后端拼接 FFmpeg 依赖与产物名。
#
# 产物（统一输出到 DECODER_OUTPUT_DIR，默认各构建树内）：
#   ${DECODER_BACKEND}_decoder       CLI 可执行文件
#   lib${DECODER_BACKEND}_decoder.so 共享解码核心（CLI / py 均链接）
#   py_${DECODER_BACKEND}_decoder.so pybind11 模块
# =============================================================
set(DECODER_BACKEND "ascend" CACHE STRING "硬件后端: ascend | jetson | sophon")
set_property(CACHE DECODER_BACKEND PROPERTY STRINGS ascend jetson sophon)

if(NOT DECODER_BACKEND MATCHES "^(ascend|jetson|sophon)$")
    message(FATAL_ERROR
        "DECODER_BACKEND='${DECODER_BACKEND}' 非法，必须是 ascend / jetson / sophon")
endif()

message(STATUS "解码后端: ${DECODER_BACKEND}")

# 最终构建产物统一输出目录（build.sh 指向项目根的 build/）。
set(DECODER_OUTPUT_DIR "${CMAKE_BINARY_DIR}" CACHE PATH
    "最终构建产物输出目录（.so / 可执行文件）")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${DECODER_OUTPUT_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${DECODER_OUTPUT_DIR})

set(BK "${DECODER_BACKEND}")
set(BK_DIR "${CMAKE_CURRENT_SOURCE_DIR}/src/backends/${BK}")

# 后端源码完整性检查（缺文件时给出明确报错，而非晦涩的编译错误）
foreach(_need decoder.h decoder.cpp ${BK}_decoder.cpp
              py_${BK}_decoder_bind.cpp py_${BK}_decoder_bind.hpp)
    if(NOT EXISTS "${BK_DIR}/${_need}")
        message(FATAL_ERROR "后端 '${BK}' 缺少源文件: ${BK_DIR}/${_need}")
    endif()
endforeach()

# ---- FFmpeg 依赖（按后端选择发现方式）----
if(DECODER_BACKEND STREQUAL "ascend")
    # 昇腾：custom FFmpeg，通过 pkg-config 定位。
    find_package(PkgConfig REQUIRED)
    pkg_check_modules(FFMPEG REQUIRED
        libavcodec
        libavformat
        libavutil
        libswscale
    )
    include_directories(${FFMPEG_INCLUDE_DIRS})
    # pkg-config 给出的 -L 目录不一定在默认链接路径中，显式加入更稳健。
    link_directories(${FFMPEG_LIBRARY_DIRS})
    set(FFMPEG_LIBS ${FFMPEG_LIBRARIES})
    set(MY_RPATH "\$ORIGIN")
    set(LINK_EXTRAS pthread dl m)
else()
    # jetson / sophon：预编译 FFmpeg，用 FFMPEG_ROOT 下的 lib/ 或 new-libs/。
    if(NOT FFMPEG_ROOT)
        if(DEFINED ENV{FFMPEG_ROOT})
            set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
        elseif(DECODER_BACKEND STREQUAL "sophon")
            set(FFMPEG_ROOT "/opt/sophon/sophon-ffmpeg-latest")
        else()  # jetson
            if(EXISTS "${CMAKE_CURRENT_SOURCE_DIR}/temp/ffmpeg/build/ffmpeg-nvmpi/include/libavcodec/avcodec.h")
                set(FFMPEG_ROOT "${CMAKE_CURRENT_SOURCE_DIR}/temp/ffmpeg/build/ffmpeg-nvmpi")
            else()
                set(FFMPEG_ROOT
                    "/home/nvidia/dongfan/nfr-alg-rt/3rdlibs/arm/ffmpeg_nvmpi_aarch64")
            endif()
        endif()
    endif()
    message(STATUS "使用 FFmpeg: ${FFMPEG_ROOT}")

    set(FFMPEG_INCLUDE_DIR "${FFMPEG_ROOT}/include")
    set(FFMPEG_LIB_DIR "")
    # 库目录布局：Sophon 官方包用 lib/，部分预编译包用 new-libs/，两者都兼容。
    foreach(_ff_lib_candidate "${FFMPEG_ROOT}/lib" "${FFMPEG_ROOT}/new-libs")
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
            "在 ${FFMPEG_ROOT} 下找不到 lib/ 或 new-libs/（libavcodec.so*）")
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
        ${AVCODEC_LIB} ${AVFORMAT_LIB} ${AVUTIL_LIB} ${SWSCALE_LIB})
    include_directories(${FFMPEG_INCLUDE_DIR})
    set(LINK_EXTRAS pthread dl m)

    if(DECODER_BACKEND STREQUAL "sophon")
        # libavcodec.so 自身 NEEDED libbmvideo/libbmlib；把 libsophon 加入 rpath，
        # 避免目标机 ld.so.conf 未登记时运行期找不到库。
        set(LIBSOPHON_ROOT "/opt/sophon/libsophon-current" CACHE PATH
            "libsophon 根目录（含 lib/libbmvideo.so 等）")
        set(MY_RPATH "\$ORIGIN;${FFMPEG_LIB_DIR};${LIBSOPHON_ROOT}/lib")
    else()  # jetson
        set(MY_RPATH "\$ORIGIN;${FFMPEG_LIB_DIR}")
    endif()
endif()

# ---- 共享解码核心：lib<backend>_decoder.so ----
add_library(${BK}_core SHARED "${BK_DIR}/decoder.cpp")
target_include_directories(${BK}_core PUBLIC ${BK_DIR})
target_link_libraries(${BK}_core PUBLIC ${FFMPEG_LIBS} ${LINK_EXTRAS})
set_target_properties(${BK}_core PROPERTIES
    OUTPUT_NAME ${BK}_decoder
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- CLI：<backend>_decoder（链接共享解码核心）----
add_executable(${BK}_decoder "${BK_DIR}/${BK}_decoder.cpp")
target_link_libraries(${BK}_decoder PRIVATE ${BK}_core)
set_target_properties(${BK}_decoder PROPERTIES
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- pybind11 模块：py_<backend>_decoder.so（API 兼容旧 py_videodec）----
option(BUILD_PY_MODULE "Build pybind11 py_<backend>_decoder module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_${BK}_decoder "${BK_DIR}/py_${BK}_decoder_bind.cpp")
    target_link_libraries(py_${BK}_decoder PRIVATE ${BK}_core)
    # 去掉 pybind11 默认的 Python ABI 后缀，固定输出 py_<backend>_decoder.so。
    set_target_properties(py_${BK}_decoder PROPERTIES
        PREFIX ""
        SUFFIX ".so"
        BUILD_RPATH "${MY_RPATH}"
        INSTALL_RPATH "${MY_RPATH}"
    )
endif()