#!/usr/bin/env bash
# =============================================================================
# 在 Ascend（Atlas 300I Pro / 300V Pro / A500 A2）环境编译 FFmpeg-Ascend
#
# 官方来源（不使用个人 fork）：
#   Ascend/VisionSDK  reference/Ascendffmpeg
#   https://gitcode.com/Ascend/VisionSDK/tree/master/reference/Ascendffmpeg
#   官方补丁固定到 commit 023b5e326213a3b631f21bd95e15a875dcf06641，
#   对应 FFmpeg n4.4.1。
#
# 用法:
#   bash ffmpeg_build.ascend.sh                  # 全流程：下载/补丁/编译/冒烟
#   bash ffmpeg_build.ascend.sh --skip-test      # 只编译，不跑冒烟
#   bash ffmpeg_build.ascend.sh --src DIR        # 使用已有 FFmpeg-n4.4.1 源码
#   bash ffmpeg_build.ascend.sh --patch FILE     # 使用本地官方补丁文件
#   bash ffmpeg_build.ascend.sh --sample FILE    # 指定 h264/h265/mjpeg 样本做硬解冒烟
#   JOBS=8 bash ffmpeg_build.ascend.sh           # 限制编译并发
#   bash ffmpeg_build.ascend.sh -h               # 帮助
#
# 产物（仓库内 temp/ffmpeg/build/，已 gitignore）:
#   temp/ffmpeg/build/ffmpeg-ascend/   FFmpeg 安装目录（bin/lib/include）
#   temp/ffmpeg/build/src/             源码、下载缓存、官方补丁
#
# 说明:
#   - 官方补丁基于 FFmpeg n4.4.1，脚本默认从 FFmpeg 官方 GitHub 下载该 tag。
#   - 官方 README 要求修改 CANN 的 acl_dump.h（C++ enum 兼容）。本脚本不直接
#     改系统头文件，而是生成一个 include overlay，优先于 CANN include 使用。
#   - 所有步骤幂等：源码/补丁已存在会复用，补丁已应用会跳过。
# =============================================================================
set -euo pipefail

SCRIPT_DIR=$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")" && pwd)
REPO_DIR=$(dirname -- "$SCRIPT_DIR")
BUILD_DIR="$REPO_DIR/temp/ffmpeg/build"
SRC_DIR="$BUILD_DIR/src"
FFMPEG_PREFIX="$BUILD_DIR/ffmpeg-ascend"
FFMPEG_VER="n4.4.1"
FFMPEG_TARBALL_URL="${FFMPEG_TARBALL_URL:-https://github.com/FFmpeg/FFmpeg/archive/refs/tags/n4.4.1.tar.gz}"
FFMPEG_TARBALL_FALLBACK_URL="${FFMPEG_TARBALL_FALLBACK_URL:-https://ffmpeg.org/releases/ffmpeg-4.4.1.tar.xz}"
FFMPEG_SRC="${ASCEND_FFMPEG_SRC:-}"
PATCH_FILE="${ASCEND_FFMPEG_PATCH:-}"
SAMPLE=""
JOBS=${JOBS:-$(nproc 2>/dev/null || echo 4)}

# 官方补丁固定到 commit，避免 master 变化导致不可重复构建。
OFFICIAL_PATCH_COMMIT="023b5e326213a3b631f21bd95e15a875dcf06641"
OFFICIAL_PATCH_URL="${ASCEND_FFMPEG_PATCH_URL:-https://raw.gitcode.com/Ascend/VisionSDK/raw/${OFFICIAL_PATCH_COMMIT}/reference/Ascendffmpeg/ascend_ffmpeg.patch}"
OFFICIAL_PATCH_SHA256="688ae3a70a8ed85cb99f4b19218c43bf7e86846a8844a7b28dd5faa4f9e07f01"

RUN_TEST=1
TOOLKIT_HOME=""
ASCEND_INCLUDE_DIR=""
ASCEND_LIB_DIR=""
ASCEND_LD_PATH=""
ACL_OVERLAY=""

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
    --patch)     PATCH_FILE="${2:?--patch 缺少文件}"; shift 2 ;;
    --sample)    SAMPLE="${2:?--sample 缺少文件}"; shift 2 ;;
    --jobs)      JOBS="${2:?--jobs 缺少数字}"; shift 2 ;;
    --src=*)     FFMPEG_SRC="${1#*=}"; shift ;;
    --patch=*)   PATCH_FILE="${1#*=}"; shift ;;
    --sample=*)  SAMPLE="${1#*=}"; shift ;;
    --jobs=*)    JOBS="${1#*=}"; shift ;;
    *)           die "未知参数: $1（-h 查看用法）" ;;
  esac
done

[[ "$JOBS" =~ ^[1-9][0-9]*$ ]] || die "JOBS 必须是正整数: $JOBS"

check_deps() {
  local c
  for c in gcc make tar patch; do need "$c"; done
  command -v curl >/dev/null 2>&1 || command -v wget >/dev/null 2>&1 \
    || die "缺少 curl 或 wget"
  command -v sha256sum >/dev/null 2>&1 || warn "缺少 sha256sum，跳过补丁校验"
}

fetch() {
  local url="$1" out="$2"
  if [ -s "$out" ]; then
    # 上次下载可能被中断：压缩包必须能完整列出内容才复用。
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

resolve_ascend() {
  local c d inc lib
  local -a cands=()
  [ -n "${ASCEND_TOOLKIT_HOME:-}" ] && cands+=("$ASCEND_TOOLKIT_HOME")
  if [ -n "${ASCEND_HOME:-}" ]; then
    cands+=("$ASCEND_HOME/ascend-toolkit/latest" "$ASCEND_HOME")
  fi
  cands+=("${HOME:-/root}/Ascend/ascend-toolkit/latest"
          /usr/local/Ascend/ascend-toolkit/latest
          /app/ascend-toolkit/latest)

  for c in "${cands[@]}"; do
    [ -d "$c" ] || continue
    inc=""
    for d in "$c/include" "$c/acllib/include" "$c/$(uname -m)-linux/include"; do
      if [ -f "$d/acl/acl.h" ]; then inc="$d"; break; fi
    done
    [ -n "$inc" ] || continue
    lib=""
    for d in "$c/lib64" "$c/$(uname -m)-linux/lib64" "$c/acllib/lib64"; do
      if [ -f "$d/libascendcl.so" ] && [ -f "$d/libacl_dvpp_mpi.so" ]; then lib="$d"; break; fi
    done
    [ -n "$lib" ] || continue
    TOOLKIT_HOME="$c"
    ASCEND_INCLUDE_DIR="$inc"
    ASCEND_LIB_DIR="$lib"
    ASCEND_LD_PATH="$lib"
    for d in "$c/runtime/lib64" "$c/lib64"; do
      [ -d "$d" ] || continue
      case ":$ASCEND_LD_PATH:" in
        *":$d:"*) ;;
        *) ASCEND_LD_PATH="$ASCEND_LD_PATH:$d" ;;
      esac
    done
    return 0
  done
  return 1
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

  local src="$SRC_DIR/FFmpeg-n4.4.1"
  local tarball="$SRC_DIR/ffmpeg-n4.4.1.tar.gz"

  # 上次可能走的是 ffmpeg.org 回退包
  if [ ! -f "$src/configure" ] && [ -f "$SRC_DIR/ffmpeg-4.4.1/configure" ]; then
    src="$SRC_DIR/ffmpeg-4.4.1"
    tarball="$SRC_DIR/ffmpeg-4.4.1.tar.xz"
  fi

  if [ ! -f "$src/configure" ]; then
    if ! fetch "$FFMPEG_TARBALL_URL" "$tarball"; then
      warn "主下载源失败，尝试 ffmpeg.org 官方发布包"
      tarball="$SRC_DIR/ffmpeg-4.4.1.tar.xz"
      fetch "$FFMPEG_TARBALL_FALLBACK_URL" "$tarball" || die "FFmpeg n4.4.1 下载失败"
      src="$SRC_DIR/ffmpeg-4.4.1"
    fi
  fi

  if [ ! -f "$src/configure" ]; then
    log "解压 FFmpeg n4.4.1"
    rm -rf "$src"
    tar -xf "$tarball" -C "$SRC_DIR"
  fi
  [ -f "$src/configure" ] || die "FFmpeg 源码解压不完整: $src"
  FFMPEG_SRC="$src"
}

prepare_patch() {
  if [ -n "$PATCH_FILE" ]; then
    [ -f "$PATCH_FILE" ] || die "补丁文件不存在: $PATCH_FILE"
    PATCH_FILE=$(cd -- "$(dirname -- "$PATCH_FILE")" && pwd)/$(basename -- "$PATCH_FILE")
    log "使用本地官方补丁: $PATCH_FILE"
    return 0
  fi

  local patch="$SRC_DIR/ascend_ffmpeg.patch"
  fetch "$OFFICIAL_PATCH_URL" "$patch" || die "官方补丁下载失败: $OFFICIAL_PATCH_URL"
  if command -v sha256sum >/dev/null 2>&1; then
    local got
    got=$(sha256sum "$patch" | awk '{print $1}')
    [ "$got" = "$OFFICIAL_PATCH_SHA256" ] || die \
      "官方补丁校验失败: $got（期望 $OFFICIAL_PATCH_SHA256）
  如官方补丁已更新，请用 --patch 指定，或更新脚本中的 OFFICIAL_PATCH_COMMIT/SHA256"
  fi
  PATCH_FILE="$patch"
}

apply_patch() {
  local src="$FFMPEG_SRC" patch="$PATCH_FILE"
  # 能反向 dry-run 成功 = 已经打过这个补丁
  if patch -p1 -R --dry-run -f -s -d "$src" < "$patch" >/dev/null 2>&1; then
    log "官方补丁已应用，跳过"
    return 0
  fi
  log "应用官方补丁 Ascendffmpeg/ascend_ffmpeg.patch"
  patch -p1 -f -d "$src" < "$patch"
}

prepare_acl_overlay() {
  local dump="$ASCEND_INCLUDE_DIR/acl/acl_dump.h"
  [ -f "$dump" ] || return 0
  if ! grep -q 'acldumpGetPath(acldumpType' "$dump" 2>/dev/null; then
    return 0
  fi

  log "生成 acl_dump.h include overlay（官方要求的 enum 修正）"
  ACL_OVERLAY="$BUILD_DIR/ascend-include"
  rm -rf "$ACL_OVERLAY"
  mkdir -p "$ACL_OVERLAY/acl"

  local f
  for f in "$ASCEND_INCLUDE_DIR/acl"/*; do
    [ -e "$f" ] || continue
    ln -s "$f" "$ACL_OVERLAY/acl/$(basename -- "$f")"
  done
  rm -f "$ACL_OVERLAY/acl/acl_dump.h"
  sed 's/acldumpGetPath(acldumpType/acldumpGetPath(enum acldumpType/' \
      "$dump" > "$ACL_OVERLAY/acl/acl_dump.h"
  [ -s "$ACL_OVERLAY/acl/acl_dump.h" ] || die "生成 acl_dump.h overlay 失败"
}

build_ffmpeg() {
  local src="$FFMPEG_SRC"
  local cflags="-I$ASCEND_INCLUDE_DIR"
  [ -n "$ACL_OVERLAY" ] && cflags="-I$ACL_OVERLAY $cflags"

  mkdir -p "$FFMPEG_PREFIX"
  export PKG_CONFIG_PATH="$FFMPEG_PREFIX/lib/pkgconfig${PKG_CONFIG_PATH:+:$PKG_CONFIG_PATH}"
  export LD_LIBRARY_PATH="$ASCEND_LD_PATH${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}"

  local ldflags="-L$ASCEND_LIB_DIR -Wl,-rpath,$ASCEND_LIB_DIR -Wl,-rpath,$FFMPEG_PREFIX/lib"
  local d
  for d in "$TOOLKIT_HOME/runtime/lib64" "$TOOLKIT_HOME/lib64"; do
    [ -d "$d" ] && ldflags="$ldflags -Wl,-rpath,$d"
  done

  log "configure FFmpeg-Ascend -> $FFMPEG_PREFIX"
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
      --enable-ascend \
      --extra-cflags="$cflags" \
      --extra-ldflags="$ldflags" \
      --extra-libs="-lacl_dvpp_mpi -lascendcl"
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

  echo "$decs" | grep -q 'h264_ascend' || die "h264_ascend 未编入（检查 --enable-ascend/补丁）"
  echo "$decs" | grep -q 'h265_ascend' || die "h265_ascend 未编入（检查 --enable-ascend/补丁）"
  echo "$hw" | grep -q 'ascend' || die "ascend hwaccel 未编入（检查 --enable-ascend/补丁）"
  log "解码器与 hwaccel 检查通过: h264_ascend / h265_ascend / ascend"

  if [ -z "$SAMPLE" ]; then
    log "未指定 --sample，跳过硬解实测（构建与能力检查已通过）"
    return 0
  fi
  [ -f "$SAMPLE" ] || die "样本不存在: $SAMPLE"

  local dec="h264_ascend"
  case "$SAMPLE" in
    *.h265|*.hevc|*.265) dec="h265_ascend" ;;
    *.mjpg|*.mjpeg)      dec="mjpeg_ascend" ;;
  esac

  log "硬解冒烟: $dec <- $SAMPLE"
  LD_LIBRARY_PATH="$FFMPEG_PREFIX/lib:$ASCEND_LD_PATH${LD_LIBRARY_PATH:+:$LD_LIBRARY_PATH}" \
    "$ff" -nostdin -v error -hwaccel ascend -c:v "$dec" -i "$SAMPLE" -f null -
  log "硬解冒烟通过"
}

print_summary() {
  cat <<EOF

  FFmpeg-Ascend 编译完成
  ---------------------------------------------
  ffmpeg   : $FFMPEG_PREFIX/bin/ffmpeg
  libs     : $FFMPEG_PREFIX/lib
  pkgconfig: $FFMPEG_PREFIX/lib/pkgconfig
  Ascend   : $TOOLKIT_HOME
             include=$ASCEND_INCLUDE_DIR
             lib=$ASCEND_LIB_DIR

  使用（当前 shell）:
    export PKG_CONFIG_PATH="$FFMPEG_PREFIX/lib/pkgconfig:\${PKG_CONFIG_PATH:-}"
    export LD_LIBRARY_PATH="$FFMPEG_PREFIX/lib:$ASCEND_LD_PATH:\${LD_LIBRARY_PATH:-}"

  验证:
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -decoders | grep -E 'h264_ascend|h265_ascend|mjpeg_ascend'
    "$FFMPEG_PREFIX/bin/ffmpeg" -hide_banner -hwaccels | grep ascend

  提示:
    本项目的 build.sh py 目前默认找 /app/ffmpeg-ascend/lib/pkgconfig。
    如要让项目使用本次产物，请把 PKG_CONFIG_PATH 指到上面的 pkgconfig 目录，
    或按需修改 build.sh 中的默认路径。
EOF
}

log "使用脚本: ${BASH_SOURCE[0]}"
check_deps
resolve_ascend || die "找不到 Ascend toolkit（需要 include/acl/acl.h 与 lib64/libascendcl.so、libacl_dvpp_mpi.so）
  可设置 ASCEND_TOOLKIT_HOME 或 ASCEND_HOME 后重跑。"
log "Ascend toolkit: $TOOLKIT_HOME"

prepare_ffmpeg_src
prepare_patch
apply_patch
prepare_acl_overlay
build_ffmpeg
if [ "$RUN_TEST" = 1 ]; then
  smoke_test
fi
print_summary
