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
