#!/usr/bin/env bash
# 安装 skills 模块：把技能目录链接到用户级或项目级 agents skills 根。
set -euo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
DRY_RUN="${DOTFILES_DRY_RUN:-0}"

# shellcheck source=lib-registry.sh
. "$MODULE_DIR/lib-registry.sh"
FORCE=0
TARGET=""
TARGET_EXPLICIT=0
SCOPE=""
PROJECT_DIR=""

usage() {
  cat <<'EOF'
Usage: install.sh [options]

  --user          安装到用户主目录技能根（默认）
  --project [DIR] 安装到项目级 DIR/.agents/skills（DIR 默认当前目录）
  --target DIR    直接指定安装根目录（优先级最高）
  --force         目标已存在时先备份再替换（默认拒绝）
  -n, --dry-run   只打印计划，不做修改
  -h, --help      显示帮助

默认目标：${DSH_AGENTS_HOME:-~/.agents}/skills；项目级为 <DIR>/.agents/skills。
也可用 SKILLS_SCOPE=user|project 与 SKILLS_PROJECT_DIR 选择；SKILLS_TARGET 直接覆盖目标根。
安装成功后记录到 .state/skills-installs.tsv；用 ./skills/sync.sh 一键同步所有已记录目标。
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

backup_path() {
  local src="$1" stamp dst n
  stamp="$(date +%Y%m%dT%H%M%S)"
  dst="$src.bak.$stamp"
  n=1
  while [ -e "$dst" ] || [ -L "$dst" ]; do
    dst="$src.bak.$stamp.$n"
    n=$((n + 1))
  done
  run mv "$src" "$dst"
  if [ "$DRY_RUN" -eq 1 ]; then
    log "将备份 $src -> $dst"
  else
    log "已备份 $src -> $dst"
  fi
}

link_skill() {
  local src="$1" name="$2" dst current
  dst="$TARGET/$name"
  if [ -L "$dst" ]; then
    current="$(readlink "$dst")"
    case "$current" in
      /*) ;;
      *) current="$(cd "$(dirname "$dst")" && pwd -P)/$current" ;;
    esac
    if [ "$current" = "$src" ]; then
      log "已安装: $name"
      return 0
    fi
    if [ "$FORCE" -eq 1 ]; then
      backup_path "$dst"
    else
      die "目标已存在且指向别处: ${dst}（加 --force 备份后替换）" 4
    fi
  elif [ -d "$dst" ]; then
    if [ -z "$(ls -A "$dst" 2>/dev/null)" ]; then
      run rmdir "$dst"
      if [ "$DRY_RUN" -eq 1 ]; then
        log "将移除空目录: $dst"
      else
        log "移除空目录: $dst"
      fi
    elif [ "$FORCE" -eq 1 ]; then
      backup_path "$dst"
    else
      die "目标目录非空: ${dst}（加 --force 备份后替换）" 4
    fi
  elif [ -e "$dst" ]; then
    if [ "$FORCE" -eq 1 ]; then
      backup_path "$dst"
    else
      die "目标文件已存在: ${dst}（加 --force 备份后替换）" 4
    fi
  fi

  run ln -s "$src" "$dst"
  if [ "$DRY_RUN" -eq 1 ]; then
    log "将链接: $dst -> $src"
  else
    log "已链接: $dst -> $src"
  fi
}

while [ $# -gt 0 ]; do
  case "$1" in
    --target)
      shift; [ $# -gt 0 ] || { usage; exit 64; }; TARGET="$1"; TARGET_EXPLICIT=1 ;;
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
    --force) FORCE=1 ;;
    -n|--dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) usage; exit 64 ;;
  esac
  shift
done

command -v ln >/dev/null 2>&1 || die "缺少 ln" 2
command -v readlink >/dev/null 2>&1 || die "缺少 readlink" 2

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
  if [ -n "$TARGET" ]; then
    TARGET_EXPLICIT=1
  else
    TARGET="$(default_target)"
  fi
fi
TARGET="$(expand_home "$TARGET")"
TARGET="$(abspath "$TARGET")"
case "$TARGET" in
  *$'\t'*|*$'\n'*) die "安装根不能包含制表符或换行: $TARGET" 64 ;;
esac

case "$SCOPE" in
  project) log "安装范围: 项目级（${PROJECT_DIR}）" ;;
  *) log "安装范围: 用户级" ;;
esac
log "安装源: $MODULE_DIR"
log "目标根: $TARGET"
log "安装记录: $SKILLS_REGISTRY_FILE"
run mkdir -p "$TARGET"

count=0
for skill_md in "$MODULE_DIR"/*/SKILL.md; do
  [ -f "$skill_md" ] || continue
  src="${skill_md%/SKILL.md}"
  name="$(basename "$src")"
  case "$name" in
    temp|dev|test)
      log "跳过候选阶段目录: $name"
      continue
      ;;
  esac
  link_skill "$src" "$name"
  count=$((count + 1))
done

[ "$count" -gt 0 ] || die "未找到 skills/*/SKILL.md" 3

record_project="-"
[ "$SCOPE" = "project" ] && record_project="$PROJECT_DIR"
if [ "$DRY_RUN" -eq 1 ]; then
  log "将记录安装位置: $TARGET"
else
  if registry_put "$SKILLS_REGISTRY_FILE" "$SCOPE" "$record_project" "$TARGET" "$MODULE_DIR"; then
    log "已记录安装位置: $TARGET"
  else
    warn "安装链接已完成，但写入安装记录失败: $SKILLS_REGISTRY_FILE"
  fi
fi

if [ "$TARGET_EXPLICIT" -eq 1 ]; then
  log "完成。验证：./skills/verify.sh --target \"$TARGET\""
elif [ "$SCOPE" = "project" ]; then
  log "完成。验证：./skills/verify.sh --project \"$PROJECT_DIR\""
else
  log "完成。验证：./skills/verify.sh"
fi
log "同步：./skills/sync.sh（或 ./install.sh sync skills）"
log "重启 Zed / DSH 会话后生效。"
