cmake_minimum_required(VERSION 3.10)
project(AscendDecoder)

# 生成 compile_commands.json，供 clangd 等语言服务器使用
set(CMAKE_EXPORT_COMPILE_COMMANDS ON)

set(CMAKE_CXX_STANDARD 14)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 最终构建产物（.so / CLI 可执行文件）统一输出目录。
# 默认输出到各构建树内（不污染源码树）；build.sh 通过 -DASCEND_OUTPUT_DIR 指向
# 项目根的 build/，让 build/cpp 与 build/py 两个构建树的产物都落到同一个 build/ 目录。
set(ASCEND_OUTPUT_DIR "${CMAKE_BINARY_DIR}" CACHE PATH
    "最终构建产物输出目录（.so / 可执行文件）")
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${ASCEND_OUTPUT_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${ASCEND_OUTPUT_DIR})

# 使用 pkg-config 查找 FFmpeg
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED
    libavcodec
    libavformat
    libavutil
    libswscale
)

include_directories(${FFMPEG_INCLUDE_DIRS})

# ---- 共享解码核心：libvideodec-c++.so（供 C++ 链接）----
# 编译 decoder.cpp 为共享库，CLI 与 py_videodec 模块共用，也可被外部 C++ 程序直接链接。
add_library(ascend_core SHARED src/decoder.cpp src/log.cpp)
target_include_directories(ascend_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ascend_core PUBLIC
    ${FFMPEG_LIBRARIES}
    pthread dl
)
set_target_properties(ascend_core PROPERTIES
    OUTPUT_NAME videodec-c++             # -> libvideodec-c++.so
)

# ---- CLI：ascend_decoder（链接共享解码核心）----
add_executable(ascend_decoder src/ascend_decoder.cpp)
target_link_libraries(ascend_decoder PRIVATE ascend_core)
# CLI 与 libvideodec-c++.so 都在 ASCEND_OUTPUT_DIR（build/）同目录，$ORIGIN 定位
set_target_properties(ascend_decoder PROPERTIES
    INSTALL_RPATH "\$ORIGIN"
)

# ---- pybind11 模块：py_videodec.so（Python 用；C++ 用 libvideodec-c++.so）----
option(BUILD_PY_MODULE "Build pybind11 py_videodec module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_videodec src/py_ascend_decoder_bind.cpp)
    target_link_libraries(py_videodec PRIVATE ascend_core)
    # 去掉 pybind11 默认的 Python ABI 后缀（.cpython-38-aarch64-linux-gnu.so），
    # 固定输出为 py_videodec.so（与旧模块同名，便于按固定文件名部署/替换）。
    set_target_properties(py_videodec PROPERTIES
        OUTPUT_NAME py_videodec
        PREFIX ""
        SUFFIX ".so"
        INSTALL_RPATH "\$ORIGIN"
    )
endif()
