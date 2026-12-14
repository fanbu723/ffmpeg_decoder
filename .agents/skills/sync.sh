#!/usr/bin/env bash
# 同步已记录的 skills 安装点：补齐新 skill、清理失效链接、重新验证。
set -euo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")" && pwd -P)"
REPO_ROOT="${DOTFILES_ROOT:-$(cd "$MODULE_DIR/.." && pwd -P)}"
DRY_RUN="${DOTFILES_DRY_RUN:-0}"
FORCE=0
PULL=0
LIST=0
TAB="$(printf '\t')"
TARGET=""
SCOPE=""
PROJECT=""

# shellcheck source=lib-registry.sh
. "$MODULE_DIR/lib-registry.sh"

log() { printf '[%s] %s\n' "$MODULE_NAME" "$*" >&2; }
warn() { printf '[%s] warn: %s\n' "$MODULE_NAME" "$*" >&2; }
die() { printf '[%s] error: %s\n' "$MODULE_NAME" "$1" >&2; exit "${2:-1}"; }

usage() {
  cat <<'EOF'
Usage: sync.sh [options]

读取 .state/skills-installs.tsv 中记录的安装位置，逐个同步：
  - 补齐新增 skill 的符号链接；
  - 删除指向本仓库但已不存在的 skill 的失效链接；
  - 保留指向其他来源的链接和真实目录；
  - 同步后运行 verify.sh。

Options:
  --list         列出已记录的安装位置，不做修改
  --pull         先在本仓库执行 git pull --ff-only，再同步
  --force        目标链接指向别处或目录非空时，备份后替换
  -n, --dry-run  只打印计划，不写链接/记录
  -h, --help     显示帮助

记录文件默认 <仓库>/.state/skills-installs.tsv，可用 SKILLS_STATE_FILE 覆盖。
直接装到新位置用 ./skills/install.sh；安装成功后会自动写入记录。
EOF
}

run() {
  if [ "$DRY_RUN" -eq 1 ]; then
    printf '[%s] dry-run: %s\n' "$MODULE_NAME" "$*" >&2
    return 0
  fi
  "$@"
}

resolve_link() {
  local link_path="$1" value
  value="$(readlink "$link_path")" || return 1
  case "$value" in
    /*) printf '%s' "$value" ;;
    *) printf '%s/%s' "$(cd "$(dirname "$link_path")" && pwd -P)" "$value" ;;
  esac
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
    current="$(resolve_link "$dst" || true)"
    if [ "$current" = "$src" ]; then
      log "已同步: $name"
      return 0
    fi
    if [ "$FORCE" -eq 1 ]; then
      backup_path "$dst"
    else
      warn "目标链接指向别处，保留: $dst -> ${current:-?}（加 --force 备份后替换）"
      return 1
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
      warn "目标目录非空，保留: ${dst}（加 --force 备份后替换）"
      return 1
    fi
  elif [ -e "$dst" ]; then
    if [ "$FORCE" -eq 1 ]; then
      backup_path "$dst"
    else
      warn "目标文件已存在，保留: ${dst}（加 --force 备份后替换）"
      return 1
    fi
  fi

  run ln -s "$src" "$dst"
  if [ "$DRY_RUN" -eq 1 ]; then
    log "将链接: $dst -> $src"
  else
    log "已链接: $dst -> $src"
  fi
  return 0
}

# 只删除“指向本模块、但对应 skill 已不存在”的链接；外部链接一律保留。
remove_stale_links() {
  local entry name resolved removed=0
  [ -d "$TARGET" ] || return 0
  for entry in "$TARGET"/*; do
    [ -L "$entry" ] || continue
    name="$(basename "$entry")"
    case "$name" in
      temp|dev|test|.archive) continue ;;
    esac
    [ -f "$MODULE_DIR/$name/SKILL.md" ] && continue
    resolved="$(resolve_link "$entry" || true)"
    case "$resolved" in
      "$MODULE_DIR"/*)
        if [ "$DRY_RUN" -eq 1 ]; then
          log "将移除失效链接: $entry -> $resolved"
        else
          rm -f "$entry"
          log "已移除失效链接: $entry -> $resolved"
        fi
        removed=$((removed + 1))
        ;;
      *)
        [ -n "$resolved" ] && warn "保留外部链接: $entry -> $resolved"
        ;;
    esac
  done
  [ "$removed" -gt 0 ] && log "失效链接处理数: $removed"
  return 0
}

sync_target() {
  TARGET="$1"
  SCOPE="$2"
  PROJECT="$3"
  local skill_md src name found=0 conflicts=0

  case "$TARGET" in
    *"$TAB"*|*$'\n'*) warn "安装记录包含非法字符，跳过: $TARGET"; return 1 ;;
  esac
  case "$SCOPE" in
    user|project) ;;
    *) warn "安装记录 scope 无效，跳过: ${SCOPE}（target=${TARGET}）"; return 1 ;;
  esac

  if [ "$SCOPE" = "project" ] && [ "$PROJECT" != "-" ] && [ ! -d "$PROJECT" ]; then
    warn "项目目录不存在，跳过: ${PROJECT}（记录未删除）"
    return 1
  fi

  if [ "$SCOPE" = "project" ]; then
    log "同步目标: ${TARGET}（scope=project project=${PROJECT}）"
  else
    log "同步目标: ${TARGET}（scope=user）"
  fi
  if [ "$DRY_RUN" -eq 1 ]; then
    log "dry-run: mkdir -p $TARGET"
  else
    mkdir -p "$TARGET" || { warn "无法创建目标目录: $TARGET"; return 1; }
  fi

  for skill_md in "$MODULE_DIR"/*/SKILL.md; do
    [ -f "$skill_md" ] || continue
    src="${skill_md%/SKILL.md}"
    name="$(basename "$src")"
    case "$name" in
      temp|dev|test) continue ;;
    esac
    found=$((found + 1))
    if ! link_skill "$src" "$name"; then
      conflicts=$((conflicts + 1))
    fi
  done

  if [ "$found" -eq 0 ]; then
    warn "未找到 skills/*/SKILL.md: $MODULE_DIR"
    return 1
  fi

  remove_stale_links

  if [ "$conflicts" -gt 0 ]; then
    warn "目标有 $conflicts 个冲突未处理: $TARGET"
    return 1
  fi

  if [ "$DRY_RUN" -eq 1 ]; then
    log "dry-run 跳过验证与记录更新"
    return 0
  fi

  if "$MODULE_DIR/verify.sh" --target "$TARGET"; then
    if registry_put "$SKILLS_REGISTRY_FILE" "$SCOPE" "$PROJECT" "$TARGET" "$MODULE_DIR"; then
      log "已更新安装记录: $TARGET"
    else
      warn "同步完成，但更新安装记录失败: $SKILLS_REGISTRY_FILE"
      return 1
    fi
  else
    warn "同步后验证失败: $TARGET"
    return 1
  fi
  return 0
}

while [ $# -gt 0 ]; do
  case "$1" in
    --list) LIST=1 ;;
    --pull) PULL=1 ;;
    --force) FORCE=1 ;;
    -n|--dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    *) usage; exit 64 ;;
  esac
  shift
done

if [ "$LIST" -eq 1 ]; then
  printf 'Registry: %s\n\n' "$SKILLS_REGISTRY_FILE"
  rows="$(registry_rows "$SKILLS_REGISTRY_FILE")"
  if [ -z "$rows" ]; then
    log "没有安装记录"
    exit 0
  fi
  printf '%-6s %-8s %-20s %s\n' "SCOPE" "PROJECT" "INSTALLED_AT" "TARGET"
  printf '%s\n' "$rows" | while IFS="$TAB" read -r stamp scope project target _source; do
    printf '%-6s %-8s %-20s %s\n' "$scope" "$project" "$stamp" "$target"
  done
  exit 0
fi

if [ "$PULL" -eq 1 ]; then
  command -v git >/dev/null 2>&1 || die "缺少 git" 2
  git -C "$REPO_ROOT" rev-parse --is-inside-work-tree >/dev/null 2>&1 \
    || die "不是 git 仓库: $REPO_ROOT" 2
  if [ "$DRY_RUN" -eq 1 ]; then
    log "dry-run: git -C $REPO_ROOT pull --ff-only"
  else
    log "拉取最新代码: $REPO_ROOT"
    git -C "$REPO_ROOT" pull --ff-only || die "git pull --ff-only 失败；先处理本地改动或分叉" 3
  fi
fi

rows="$(registry_rows "$SKILLS_REGISTRY_FILE")"
if [ -z "$rows" ]; then
  die "没有安装记录: ${SKILLS_REGISTRY_FILE}；先运行 ./skills/install.sh" 1
fi

sync_fail=0
while IFS="$TAB" read -r _stamp scope project target _source; do
  [ -n "$target" ] || continue
  if ! sync_target "$target" "$scope" "$project"; then
    sync_fail=1
  fi
done <<EOF
$rows
EOF

if [ "$sync_fail" -ne 0 ]; then
  warn "部分目标同步失败，见上方日志"
  exit 1
fi
log "全部安装点同步完成。重启 Zed / DSH 会话后生效。"
