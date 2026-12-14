#!/usr/bin/env bash
# 推进候选：temp -> dev -> test；不能跳阶段。
set -euo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
DRY_RUN=0
NAME=""
NEXT=""

usage() {
  cat <<'EOF'
Usage: advance-skill.sh <name> <dev|test> [--dry-run]

  <name>        候选名称
  <dev|test>    目标阶段目录
  --dry-run     只检查并打印计划，不移动
  -h, --help    显示帮助
EOF
}

log() { printf '[%s] %s\n' "$MODULE_NAME" "$*" >&2; }
die() { printf '[%s] error: %s\n' "$MODULE_NAME" "$1" >&2; exit "${2:-1}"; }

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
    --dry-run) DRY_RUN=1 ;;
    -h|--help) usage; exit 0 ;;
    -*) usage; exit 64 ;;
    *)
      if [ -z "$NAME" ]; then
        NAME="$1"
      elif [ -z "$NEXT" ]; then
        NEXT="$1"
      else
        usage; exit 64
      fi
      ;;
  esac
  shift
done

[ -n "$NAME" ] && [ -n "$NEXT" ] || { usage; exit 64; }
printf '%s\n' "$NAME" | grep -Eq '^[a-z0-9]+(-[a-z0-9]+)*$' || die "名称必须是 kebab-case: $NAME" 2

case "$NEXT" in dev|test) ;; *) die "目标阶段只能是 dev 或 test: $NEXT" 64 ;; esac

if ! candidate="$(locate_candidate "$NAME")"; then
  rc=$?
  [ "$rc" -eq 2 ] && die "候选在多个阶段目录中重复: $NAME" 2
  die "找不到候选: $NAME" 2
fi

current="$(basename "$(dirname "$candidate")")"
case "$current:$NEXT" in
  temp:dev)
    gate="summary"
    new_status="optimize"
    next_action="填写 draft/SKILL.md、20-optimize-notes.md、30-habit-review.md"
    ;;
  dev:test)
    gate="habit-review"
    new_status="test"
    next_action="运行验证，填写 40-test-report.md 与 50-confirmation.md"
    ;;
  *)
    die "不允许的阶段流转: $current -> $NEXT" 4
    ;;
esac

target="$MODULE_DIR/$NEXT/$NAME"
( [ -e "$target" ] || [ -L "$target" ] ) && die "目标已存在: $target" 4

log "检查阶段: $gate"
"$MODULE_DIR/scripts/check-candidate.sh" "$NAME" --stage "$gate" || \
  die "阶段检查未通过，拒绝推进" 3

if [ "$DRY_RUN" -eq 1 ]; then
  log "dry-run：将移动 $candidate -> $target"
  log "dry-run：将 STATE 更新为 location=$NEXT status=$new_status"
  exit 0
fi

mkdir -p "$MODULE_DIR/$NEXT"
mv "$candidate" "$target"
update_state "$target/STATE.md" "$NEXT" "$new_status" "$next_action" "$(date +%Y-%m-%d)"

log "已推进: $candidate -> $target"
log "下一步：$next_action"
