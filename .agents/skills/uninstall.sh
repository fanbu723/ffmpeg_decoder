#!/usr/bin/env bash
# 卸载 skills 模块：只移除指向本仓库的符号链接。
set -euo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
DRY_RUN=0
ASSUME_YES=0
TARGET=""
SCOPE=""
PROJECT_DIR=""

# shellcheck source=lib-registry.sh
. "$MODULE_DIR/lib-registry.sh"

usage() {
  cat <<'EOF'
Usage: uninstall.sh [options] --yes

  --user          卸载用户主目录技能根（默认）
  --project [DIR] 卸载项目级 DIR/.agents/skills（DIR 默认当前目录）
  --target DIR    直接指定卸载根目录（优先级最高）
  --yes           确认卸载（必需，--dry-run 除外）
  --dry-run       只打印计划
  -h, --help      显示帮助

卸载成功后会删除该 target 的安装记录；真实目录、外部链接和仓库源文件不受影响。
EOF
}

log() { printf '[%s] %s\n' "$MODULE_NAME" "$*" >&2; }
warn() { printf '[%s] warn: %s\n' "$MODULE_NAME" "$*" >&2; }
die() { printf '[%s] error: %s\n' "$MODULE_NAME" "$1" >&2; exit "${2:-1}"; }
run() {
  if [ "$DRY_RUN" -eq 1 ]; then
    printf '[%s] dry-run: %s\n' "$MODULE_NAME" "$*" >&2
    return 0
  fi
  "$@"
}

abspath() {
  case "$1" in
    /*) printf '%s' "$1" ;;
    *) printf '%s/%s' "$PWD" "$1" ;;
  esac
}

expand_home() {
  case "$1" in
    "~") printf '%s' "$HOME" ;;
    "~/"*) printf '%s/%s' "$HOME" "${1#\~/}" ;;
    *) printf '%s' "$1" ;;
  esac
}

default_target() {
  if [ "$SCOPE" = "project" ]; then
    local dir="$PROJECT_DIR"
    [ -n "$dir" ] || dir="$PWD"
    dir="$(expand_home "$dir")"
    dir="$(abspath "$dir")"
    dir="${dir%/}"
    printf '%s/.agents/skills' "$dir"
    return 0
  fi

  local agents="${DSH_AGENTS_HOME:-}"
  case "$agents" in
    *[![:space:]]*) ;;
    *) agents="" ;;
  esac
  [ -n "$agents" ] || agents="$HOME/.agents"
  agents="$(expand_home "$agents")"
  agents="${agents%/}"
  printf '%s/skills' "$agents"
}

resolve_link() {
  local link_path="$1" value
  value="$(readlink "$link_path")" || return 1
  case "$value" in
    /*) printf '%s' "$value" ;;
    *) printf '%s/%s' "$(cd "$(dirname "$link_path")" && pwd -P)" "$value" ;;
  esac
}

remove_install_record() {
  if ! registry_has_target "$SKILLS_REGISTRY_FILE" "$TARGET"; then
    return 0
  fi
  if [ "$DRY_RUN" -eq 1 ]; then
    log "将移除安装记录: $TARGET"
    return 0
  fi
  if registry_remove "$SKILLS_REGISTRY_FILE" "$TARGET"; then
    log "已移除安装记录: $TARGET"
  else
    warn "移除安装记录失败: $SKILLS_REGISTRY_FILE"
  fi
}

while [ $# -gt 0 ]; do
  case "$1" in
    --target)
      shift; [ $# -gt 0 ] || { usage; exit 64; }; TARGET="$1" ;;
    --user) SCOPE="user" ;;
    --project)
      SCOPE="project"
      if [ $# -gt 1 ]; then
        case "$2" in
          -*) ;;
          *) PROJECT_DIR="$2"; shift ;;
        esac
      fi
      ;;
    --yes) ASSUME_YES=1 ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) usage; exit 64 ;;
  esac
  shift
done

if [ "$ASSUME_YES" -ne 1 ] && [ "$DRY_RUN" -ne 1 ]; then
  die "拒绝卸载：需要 --yes" 2
fi

if [ -z "$SCOPE" ]; then
  SCOPE="${SKILLS_SCOPE:-user}"
fi
case "$SCOPE" in
  user|project) ;;
  *) die "未知 scope: ${SCOPE}（可选 user / project）" 64 ;;
esac
if [ "$SCOPE" = "project" ]; then
  [ -n "$PROJECT_DIR" ] || PROJECT_DIR="${SKILLS_PROJECT_DIR:-$PWD}"
  PROJECT_DIR="$(expand_home "$PROJECT_DIR")"
  PROJECT_DIR="$(abspath "$PROJECT_DIR")"
  [ -d "$PROJECT_DIR" ] || die "项目目录不存在: $PROJECT_DIR" 64
fi

if [ -z "$TARGET" ]; then
  TARGET="${SKILLS_TARGET:-}"
  case "$TARGET" in
    *[![:space:]]*) ;;
    *) TARGET="" ;;
  esac
  [ -n "$TARGET" ] || TARGET="$(default_target)"
fi
TARGET="$(expand_home "$TARGET")"
TARGET="$(abspath "$TARGET")"

case "$SCOPE" in
  project) log "卸载范围: 项目级（${PROJECT_DIR}）" ;;
  *) log "卸载范围: 用户级" ;;
esac

if [ ! -d "$TARGET" ]; then
  log "目标目录不存在，无需卸载: $TARGET"
  remove_install_record
  exit 0
fi

removed=0
for skill_md in "$MODULE_DIR"/*/SKILL.md; do
  [ -f "$skill_md" ] || continue
  src="${skill_md%/SKILL.md}"
  name="$(basename "$src")"
  case "$name" in temp|dev|test) continue ;; esac
  dst="$TARGET/$name"

  if [ -L "$dst" ]; then
    if resolved="$(resolve_link "$dst")" && [ "$resolved" = "$src" ]; then
      if [ "$DRY_RUN" -eq 1 ]; then
        run rm -f "$dst"
        log "将移除链接: $dst"
      else
        rm -f "$dst"
        log "已移除链接: $dst"
      fi
      removed=$((removed + 1))
    else
      warn "保留非本模块链接: $dst"
    fi
  elif [ -e "$dst" ]; then
    warn "保留真实文件/目录: $dst"
  else
    log "未安装，跳过: $name"
  fi
done

if [ "$DRY_RUN" -eq 0 ] && [ -d "$TARGET" ] && [ -z "$(ls -A "$TARGET" 2>/dev/null)" ]; then
  rmdir "$TARGET" 2>/dev/null || true
  log "已移除空目录: $TARGET"
fi

remove_install_record
log "完成。共处理 $removed 个链接；仓库源文件未改动。"
