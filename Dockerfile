# 构建/运行环境：Ubuntu + 本项目工具链
#
# Python 版本 = 基础镜像自带的 python3，不装 PPA、不用 pip 装解释器：
#   docker compose build                                           # ubuntu:22.04 + Python 3.10
#   BASE_IMAGE=ubuntu:24.04 PY_VERSION=3.12 docker compose build  # ubuntu:24.04 + Python 3.12
# 构建出的 py_jetson_decoder.so 必须与目标机运行它的 Python 小版本一致。
#
# 可选换源（网络慢或代理返回 502 时）：
#   --build-arg APT_MIRROR=http://mirrors.tuna.tsinghua.edu.cn/ubuntu-ports
#   （基础镜像没装 ca-certificates，用 http 源最省事；https 源需先装证书）
#
# 说明：
# - 只装通用依赖；Jetson Multimedia API（/usr/src/jetson_multimedia_api）与 nvbuf
#   运行库由宿主机通过 docker-compose.yaml 挂载 + nvidia runtime 提供。
# - FFmpeg 6.0 + nvmpi 由 ffmpeg/ffmpeg_build.jetson.sh 在容器内编译，镜像不预置。
ARG BASE_IMAGE=ubuntu:22.04
FROM ${BASE_IMAGE}

ARG PY_VERSION=3.10
# 为空则用镜像自带源；设置后替换 sources.list / ubuntu.sources 里的 Ubuntu 地址。
ARG APT_MIRROR=""
ENV DEBIAN_FRONTEND=noninteractive

# build-essential/cmake/git：项目与 nvmpi 编译
# lib*-dev：ffmpeg configure 的外置编解码/滤镜依赖；libegl1 给 nvmpi
# python3-dev/numpy/pybind11：py 模块（全部用 apt，不引入 pip/PPA）
RUN if [ -n "${APT_MIRROR}" ]; then \
        for f in /etc/apt/sources.list /etc/apt/sources.list.d/ubuntu.sources; do \
            [ -f "$f" ] || continue; \
            sed -i -e "s|http://ports.ubuntu.com/ubuntu-ports|${APT_MIRROR}|g" \
                   -e "s|http://archive.ubuntu.com/ubuntu|${APT_MIRROR}|g" \
                   -e "s|http://security.ubuntu.com/ubuntu|${APT_MIRROR}|g" "$f"; \
        done; \
    fi \
 && apt-get update -o Acquire::Retries=5 \
 && apt-get install -y --no-install-recommends -o Acquire::Retries=5 \
        build-essential cmake git pkg-config wget patch tar ca-certificates \
        libx264-dev libx265-dev libvpx-dev libopus-dev libmp3lame-dev \
        libass-dev libfreetype-dev libfontconfig1-dev libgnutls28-dev \
        libssl-dev zlib1g-dev libegl1 \
        python3-dev python3-numpy pybind11-dev python3-pybind11 \
        procps \
 && rm -rf /var/lib/apt/lists/*

# 基础镜像的 python3 必须等于 PY_VERSION，避免拿 22.04 的 3.10 去构建目标机要 3.12 的模块。
RUN python3 -c "import sys; v='%s.%s' % (sys.version_info.major, sys.version_info.minor); \
        assert v == '${PY_VERSION}', 'python3=' + v + ', PY_VERSION=${PY_VERSION}; 3.12 请配 BASE_IMAGE=ubuntu:24.04'"

WORKDIR /work

CMD ["tail", "-f", "/dev/null"]
