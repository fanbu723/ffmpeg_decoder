#!/usr/bin/env bash
# 定稿候选：只接受 test 阶段且已批准的候选。
set -euo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
DRY_RUN=0
ASSUME_YES=0
DISCARD=0
KEEP_SEEN=0
NAME=""

usage() {
  cat <<'EOF'
Usage: promote-skill.sh <name> --yes [--discard|--keep-candidate] [--dry-run]

  <name>            候选名称
  --yes             确认定稿（必需，--dry-run 除外）
  --discard         定稿后删除候选（不归档）
  --keep-candidate  归档候选（默认行为；兼容别名）
  --dry-run         只检查并打印计划，不移动
  -h, --help        显示帮助

默认在定稿后归档 skills/test/<name>/ 到 skills/test/.archive/<name>-<timestamp>/。
EOF
}

log() { printf '[%s] %s\n' "$MODULE_NAME" "$*" >&2; }
die() { printf '[%s] error: %s\n' "$MODULE_NAME" "$1" >&2; exit "${2:-1}"; }

state_value() {
  awk -v key="$2" '
    index($0, key ":") == 1 {
      value = $0
      sub("^" key ":[[:space:]]*", "", value)
      print value
      exit
    }
  ' "$1"
}

locate_candidate() {
  local name="$1" stage hit=""
  for stage in temp dev test; do
    if [ -d "$MODULE_DIR/$stage/$name" ]; then
      [ -z "$hit" ] || return 2
      hit="$MODULE_DIR/$stage/$name"
    fi
  done
  [ -n "$hit" ] || return 1
  printf '%s\n' "$hit"
}

update_state() {
  local file="$1" loc="$2" status="$3" next="$4" date="$5"
  awk -v loc="$loc" -v status="$status" -v nxt="$next" -v date="$date" '
    /^location:/ { print "location: " loc; next }
    /^status:/ { print "status: " status; next }
    /^updated:/ { print "updated: " date; next }
    /^next:/ { print "next: " nxt; next }
    { print }
  ' "$file" >"$file.tmp"
  mv "$file.tmp" "$file"
}

while [ $# -gt 0 ]; do
  case "$1" in
    --yes) ASSUME_YES=1 ;;
    --discard) DISCARD=1 ;;
    --keep-candidate) KEEP_SEEN=1 ;;
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    -*) usage; exit 64 ;;
    *)
      [ -z "$NAME" ] || { usage; exit 64; }
      NAME="$1"
      ;;
  esac
  shift
done

[ -n "$NAME" ] || { usage; exit 64; }
if [ "$DISCARD" -eq 1 ] && [ "$KEEP_SEEN" -eq 1 ]; then
  die "--discard 与 --keep-candidate 不能同时使用" 64
fi
if [ "$ASSUME_YES" -ne 1 ] && [ "$DRY_RUN" -ne 1 ]; then
  die "拒绝定稿：需要 --yes" 2
fi
printf '%s\n' "$NAME" | grep -Eq '^[a-z0-9]+(-[a-z0-9]+)*$' || die "名称必须是 kebab-case: $NAME" 2

if ! candidate="$(locate_candidate "$NAME")"; then
  rc=$?
  [ "$rc" -eq 2 ] && die "候选在多个阶段目录中重复: $NAME" 2
  die "找不到候选: $NAME" 2
fi

current="$(basename "$(dirname "$candidate")")"
[ "$current" = "test" ] || die "只有 test 阶段的候选可以定稿，当前在 $current" 4

state="$candidate/STATE.md"
status="$(state_value "$state" status)"
approval="$(state_value "$state" approval)"
[ "$status" = "approved" ] || die "候选未批准: status=$status" 3
[ "$approval" = "approved" ] || die "候选未批准: approval=$approval" 3

log "最终检查: $NAME"
"$MODULE_DIR/scripts/check-candidate.sh" "$NAME" --stage approved || \
  die "最终检查未通过，拒绝定稿" 3

final="$MODULE_DIR/$NAME"
( [ -e "$final" ] || [ -L "$final" ] ) && die "正式目录已存在: ${final}（按更新现有 skill 处理）" 4

stamp="$(date +%Y%m%dT%H%M%S)"
archive_base="$MODULE_DIR/test/.archive/$NAME-$stamp"
archive="$archive_base"
suffix=1
while [ -e "$archive" ] || [ -L "$archive" ]; do
  archive="$archive_base.$suffix"
  suffix=$((suffix + 1))
done

if [ "$DRY_RUN" -eq 1 ]; then
  log "dry-run：将移动 $candidate/draft -> $final"
  if [ "$DISCARD" -eq 1 ]; then
    log "dry-run：将删除 $candidate"
  else
    log "dry-run：将归档 $candidate -> $archive"
  fi
  log "dry-run：将更新文档并运行 verify/check"
  exit 0
fi

mv "$candidate/draft" "$final"
if [ "$DISCARD" -eq 1 ]; then
  case "$candidate" in
    "$MODULE_DIR"/test/*) ;;
    *) die "候选路径异常，拒绝删除: $candidate" 3 ;;
  esac
  rm -rf "$candidate"
else
  mkdir -p "$MODULE_DIR/test/.archive"
  mv "$candidate" "$archive"
  update_state "$archive/STATE.md" "archive" "promoted" "更新 README，运行 verify/check，然后按需安装" "$(date +%Y-%m-%d)"
fi

log "已定稿: $final"
if [ "$DISCARD" -eq 1 ]; then
  log "已清理候选: $candidate"
else
  log "候选已归档: $archive"
fi
log "还需手工完成："
log "  1. 更新 skills/README.md 的 skill 表"
log "  2. 更新根 README.md 变更记录"
log "  3. 运行 ./skills/verify.sh 与 ./check.sh"
log "  4. 按需运行 ./install.sh skills"
