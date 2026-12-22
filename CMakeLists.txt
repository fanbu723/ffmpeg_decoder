cmake_minimum_required(VERSION 3.10)
project(NvidiaDecoder)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 最终构建产物（.so / CLI 可执行文件）统一输出目录。
# 默认输出到各构建树内（不污染源码树）；build.sh 通过 -DNVIDIA_OUTPUT_DIR 指向
# 项目根的 build/，让 build/cpp 与 build/py 两个构建树的产物都落到同一个 build/ 目录。
set(NVIDIA_OUTPUT_DIR "${CMAKE_BINARY_DIR}" CACHE PATH
    "最终构建产物输出目录（.so / 可执行文件）")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${NVIDIA_OUTPUT_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${NVIDIA_OUTPUT_DIR})

# ---- FFmpeg（含 nvdec/cuvid 的 NVIDIA 硬解版，FFmpeg 6.0）----
# 使用 pkg-config 查找 FFmpeg（build.sh 会把所选 FFmpeg 前缀的 lib/pkgconfig
# 放到 PKG_CONFIG_PATH 最前）。运行时硬解依赖 NVIDIA 驱动与 libnvcuvid/libcuda。
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED IMPORTED_TARGET
    libavcodec
    libavformat
    libavutil
    libswscale
)

# 运行时定位：优先同目录（$ORIGIN，libvideodec-c++.so），再到所选 FFmpeg 的库目录。
set(MY_RPATH "\$ORIGIN")
if(FFMPEG_LIBRARY_DIRS)
    list(APPEND MY_RPATH ${FFMPEG_LIBRARY_DIRS})
endif()

# ---- 共享解码核心：libvideodec-c++.so（供 C++ 链接）----
# 编译 decoder.cpp 为共享库，CLI 与 py_videodec 模块共用，也可被外部 C++ 程序直接链接。
add_library(nvidia_core SHARED src/decoder.cpp src/log.cpp)
target_include_directories(nvidia_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(nvidia_core PUBLIC
    PkgConfig::FFMPEG
    pthread dl m
)
set_target_properties(nvidia_core PROPERTIES
    OUTPUT_NAME videodec-c++             # -> libvideodec-c++.so
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- CLI：nvidia_decoder（链接共享解码核心）----
add_executable(nvidia_decoder src/nvidia_decoder.cpp)
target_link_libraries(nvidia_decoder PRIVATE nvidia_core)
set_target_properties(nvidia_decoder PROPERTIES
    BUILD_RPATH "${MY_RPATH}"
    INSTALL_RPATH "${MY_RPATH}"
)

# ---- pybind11 模块：py_videodec.so（Python 用；C++ 用 libvideodec-c++.so）----
option(BUILD_PY_MODULE "Build pybind11 py_videodec module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_videodec src/py_nvidia_decoder_bind.cpp)
    target_link_libraries(py_videodec PRIVATE nvidia_core)
    # 去掉 pybind11 默认的 Python ABI 后缀（.cpython-38-x86_64-linux-gnu.so），
    # 固定输出为 py_videodec.so（与旧模块同名，便于按固定文件名部署/替换）。
    set_target_properties(py_videodec PROPERTIES
        OUTPUT_NAME py_videodec
        PREFIX ""
        SUFFIX ".so"
        BUILD_RPATH "${MY_RPATH}"
        INSTALL_RPATH "${MY_RPATH}"
    )
endif()
