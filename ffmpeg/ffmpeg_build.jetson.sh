#!/usr/bin/env bash
# =============================================================================
# 在 Jetson（JP5/JP6）容器内编译带 nvmpi 硬解的 FFmpeg 6.0
#
# 用法:
#   bash ffmpeg_build.sh              # 全流程: 编 nvmpi → 编 ffmpeg → 冒烟测试
#   bash ffmpeg_build.sh --skip-test  # 只编译，不跑冒烟
#   JOBS=6 bash ffmpeg_build.sh       # 限制编译并发（默认 nproc）
#   bash ffmpeg_build.sh -h           # 帮助
#
# 产物（仓库内 temp/ffmpeg/build/，已 gitignore）:
#   temp/ffmpeg/build/nvmpi/          nvmpi 库（lib/libnvmpi.so + lib/pkgconfig/nvmpi.pc）
#   temp/ffmpeg/build/ffmpeg-nvmpi/   ffmpeg（bin/ffmpeg、lib/、include/）
#   temp/ffmpeg/build/src/            第三方源码（可整个删掉，重跑会重新拉）
#
# 全部步骤幂等：中途失败直接重跑，已 clone / 已解压 / 已打补丁的会跳过。
# =============================================================================
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_DIR=$(dirname -- "$SCRIPT_DIR")
BUILD_DIR="$REPO_DIR/temp/ffmpeg/build"
SRC_DIR="$BUILD_DIR/src"
NVMPI_PREFIX="$BUILD_DIR/nvmpi"
FFMPEG_PREFIX="$BUILD_DIR/ffmpeg-nvmpi"
FFMPEG_VER=6.0
JOBS=${JOBS:-$(nproc)}
NVMPI_REPO="https://github.com/AndBobsYourUncle/jetson-ffmpeg.git"

RUN_TEST=1
for arg in "$@"; do
  case "$arg" in
    --skip-test) RUN_TEST=0 ;;
    -h|--help) awk 'NR>1 && /^#/ {sub(/^# ?/, ""); print; next} NR>1 {exit}' "${BASH_SOURCE[0]}"; exit 0 ;;
    *) echo "未知参数: $arg（-h 查看用法）" >&2; exit 2 ;;
  esac
done

log()  { printf '\n\033[1;32m==> %s\033[0m\n' "$*"; }
die()  { printf '\n\033[1;31mERROR: %s\033[0m\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "缺少命令: $1"; }

# --- 0) 环境自检 -------------------------------------------------------------
# 两个容器里最容易缺的东西，失败时的报错都极具误导性，所以提前拦住：
#  a) jetson_multimedia_api：nvmpi 的 CMakeLists 把
#     samples/common/classes/{NvBuffer,NvVideoDecoder,...}.cpp 直接编进自己的库，
#     缺了会在 cmake 阶段报 "Cannot find source file: .../NvBuffer.cpp"
#  b) libEGL.so.1：libnvbufsurface 的链接依赖，缺了 configure 只会抛
#     "nvmpi not found using pkg-config"，真正原因在 ffbuild/config.log 结尾
JETSON_MMAPI_DIR=/usr/src/jetson_multimedia_api
MMAPI_PKG=nvidia-l4t-jetson-multimedia-api

# ffmpeg 的 --enable-xxx 对应的 pkg-config 名 -> 缺失时要装的包
# 模块名取自 ffmpeg configure 的 require_pkg_config，注意 libass 是 libass（不是 ass）
# （lame 没有 .pc 文件，单独按头文件判断）
declare -A FF_DEPS=(
  [x264]=libx264-dev
  [x265]=libx265-dev
  [vpx]=libvpx-dev
  [opus]=libopus-dev
  [libass]=libass-dev
  [freetype2]=libfreetype-dev
  [fontconfig]=libfontconfig1-dev
  [gnutls]=libgnutls28-dev
)

check_deps() {
  local c p
  local -a missing=()
  for c in git cmake gcc make pkg-config wget patch tar; do need "$c"; done

  # nvmpi 是 C++ 工程，只有 gcc 会在 cmake 阶段报 No CMAKE_CXX_COMPILER could be found
  if ! command -v c++ >/dev/null 2>&1 && ! command -v g++ >/dev/null 2>&1; then
    log "安装 g++（nvmpi 是 C++ 工程）"
    apt-get update || true
    apt-get install -y --no-install-recommends g++ || true
  fi
  command -v c++ >/dev/null 2>&1 || command -v g++ >/dev/null 2>&1 \
    || die "缺少 C++ 编译器，请安装 g++ / build-essential 后重跑"

  if [ ! -f "$JETSON_MMAPI_DIR/samples/common/classes/NvBuffer.cpp" ]; then
    log "安装 $MMAPI_PKG（nvmpi 要编译 Jetson Multimedia API 的 samples 源码）"
    apt-get update || true
    apt-get install -y --no-install-recommends "$MMAPI_PKG" || true
  fi
  [ -f "$JETSON_MMAPI_DIR/samples/common/classes/NvBuffer.cpp" ] || die \
    "缺少 $JETSON_MMAPI_DIR/samples/common/classes/NvBuffer.cpp
   → 容器内: apt-get install -y $MMAPI_PKG
   → 或在 docker-compose-jetson.yml 加只读挂载（宿主已有该包，版本与驱动一致）:
       - /usr/src/jetson_multimedia_api:/usr/src/jetson_multimedia_api:ro"

  if [ ! -e /usr/lib/aarch64-linux-gnu/libEGL.so.1 ]; then
    log "安装 libegl1（libnvbufsurface 需要 libEGL.so.1）"
    apt-get update || true
    apt-get install -y --no-install-recommends libegl1
    ldconfig || true
  fi
  [ -e /usr/lib/aarch64-linux-gnu/libEGL.so.1 ] || die \
    "缺少 libEGL.so.1，请手动安装 libegl1 后重跑"

  # ffmpeg 的外置编解码/滤镜依赖：镜像通常只装了运行库，缺 -dev 会在 configure
  # 阶段报 "ERROR: x264 not found using pkg-config"
  for p in "${!FF_DEPS[@]}"; do
    pkg-config --exists "$p" || missing+=("${FF_DEPS[$p]}")
  done
  [ -f /usr/include/lame/lame.h ] || missing+=(libmp3lame-dev)

  if [ ${#missing[@]} -gt 0 ]; then
    log "安装 ffmpeg 依赖: ${missing[*]}"
    apt-get update || true
    apt-get install -y --no-install-recommends "${missing[@]}" || true
    for p in "${!FF_DEPS[@]}"; do
      pkg-config --exists "$p" || die "依赖仍缺失: ${FF_DEPS[$p]}（pkg-config: $p）"
    done
    [ -f /usr/include/lame/lame.h ] || die "依赖仍缺失: libmp3lame-dev"
  fi
}

# --- 1) 编 nvmpi -------------------------------------------------------------
build_nvmpi() {
  local repo="$SRC_DIR/jetson-ffmpeg"
  mkdir -p "$SRC_DIR"
  if [ -d "$repo/.git" ]; then
    log "复用已有 jetson-ffmpeg 源码: $repo"
  else
    log "clone jetson-ffmpeg"
    git clone --depth 1 "$NVMPI_REPO" "$repo"
  fi

  log "编译 nvmpi -> $NVMPI_PREFIX"
  cmake -S "$repo" -B "$repo/build" -DCMAKE_BUILD_TYPE=Release \
        -DCMAKE_INSTALL_PREFIX="$NVMPI_PREFIX"
  cmake --build "$repo/build" -j "$JOBS"
  cmake --install "$repo/build"

  [ -f "$NVMPI_PREFIX/lib/pkgconfig/nvmpi.pc" ] || die "nvmpi 安装不完整（缺 nvmpi.pc）"
}

# --- 2) 下载 + 打补丁 --------------------------------------------------------
prepare_ffmpeg_src() {
  local tarball="$SRC_DIR/ffmpeg-$FFMPEG_VER.tar.xz"
  local src="$SRC_DIR/ffmpeg-$FFMPEG_VER"
  local patch_file="$SRC_DIR/jetson-ffmpeg/ffmpeg_patches/ffmpeg${FFMPEG_VER}_nvmpi.patch"

  [ -f "$tarball" ] || { log "下载 ffmpeg-$FFMPEG_VER"; wget -O "$tarball" "https://ffmpeg.org/releases/ffmpeg-$FFMPEG_VER.tar.xz"; }
  [ -d "$src" ] || { log "解压 ffmpeg-$FFMPEG_VER"; tar -xf "$tarball" -C "$SRC_DIR"; }
  [ -f "$patch_file" ] || die "找不到补丁: $patch_file"

  # 幂等判断：能反向 dry-run 成功 = 补丁已经打过了
  if patch -p1 -R --dry-run -f -s -d "$src" < "$patch_file" >/dev/null 2>&1; then
    log "补丁已应用，跳过"
  else
    log "应用补丁 ffmpeg${FFMPEG_VER}_nvmpi.patch"
    patch -p1 -d "$src" < "$patch_file"
  fi
}

# --- 3) configure + make -----------------------------------------------------
build_ffmpeg() {
  local src="$SRC_DIR/ffmpeg-$FFMPEG_VER"
  mkdir -p "$FFMPEG_PREFIX"
  export PKG_CONFIG_PATH="$NVMPI_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

  log "configure ffmpeg -> $FFMPEG_PREFIX"
  (
    cd "$src"
    # 保证可重复编译：清掉上一轮的产物状态
    [ -f config.mak ] && make distclean </dev/null >/dev/null 2>&1 || true
    ./configure --prefix="$FFMPEG_PREFIX" \
      --enable-shared --disable-static --enable-gpl --disable-doc \
      --enable-libx264 --enable-libx265 --enable-libvpx --enable-libopus \
      --enable-libmp3lame --enable-libass --enable-libfreetype --enable-libfontconfig \
      --enable-gnutls --enable-nvmpi \
      --disable-cuvid --disable-nvenc --disable-nvdec \
      --extra-ldflags="-Wl,-rpath,$FFMPEG_PREFIX/lib -Wl,-rpath,$NVMPI_PREFIX/lib"
  )

  log "make -j$JOBS"
  make -C "$src" -j "$JOBS"
  make -C "$src" install
}

# --- 4) 冒烟测试 -------------------------------------------------------------
# 判读三行：
#   解码器是 h264_nvmpi → 硬解生效（落到 native 说明回落软解了）
#   fps                 → 吞吐
#   (user+sys)/real     → ≈90% 说明单核在忙、CPU 已释放；软解会是 400%+
smoke_test() {
  local ff="$FFMPEG_PREFIX/bin/ffmpeg"
  local clip="$BUILD_DIR/test-1080p.mp4"
  local out fps real
  [ -x "$ff" ] || die "找不到 $ff"

  log "生成 1080p/30fps/10s 测试片"
  "$ff" -y -v error -f lavfi -i testsrc2=size=1920x1080:rate=30 -t 10 \
        -c:v libx264 -preset veryfast "$clip"

  log "h264_nvmpi 解码冒烟"
  out=$( { time "$ff" -nostdin -v verbose -c:v h264_nvmpi -i "$clip" -f null - ; } 2>&1 )

  grep -E 'Stream #0:0 ->|^frame=' <<<"$out" || true
  if ! grep -q 'h264_nvmpi' <<<"$out"; then
    tail -20 <<<"$out" >&2
    die "硬解未生效（未见 h264_nvmpi），检查 nvmpi 库与 rpath"
  fi
  fps=$(sed -n 's/.*fps=[[:space:]]*\([0-9.]*\).*/\1/p' <<<"$out" | tail -1)
  real=$(sed -n 's/^real[[:space:]]*//p' <<<"$out" | tail -1)
  echo "    fps=${fps:-?}  real=${real:-?}"
}

# --- main --------------------------------------------------------------------
log "使用脚本: ${BASH_SOURCE[0]}"   # 便于发现跑到旧副本上的情况
check_deps
build_nvmpi
prepare_ffmpeg_src
build_ffmpeg
if [ "$RUN_TEST" = 1 ]; then smoke_test; fi

log "完成"
cat <<EOF
  ffmpeg : $FFMPEG_PREFIX/bin/ffmpeg
  libs   : $FFMPEG_PREFIX/lib   (已写入 rpath，无需 LD_LIBRARY_PATH)
  nvmpi  : $NVMPI_PREFIX/lib    (已写入 rpath)

  验证: $FFMPEG_PREFIX/bin/ffmpeg -hide_banner -decoders | grep nvmpi
  部署: docker-compose-jetson.yml 的 JETSON_FFMPEG_DIR 指向 $FFMPEG_PREFIX
EOF