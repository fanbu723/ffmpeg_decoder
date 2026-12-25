#!/bin/bash
# =============================================================
# env.sh — 初始化 ascend_decoder 运行环境
#
# 用法（必须在仓库根目录或任意目录 source，直接执行无效）：
#   source scripts/env.sh
#
# 检测并导出：
#   FFMPEG_ASCEND     可选的独立 FFmpeg 前缀（FFMPEG_ASCEND / ASCEND_FFMPEG_PREFIX
#                     → /app/ffmpeg-ascend → temp/ffmpeg/build/ffmpeg-ascend）
#   LD_LIBRARY_PATH   产物目录 build/ + 可选 FFmpeg lib + 昇腾运行库
#   PYTHONPATH        build/ + 仓库根
#
# 说明：ASCEND_TOOLKIT_HOME 默认 /usr/local/Ascend/ascend-toolkit/latest；
# 若存在 set_env.sh 会先 source（补齐驱动/算子路径）。
# =============================================================

if [ -n "${BASH_SOURCE[0]:-}" ] && [ "${BASH_SOURCE[0]}" = "$0" ]; then
    echo "请通过 source scripts/env.sh 使用（需要修改当前 shell 环境）" >&2
    exit 1
fi

_env_repo="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
: "${ASCEND_TOOLKIT_HOME:=/usr/local/Ascend/ascend-toolkit/latest}"
export ASCEND_TOOLKIT_HOME

# toolkit 的 set_env.sh 可能在 ASCEND_TOOLKIT_HOME 或其上一级目录
for _env_setup in "${ASCEND_TOOLKIT_HOME}/set_env.sh" \
                  "${ASCEND_TOOLKIT_HOME}/../set_env.sh"; do
    if [ -f "${_env_setup}" ]; then
        # shellcheck disable=SC1090
        source "${_env_setup}"
        break
    fi
done

_env_prepend() {
    local name="$1" dir="$2" cur
    [ -n "${dir}" ] && [ -d "${dir}" ] || return 0
    eval "cur=\${${name}:-}"
    case ":${cur}:" in
        *":${dir}:"*) return 0 ;;
    esac
    if [ -n "${cur}" ]; then
        eval "export ${name}=\"${dir}:${cur}\""
    else
        eval "export ${name}=\"${dir}\""
    fi
}

_env_ffmpeg=""
for _env_cand in "${FFMPEG_ASCEND:-}" "${ASCEND_FFMPEG_PREFIX:-}" \
                 /app/ffmpeg-ascend \
                 "${_env_repo}/temp/ffmpeg/build/ffmpeg-ascend"; do
    if [ -n "${_env_cand}" ] && [ -d "${_env_cand}/lib" ]; then
        _env_ffmpeg="${_env_cand}"
        break
    fi
done
if [ -n "${_env_ffmpeg}" ]; then
    export FFMPEG_ASCEND="${_env_ffmpeg}"
else
    echo "[env.sh] 未找到独立 FFmpeg 前缀（FFMPEG_ASCEND / ASCEND_FFMPEG_PREFIX /" \
         "/app/ffmpeg-ascend / temp/ffmpeg/build/ffmpeg-ascend），将使用系统 FFmpeg" >&2
fi

# 顺序：产物目录与可选独立 FFmpeg 前缀放在系统库之前，保持与构建时一致
_env_prepend LD_LIBRARY_PATH "${ASCEND_TOOLKIT_HOME}/lib64"
_env_prepend LD_LIBRARY_PATH "${ASCEND_TOOLKIT_HOME}/runtime/lib64"
_env_prepend LD_LIBRARY_PATH "${_env_repo}/build"
if [ -n "${_env_ffmpeg}" ]; then
    _env_prepend LD_LIBRARY_PATH "${_env_ffmpeg}/lib"
fi
_env_prepend PYTHONPATH "${_env_repo}"
_env_prepend PYTHONPATH "${_env_repo}/build"

echo "[env.sh] FFMPEG_ASCEND=${FFMPEG_ASCEND:-<未找到>}"
echo "[env.sh] 已导出 LD_LIBRARY_PATH / PYTHONPATH"

unset _env_repo _env_setup _env_cand _env_ffmpeg
unset -f _env_prepend
