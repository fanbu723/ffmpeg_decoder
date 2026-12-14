cmake_minimum_required(VERSION 3.10)
project(SophonDecoder)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 默认 Release（-O3 -DNDEBUG）。之前未设 CMAKE_BUILD_TYPE 时 CMake 不带任何
# 优化选项（-O0），会让自有代码（转换封装/拷贝/状态机）白白慢一截。
if(NOT CMAKE_BUILD_TYPE AND NOT CMAKE_CONFIGURATION_TYPES)
    set(CMAKE_BUILD_TYPE Release CACHE STRING "Build type" FORCE)
endif()

# 最终构建产物（.so / CLI 可执行文件）统一输出目录。
# 默认输出到各构建树内（不污染源码树）；build.sh 通过 -DSOPHON_OUTPUT_DIR 指向
# 项目根的 build/，让 build/cpp 与 build/py 两个构建树的产物都落到同一个 build/ 目录。
set(SOPHON_OUTPUT_DIR "${CMAKE_BINARY_DIR}" CACHE PATH
    "最终构建产物输出目录（.so / 可执行文件）")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${SOPHON_OUTPUT_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${SOPHON_OUTPUT_DIR})

# ---- FFmpeg（Sophon 官方预编译版 sophon-ffmpeg，FFmpeg 4.1.3）----
# FFMPEG_ROOT 解析顺序：
#   1) -DFFMPEG_ROOT=...
#   2) 环境变量 FFMPEG_ROOT
#   3) Sophon SDK 默认路径 /opt/sophon/sophon-ffmpeg-latest
if(NOT FFMPEG_ROOT)
    if(DEFINED ENV{FFMPEG_ROOT})
        set(FFMPEG_ROOT "$ENV{FFMPEG_ROOT}")
    else()
        set(FFMPEG_ROOT "/opt/sophon/sophon-ffmpeg-latest")
    endif()
endif()
message(STATUS "使用 FFmpeg: ${FFMPEG_ROOT}")

set(FFMPEG_INCLUDE_DIR "${FFMPEG_ROOT}/include")

# 库目录布局：Sophon 官方包用 lib/，兼容预编译包的 new-libs/。
set(FFMPEG_LIB_DIR "")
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
    message(FATAL_ERROR "在 ${FFMPEG_ROOT} 下找不到 lib/（libavcodec.so*）")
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

# ---- libsophon（BM VPU 运行时）----
# libavcodec.so 自身 NEEDED 了 libbmvideo/libbmlib 等；这里把 libsophon 库目录
# 加进 rpath，避免目标机 ld.so.conf 未登记时运行期找不到库。
set(LIBSOPHON_ROOT "/opt/sophon/libsophon-current" CACHE PATH
    "libsophon 根目录（含 lib/libbmvideo.so 等）")
set(LIBSOPHON_LIB_DIR "${LIBSOPHON_ROOT}/lib")

# 运行时定位：优先同目录（$ORIGIN，libsophon_decoder.so），再找 FFmpeg / libsophon。
set(MY_RPATH "\$ORIGIN;${FFMPEG_LIB_DIR};${LIBSOPHON_LIB_DIR}")

# ---- 共享解码核心：libsophon_decoder.so ----
# 编译 decoder.cpp 为共享库，CLI 与 py_sophon_decoder 模块共用，也可被外部 C++ 程序直接链接。
add_library(sophon_core SHARED src/core/decoder.cpp)
target_include_directories(sophon_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(sophon_core PUBLIC
    ${FFMPEG_LIBS}
    pthread dl m
)
set_target_properties(sophon_core PROPERTIES
    OUTPUT_NAME sophon_decoder           # -> libsophon_decoder.so
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- bmcv 硬件 CSC（可选）----
# 用 VPP 核完成 NV12→BGR/RGB 的 CSC（顺带做缩放），CPU 只负责 H2D/D2H 拷贝：
# 实测 1080p 全帧率每帧约 7.7ms，而 swscale 单帧 63ms。
# 缺头文件/库时自动关闭，编译为纯 swscale（行为不变）。
option(SOPHON_DEC_WITH_BMCV "启用 bmcv 硬件 CSC（需 libsophon 开发包）" ON)
if(SOPHON_DEC_WITH_BMCV)
    find_library(BMCV_LIB bmcv PATHS "${LIBSOPHON_LIB_DIR}" NO_DEFAULT_PATH)
    find_library(BMLIB_LIB bmlib PATHS "${LIBSOPHON_LIB_DIR}" NO_DEFAULT_PATH)
    if(BMCV_LIB AND BMLIB_LIB AND EXISTS "${LIBSOPHON_ROOT}/include/bmcv_api_ext_c.h")
        target_compile_definitions(sophon_core PRIVATE SOPHON_DEC_HAVE_BMCV=1)
        target_include_directories(sophon_core PRIVATE ${LIBSOPHON_ROOT}/include)
        target_link_libraries(sophon_core PUBLIC ${BMCV_LIB} ${BMLIB_LIB})
        message(STATUS "bmcv 硬件 CSC: 启用")
    else()
        message(STATUS "bmcv 硬件 CSC: 未找到 libsophon 开发包，回退 swscale")
    endif()
endif()

# ---- CLI：sophon_decoder（链接共享解码核心）----
add_executable(sophon_decoder src/cli/sophon_decoder.cpp)
target_link_libraries(sophon_decoder PRIVATE sophon_core)
set_target_properties(sophon_decoder PROPERTIES
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- pybind11 模块：py_sophon_decoder.so（API 兼容旧 py_videodec）----
option(BUILD_PY_MODULE "Build pybind11 py_sophon_decoder module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_sophon_decoder src/python/py_sophon_decoder_bind.cpp)
    target_link_libraries(py_sophon_decoder PRIVATE sophon_core)
    # 去掉 pybind11 默认的 Python ABI 后缀（.cpython-38-aarch64-linux-gnu.so），
    # 固定输出为 py_sophon_decoder.so，便于按固定文件名部署。
    set_target_properties(py_sophon_decoder PROPERTIES
        PREFIX ""
        SUFFIX ".so"
        BUILD_RPATH "${MY_RPATH}"
        INSTALL_RPATH "${MY_RPATH}"
        CXX_STANDARD 14
    )
endif()