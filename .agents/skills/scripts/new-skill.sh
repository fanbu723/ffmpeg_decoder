#!/usr/bin/env bash
# 新建 skill 候选：只写入 skills/temp/<name>，不碰正式目录。
set -euo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
TEMPLATE_DIR="$MODULE_DIR/dev-mode/references/templates"
DRY_RUN=0
NAME=""

usage() {
  cat <<'EOF'
Usage: new-skill.sh <name> [--dry-run]

  <name>        kebab-case skill 名称
  --dry-run     只打印计划，不创建文件
  -h, --help    显示帮助

创建位置：skills/temp/<name>/。
先完成必要性判断（结论写进 00-intent.md）；只有“新增 skill”才进入后续流程。
调整已有 skill 不要创建候选：直接修改 skills/<name>/，跑 verify/check。
EOF
}

log() { printf '[%s] %s\n' "$MODULE_NAME" "$*" >&2; }
warn() { printf '[%s] warn: %s\n' "$MODULE_NAME" "$*" >&2; }
die() { printf '[%s] error: %s\n' "$MODULE_NAME" "$1" >&2; exit "${2:-1}"; }

necessity_reminder() {
  log "先做必要性判断（结论写进 00-intent.md）："
  log "  1. 现有 skill 是否已覆盖？"
  log "  2. 为什么不能更新现有 skill？"
  log "  3. 是否跨项目复用、稳定、成体系？"
  log "  4. 不新增的替代方案是什么？"
  log "只有结论为“新增 skill”才继续；否则不要创建或推进候选。"
  log "调整已有 skill：不要建候选，直接改 skills/<name>/ 并跑 verify/check。"
}

while [ $# -gt 0 ]; do
  case "$1" in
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
printf '%s\n' "$NAME" | grep -Eq '^[a-z0-9]+(-[a-z0-9]+)*$' || \
  die "名称必须是 kebab-case: $NAME" 2
case "$NAME" in
  temp|dev|test) die "名称是流程保留目录: $NAME" 2 ;;
esac

for existing in \
  "$MODULE_DIR/$NAME" \
  "$MODULE_DIR/temp/$NAME" \
  "$MODULE_DIR/dev/$NAME" \
  "$MODULE_DIR/test/$NAME"; do
  ( [ -e "$existing" ] || [ -L "$existing" ] ) && die "已存在，拒绝覆盖: $existing" 4
done

[ -d "$TEMPLATE_DIR" ] || die "缺少模板目录: $TEMPLATE_DIR" 2

for doc in 00-intent.md 10-summary.md 20-optimize-notes.md \
  30-habit-review.md 40-test-report.md 50-confirmation.md STATE.md; do
  [ -f "$TEMPLATE_DIR/$doc" ] || die "缺少模板: $TEMPLATE_DIR/$doc" 2
done
[ -f "$TEMPLATE_DIR/SKILL.md.tmpl" ] || die "缺少模板: $TEMPLATE_DIR/SKILL.md.tmpl" 2

candidate="$MODULE_DIR/temp/$NAME"
date_value="$(date +%Y-%m-%d)"

if [ "$DRY_RUN" -eq 1 ]; then
  necessity_reminder
  log "dry-run：将创建 $candidate"
  log "dry-run：将生成 00-intent.md、10-summary.md、STATE.md、draft/SKILL.md 等模板"
  log "下一步：填写 00-intent.md 的『必要性判断』，运行 check-candidate.sh $NAME --stage intent，然后交用户确认"
  exit 0
fi

mkdir -p "$candidate/draft/references" "$candidate/evidence"

render() {
  sed -e "s/{{NAME}}/$NAME/g" -e "s/{{DATE}}/$date_value/g" "$1" >"$2"
}

for doc in 00-intent.md 10-summary.md 20-optimize-notes.md \
  30-habit-review.md 40-test-report.md 50-confirmation.md STATE.md; do
  render "$TEMPLATE_DIR/$doc" "$candidate/$doc"
done
render "$TEMPLATE_DIR/SKILL.md.tmpl" "$candidate/draft/SKILL.md"

log "已创建候选: $candidate"
log "下一步：填写 00-intent.md 的『必要性判断』，运行 check-candidate.sh $NAME --stage intent"
log "通过后把判断结果交给用户确认；批准前只写 00-intent.md，不填写 10-summary.md（模板已生成）"
log "用户批准后：把 STATE.md 的 necessity_approval 改为 approved，再填写 10-summary.md"
log "结论不是“新增 skill”时：删除候选，改走更新现有 skill 或写入项目文档"
log "推进：./skills/scripts/advance-skill.sh $NAME dev"
