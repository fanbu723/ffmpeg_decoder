cmake_minimum_required(VERSION 3.10)
project(AscendDecoder)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 可执行文件输出到项目根目录；.so 共享库输出到 src/（跟随 cpp / py 源码）
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR})
set(CMAKE_LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR}/src)

# 使用 pkg-config 查找 FFmpeg
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED
    libavcodec
    libavformat
    libavutil
    libswscale
)

include_directories(${FFMPEG_INCLUDE_DIRS})

# ---- 共享解码核心：libascend_decoder.so ----
# 编译 decoder.cpp 为共享库，CLI 与 py_ascend_decoder 模块共用，也可被外部 C++ 程序直接链接。
add_library(ascend_core SHARED src/decoder.cpp)
target_include_directories(ascend_core PUBLIC ${CMAKE_CURRENT_SOURCE_DIR}/include)
target_link_libraries(ascend_core PUBLIC
    ${FFMPEG_LIBRARIES}
    pthread dl
)
set_target_properties(ascend_core PROPERTIES
    OUTPUT_NAME ascend_decoder           # -> libascend_decoder.so
)

# ---- CLI：ascend_decoder（链接共享解码核心）----
add_executable(ascend_decoder src/ascend_decoder.cpp)
target_link_libraries(ascend_decoder PRIVATE ascend_core)
# $ORIGIN：与 libascend_decoder.so 同目录；$ORIGIN/../src：lib 在 src/ 子目录
set_target_properties(ascend_decoder PROPERTIES
    INSTALL_RPATH "\$ORIGIN;\$ORIGIN/../src"
)

# ---- pybind11 模块：py_ascend_decoder.so（替换旧 py_videodec，修复海康单轨 PLAY 500）----
option(BUILD_PY_MODULE "Build pybind11 py_ascend_decoder module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_ascend_decoder src/py_ascend_decoder_bind.cpp)
    target_link_libraries(py_ascend_decoder PRIVATE ascend_core)
    # .so 输出到 src/（与 libascend_decoder.so 同目录），$ORIGIN 定位
    set_target_properties(py_ascend_decoder PROPERTIES
        INSTALL_RPATH "\$ORIGIN"
    )
endif()
