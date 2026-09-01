cmake_minimum_required(VERSION 3.10)
project(AscendDecoder)

set(CMAKE_CXX_STANDARD 11)
set(CMAKE_CXX_STANDARD_REQUIRED ON)

# 可执行文件直接输出到项目根目录
set(CMAKE_RUNTIME_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR})

# 使用 pkg-config 查找 FFmpeg
find_package(PkgConfig REQUIRED)
pkg_check_modules(FFMPEG REQUIRED
    libavcodec
    libavformat
    libavutil
    libswscale
)

include_directories(${FFMPEG_INCLUDE_DIRS})

add_executable(ascend_decoder src/ascend_decoder.cpp)

target_link_libraries(ascend_decoder
    ${FFMPEG_LIBRARIES}
    pthread dl
)

# ---- pybind11 模块：py_videodec.so（替换旧 py_videodec，修复海康单轨 PLAY 500）----
option(BUILD_PY_MODULE "Build pybind11 py_videodec module" ON)
if(BUILD_PY_MODULE)
    find_package(Python3 COMPONENTS Interpreter Development REQUIRED)
    # pybind11_DIR 由构建脚本提供：python3 -m pybind11 --cmakedir
    find_package(pybind11 CONFIG REQUIRED)
    pybind11_add_module(py_videodec src/py_videodec_bind.cpp)
    target_link_libraries(py_videodec PRIVATE
        ${FFMPEG_LIBRARIES}
        pthread dl
    )
    # 产物输出到项目根目录，便于部署
    set_target_properties(py_videodec PROPERTIES
        LIBRARY_OUTPUT_DIRECTORY ${CMAKE_SOURCE_DIR})
endif()
