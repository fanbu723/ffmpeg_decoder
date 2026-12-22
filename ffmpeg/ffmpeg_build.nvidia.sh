#!/usr/bin/env bash
# =============================================================================
# 在 NVIDIA RTX（x86_64 + NVIDIA 驱动）环境编译带 NVDEC/CUVID 硬解的 FFmpeg 6.0
#
# 依赖：
#   - 编译工具：gcc / make / pkg-config / tar / patch / git / curl 或 wget
#   - nv-codec-headers（脚本自动克隆并安装到 temp/ffmpeg/build/nv-codec）
#   - 运行时：NVIDIA 驱动（libcuda.so.1 / libnvcuvid.so.1）与 RTX GPU；
#     FFmpeg 通过 dlopen 动态加载驱动库，编译本身不要求 CUDA Toolkit。
#
# 用法:
#   bash ffmpeg_build.nvidia.sh                  # 全流程：下载/编 nv-codec-headers/编译/冒烟
#   bash ffmpeg_build.nvidia.sh --skip-test      # 只编译，不跑冒烟
#   bash ffmpeg_build.nvidia.sh --src DIR        # 使用已有 FFmpeg 6.0 源码
#   bash ffmpeg_build.nvidia.sh --sample FILE    # 指定 h264/h265/mjpeg 样本做硬解冒烟
#   JOBS=8 bash ffmpeg_build.nvidia.sh           # 限制编译并发
#   NV_CODEC_HEADERS_TAG=n12.0.16.0 bash ffmpeg_build.nvidia.sh  # 老驱动可换低版本头
#   bash ffmpeg_build.nvidia.sh -h               # 帮助
#
# 产物（仓库内 temp/ffmpeg/build/，已 gitignore）：
#   temp/ffmpeg/build/nv-code/        nv-codec-headers（include/ + lib/pkgconfig/ffnvcodec.pc）
#   temp/ffmpeg/build/ffmpeg-nvidia/  FFmpeg 安装目录（bin/lib/include/lib/pkgconfig）
#   temp/ffmpeg/build/src/            源码、下载缓存
#
# 所有步骤幂等：源码/头文件已存在会复用，重新 configure 会先 distclean。
# =============================================================================
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_DIR=$(dirname -- "$SCRIPT_DIR")
BUILD_DIR="$REPO_DIR/temp/ffmpeg/build"
SRC_DIR="$BUILD_DIR/src"
NVCODEC_PREFIX="$BUILD_DIR/nv-code"
FFMPEG_PREFIX="$BUILD_DIR/ffmpeg-nvidia"
FFMPEG_VER="n6.0"
FFMPEG_TARBALL_URL="${FFMPEG_TARBALL_URL:-https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n6.0.tar.gz}"
FFMPEG_TARBALL_FALLBACK_URL="${FFMPEG_TARBALL_FALLBACK_URL:-https://ffmpeg.org/releases/ffmpeg-6.0.tar.xz}"
FFMPEG_SRC="${NVIDIA_FFMPEG_SRC:-}"
NV_CODEC_REPO="${NV_CODEC_REPO:-https://github.com/FFmpeg/nv-codec-headers.git}"
NV_CODEC_TAG="${NV_CODEC_HEADERS_TAG:-n12.2.72.0}"
SAMPLE=""
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

RUN_TEST=1

usage() {
  awk 'NR>1 && /^#/ {sub(/^# ?/, ""); print; next} NR>1 {exit}' "${BASH_SOURCE[0]}"
}

log()  { printf '\n\033[1;32m==> %s\033[0m\n' "$*"; }
warn() { printf '\n\033[1;33mWARN: %s\033[0m\n' "$*" >&2; }
die()  { printf '\n\033[1;31mERROR: %s\033[0m\n' "$*" >&2; exit 1; }
need() { command -v "$1" >/dev/null 2>&1 || die "缺少命令: $1"; }

while [ $# -gt 0 ]; do
  case "$1" in
    --skip-test) RUN_TEST=0; shift ;;
    -h|--help)   usage; exit 0 ;;
    --src)       FFMPEG_SRC="${2:?--src 缺少目录}"; shift 2 ;;
    --sample)    SAMPLE="${2:?--sample 缺少文件}"; shift 2 ;;
    --jobs)      JOBS="${2:?--jobs 缺少数字}"; shift 2 ;;
    --src=*)     FFMPEG_SRC="${1#*=}"; shift ;;
    --sample=*)  SAMPLE="${1#*=}"; shift ;;
    --jobs=*)    JOBS="${1#*=}"; shift ;;
    *)           die "未知参数: $1（-h 查看用法）" ;;
  esac
done

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "JOBS 必须是正整数: $JOBS"

check_deps() {
  local c
  for c in gcc make tar git; do need "$c"; done
  command -v pkg-config >/dev/null 2>&1 || die "缺少 pkg-config（apt install pkg-config）"
  command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 \
    || die "缺少 curl 或 wget"
}

check_gpu() {
  if command -v nvidia-smi >/dev/null 2>&1 && nvidia-smi -L >/dev/null 2>&1; then
    log "检测到 NVIDIA GPU: $(nvidia-smi -L | head -1)"
    local drv
    drv=$(nvidia-smi --query-gpu=driver_version --format=csv,noheader 2>/dev/null | head -1 || true)
    [ -n "$drv" ] && log "驱动版本: $drv（nv-codec-headers: $NV_CODEC_TAG）"
    return 0
  fi
  warn "未检测到可用 NVIDIA GPU/驱动（nvidia-smi 失败）；可继续编译，但硬解无法冒烟"
  return 1
}

fetch() {
  local url="$1" out="$2"
  if [ -s "$out" ]; then
    case "$out" in
      *.tar.gz|*.tgz|*.tar.xz|*.txz) tar -tf "$out" >/dev/null 2>&1 || rm -f "$out" ;;
    esac
    [ -s "$out" ] && return 0
  fi
  log "下载 $url"
  if command -v curl >/dev/null 2>&1; then
    curl -L --fail --retry 3 --connect-timeout 15 -o "$out" "$url" || return 1
  else
    wget -O "$out" "$url" || return 1
  fi
  [ -s "$out" ] || return 1
  return 0
}

build_nvcode_headers() {
  mkdir -p "$SRC_DIR"
  local repo="$SRC_DIR/nv-codec-headers"
  if [ -d "$repo/.git" ]; then
    log "复用已有 nv-codec-headers 源码: $repo"
  else
    log "clone nv-codec-headers ($NV_CODEC_TAG)"
    git clone --depth 1 --branch "$NV_CODEC_TAG" "$NV_CODEC_REPO" "$repo"
  fi

  log "安装 nv-codec-headers -> $NVCODEC_PREFIX"
  make -C "$repo" PREFIX="$NVCODEC_PREFIX" install
  [ -f "$NVCODEC_PREFIX/lib/pkgconfig/ffnvcodec.pc" ] \
    || die "nv-codec-headers 安装不完整（缺 $NVCODEC_PREFIX/lib/pkgconfig/ffnvcodec.pc）"
}

prepare_ffmpeg_src() {
  mkdir -p "$SRC_DIR"

  if [ -n "$FFMPEG_SRC" ]; then
    [ -d "$FFMPEG_SRC" ] || die "FFmpeg 源码目录不存在: $FFMPEG_SRC"
    FFMPEG_SRC=$(cd -- "$FFMPEG_SRC" && pwd)
    [ -f "$FFMPEG_SRC/configure" ] || die "目录不像 FFmpeg 源码（缺 configure）: $FFMPEG_SRC"
    log "使用已有 FFmpeg 源码: $FFMPEG_SRC"
    return 0
  fi

  local src="$SRC_DIR/FFmpeg-n6.0"
  local tarball="$SRC_DIR/ffmpeg-n6.0.tar.gz"

  if [ ! -f "$src/configure" ] && [ -f "$SRC_DIR/ffmpeg-6.0/configure" ]; then
    src="$SRC_DIR/ffmpeg-6.0"
  fi

  if [ ! -f "$src/configure" ]; then
    if ! fetch "$FFMPEG_TARBALL_URL" "$tarball"; then
      warn "主下载源失败，尝试 ffmpeg.org 官方发布包"
      tarball="$SRC_DIR/ffmpeg-6.0.tar.xz"
      fetch "$FFMPEG_TARBALL_FALLBACK_URL" "$tarball" || die "FFmpeg n6.0 下载失败"
    fi
  fi

  if [ ! -f "$src/configure" ]; then
    log "解压 FFmpeg n6.0"
    rm -rf "$src"
    tar -xf "$tarball" -C "$SRC_DIR"
  fi
  [ -f "$src/configure" ] || die "FFmpeg 源码解压不完整: $src"
  FFMPEG_SRC="$src"
}

build_ffmpeg() {
  local src="$FFMPEG_SRC"

  mkdir -p "$FFMPEG_PREFIX"
  export PKG_CONFIG_PATH="$NVCODEC_PREFIX/lib/pkgconfig:$FFMPEG_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"

  # 确认 ffnvcodec 头文件可被 pkg-config 找到
  pkg-config --exists ffnvcodec || die "pkg-config 找不到 ffnvcodec（检查 $NVCODEC_PREFIX/lib/pkgconfig）"

  log "configure FFmpeg-NVIDIA -> $FFMPEG_PREFIX"
  (
    cd "$src"
    chmod +x ./configure 2>/dev/null || true
    if compgen -G "./ffbuild/*.sh" >/dev/null; then
      chmod +x ./ffbuild/*.sh
    fi
    # 可重复构建：清掉上一轮 configure 状态
    if [ -f ffbuild/config.mak ]; then
      make distclean >/dev/null 2>&1 || true
    fi
    ./configure \
      --prefix="$FFMPEG_PREFIX" \
      --enable-shared --disable-static \
      --disable-doc --disable-ffplay \
      --enable-nvdec --enable-cuvid --disable-nvenc \
      --extra-ldflags="-Wl,-rpath,$FFMPEG_PREFIX/lib"
  )

  log "make -j$JOBS"
  make -C "$src" -j "$JOBS"
  log "make install"
  make -C "$src" install
}

smoke_test() {
  local ff="$FFMPEG_PREFIX/bin/ffmpeg"
  [ -x "$ff" ] || die "找不到 $ff"

  local decs hw
  decs=$("$ff" -hide_banner -decoders 2>/dev/null || true)
  hw=$("$ff" -hide_banner -hwaccels 2>/dev/null || true)

  echo "$decs" | grep -q 'h264_cuvid' || die "h264_cuvid 未编入（检查 --enable-cuvid / nv-codec-headers）"
  echo "$decs" | grep -q 'hevc_cuvid' || die "hevc_cuvid 未编入（检查 --enable-cuvid / nv-codec-headers）"
  echo "$hw" | grep -q 'cuda' || die "cuda hwaccel 未编入（检查 --enable-nvdec/ffnvcodec）"
  log "解码器与 hwaccel 检查通过: h264_cuvid / hevc_cuvid / cuda"

  if ! check_gpu; then
    warn "无可用 NVIDIA GPU，跳过硬解实测"
    return 0
  fi
  if [ -z "$SAMPLE" ]; then
    log "未指定 --sample，跳过硬解实测（构建与能力检查已通过）"
    return 0
  fi
  [ -f "$SAMPLE" ] || die "样本不存在: $SAMPLE"

  local dec="h264_cuvid"
  case "$SAMPLE" in
    *.h265|*.hevc|*.265) dec="hevc_cuvid" ;;
    *.mjpg|*.mjpeg)      dec="mjpeg_cuvid" ;;
    *.vp9)               dec="vp9_cuvid" ;;
    *.av1)               dec="av1_cuvid" ;;
  esac

  log "硬解冒烟: $dec <- $SAMPLE"
  LD_LIBRARY_PATH="$FFMPEG_PREFIX/lib${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$ff" -nostdin -v error -c:v "$dec" -i "$SAMPLE" -f null -
  log "硬解冒烟通过"
}

print_summary() {
  cat <<EOF

  FFmpeg-NVIDIA 编译完成
  ---------------------------------------------
  ffmpeg   : $FFMPEG_PREFIX/bin/ffmpeg
  libs     : $FFMPEG_PREFIX/lib
  pkgconfig: $FFMPEG_PREFIX/lib/pkgconfig
  nv-codec : $NVCODEC_PREFIX (tag $NV_CODEC_TAG)

  使用（当前 shell）:
    export NVIDIA_FFMPEG_PREFIX="$FFMPEG_PREFIX"
    export LD_LIBRARY_PATH="$FFMPEG_PREFIX/lib:\${LD_LIBRARY_PATH:-}"

  验证:
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -decoders | grep -E 'h264_cuvid|hevc_cuvid'
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -hwaccels | grep cuda

  提示:
    本项目的 build.sh 会自动按顺序查找 NVIDIA_FFMPEG_PREFIX →
    /app/ffmpeg-nvidia → temp/ffmpeg/build/ffmpeg-nvidia。
EOF
}

log "使用脚本: ${BASH_SOURCE[0]}"
check_deps
build_nvcode_headers
prepare_ffmpeg_src
build_ffmpeg
if [ "$RUN_TEST" = 1 ]; then
  smoke_test
fi
print_summary
