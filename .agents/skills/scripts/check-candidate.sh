#!/usr/bin/env bash
# 检查 temp/dev/test 中的 skill 候选；未完成的阶段应失败。
set -uo pipefail

MODULE_NAME="skills"
MODULE_DIR="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd -P)"
NAME=""
STAGE=""
FAIL_COUNT=0
WARN_COUNT=0

pass() { printf 'PASS  [%s] %s\n' "$MODULE_NAME" "$*"; }
warn() { printf 'WARN  [%s] %s\n' "$MODULE_NAME" "$*"; WARN_COUNT=$((WARN_COUNT + 1)); }
bad()  { printf 'FAIL  [%s] %s\n' "$MODULE_NAME" "$*"; FAIL_COUNT=$((FAIL_COUNT + 1)); }
die()  { printf '[%s] error: %s\n' "$MODULE_NAME" "$1" >&2; exit "${2:-1}"; }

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

frontmatter_value() {
  awk -v key="$2" '
    NR == 1 {
      if ($0 != "---") exit 1
      infm = 1
      next
    }
    infm && $0 == "---" { closed = 1; exit }
    infm && !found && index($0, key ":") == 1 {
      value = $0
      sub("^" key ":[[:space:]]*", "", value)
      found = 1
    }
    END {
      if (!closed || !found) exit 1
      print value
    }
  ' "$1"
}

clean_value() {
  printf '%s' "$1" | sed \
    -e 's/^[[:space:]]*//' \
    -e 's/[[:space:]]*$//' \
    -e 's/^"//' \
    -e 's/"$//' \
    -e "s/^'//" \
    -e "s/'$//"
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

check_placeholders() {
  local file="$1" label="$2"
  if [ ! -f "$file" ]; then
    bad "缺少 $label: ${file#"$MODULE_DIR"/}"
    return
  fi
  if grep -Eq '\{\{|<填写>|TODO' "$file"; then
    bad "$label 仍有占位符: ${file#"$MODULE_DIR"/}"
  else
    pass "$label 已完成"
  fi
}

check_necessity() {
  local candidate="$1" intent="$candidate/00-intent.md"
  local checked count label

  [ -f "$intent" ] || return 0

  if ! grep -q '^## 必要性判断' "$intent"; then
    bad "00-intent.md 缺少『## 必要性判断』段"
    return
  fi

  checked="$(grep -E '^- \[[xX]\] (新增 skill|更新现有 skill|并入项目文档 / 项目规则|放弃)' "$intent" || true)"
  count="$(printf '%s\n' "$checked" | grep -c . || true)"

  if [ "${count:-0}" -eq 0 ]; then
    bad "必要性判断未选择结论（只选一项：新增 skill / 更新现有 skill / 并入项目文档 / 放弃）"
    return
  fi
  if [ "$count" -gt 1 ]; then
    bad "必要性判断只能勾选一项，当前勾选 $count 项"
    return
  fi

  label="$(printf '%s\n' "$checked" | sed -e 's/^- \[[xX]\] //')"
  case "$label" in
    "新增 skill"*)
      pass "必要性判断结论: 新增 skill"
      ;;
    "更新现有 skill"*|"并入项目文档"*|"放弃"*)
      bad "必要性判断结论为『${label}』，不应创建或推进候选；请更新现有 skill、写入项目文档，或删除候选"
      ;;
    *)
      bad "必要性判断结论无法识别: ${label}（请使用模板中的固定选项）"
      ;;
  esac
}

check_necessity_approval() {
  local value="$1" stage="$2"

  if [ -z "$value" ]; then
    bad "STATE.md 缺少 necessity_approval（应先经用户确认必要性判断）"
    return
  fi

  case "$stage" in
    intent)
      case "$value" in
        pending)
          pass "必要性判断状态: pending（等待用户确认）"
          ;;
        approved)
          pass "必要性判断状态: approved（已确认）"
          ;;
        rejected)
          bad "用户已否决必要性判断；不要继续，删除候选或改走更新/文档路径"
          ;;
        *)
          bad "necessity_approval 值无效: ${value}（pending|approved|rejected）"
          ;;
      esac
      ;;
    *)
      case "$value" in
        approved)
          pass "必要性判断已经用户确认"
          ;;
        pending)
          bad "必要性判断尚未经用户确认；把 00-intent.md 的『必要性判断』交给用户，批准后将 STATE.md 的 necessity_approval 改为 approved"
          ;;
        rejected)
          bad "用户已否决必要性判断；不要继续，删除候选或改走更新/文档路径"
          ;;
        *)
          bad "necessity_approval 值无效: ${value}（pending|approved|rejected）"
          ;;
      esac
      ;;
  esac
}

check_draft() {
  local candidate="$1" draft="$candidate/draft/SKILL.md"
  local raw_name raw_desc name desc ref

  if [ ! -f "$draft" ]; then
    bad "缺少 draft/SKILL.md"
    return
  fi
  if grep -Eq '\{\{|<填写>|TODO' "$draft"; then
    bad "draft/SKILL.md 仍有占位符"
  else
    pass "draft/SKILL.md 无占位符"
  fi

  if raw_name="$(frontmatter_value "$draft" name)" && raw_desc="$(frontmatter_value "$draft" description)"; then
    name="$(clean_value "$raw_name")"
    desc="$(clean_value "$raw_desc")"
    if [ "$name" = "$NAME" ]; then
      pass "draft name 与候选名一致"
    else
      bad "draft name 与候选名不一致: $name"
    fi
    [ -n "$desc" ] && pass "draft description 非空" || bad "draft description 为空"
  else
    bad "draft/SKILL.md 缺少合法 frontmatter（需 name/description）"
  fi

  if grep -q '上位总纲.*dev-mode' "$draft"; then
    pass "draft 已声明上位总纲 dev-mode"
  else
    bad "draft 未声明上位总纲 dev-mode"
  fi

  for section in '适用范围' '不适用场景' '项目适配' '验证'; do
    if grep -q "^## $section" "$draft"; then
      pass "draft 包含章节: $section"
    else
      bad "draft 缺少章节: $section"
    fi
  done

  if grep -nE '/(home|Users|root)/[A-Za-z0-9._-]+' "$draft" >/dev/null 2>&1; then
    bad "draft 含写死用户目录"
  fi
  if grep -n 'nofar' "$draft" >/dev/null 2>&1; then
    bad "draft 仍含项目专用名称 nofar"
  fi

  while IFS= read -r ref; do
    [ -n "$ref" ] || continue
    if [ -f "$candidate/draft/$ref" ]; then
      pass "引用文件存在: $ref"
    else
      bad "引用文件不存在: $ref"
    fi
  done < <(grep -oE 'references/[A-Za-z0-9._/-]+\.md' "$draft" 2>/dev/null | sort -u)
}

usage() {
  cat <<'EOF'
Usage: check-candidate.sh <name> [--stage STAGE]

  <name>        候选名称
  --stage       指定要检查的阶段；默认读取 STATE.md 的 status
  -h, --help    显示帮助

各阶段都会校验 00-intent.md 的必要性判断，结论必须是“新增 skill”。
intent 之后需用户确认，STATE.md 的 necessity_approval 为 approved 才能进入 summary。
候选流程只服务新增 skill；调整已有 skill 请直接改正式目录，不要创建候选。
EOF
}

while [ $# -gt 0 ]; do
  case "$1" in
    --stage)
      shift; [ $# -gt 0 ] || { usage; exit 64; }; STAGE="$1" ;;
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
printf '%s\n' "$NAME" | grep -Eq '^[a-z0-9]+(-[a-z0-9]+)*$' || die "名称必须是 kebab-case: $NAME" 2

if ! candidate="$(locate_candidate "$NAME")"; then
  rc=$?
  [ "$rc" -eq 2 ] && die "候选在多个阶段目录中重复: $NAME" 2
  die "找不到候选: ${NAME}（先运行 new-skill.sh）" 2
fi

state="$candidate/STATE.md"
status=""
approval=""
location=""
necessity_approval=""
state_name=""
if [ ! -f "$state" ]; then
  bad "候选缺少 STATE.md: $candidate"
else
  status="$(state_value "$state" status)"
  approval="$(state_value "$state" approval)"
  location="$(state_value "$state" location)"
  necessity_approval="$(state_value "$state" necessity_approval)"
  state_name="$(state_value "$state" name)"
fi

if [ -z "$state_name" ]; then
  bad "STATE.md 缺少 name"
elif [ "$state_name" != "$NAME" ]; then
  bad "STATE.md 的 name 与候选名不一致: $state_name != $NAME"
else
  pass "STATE.name 与候选名一致"
fi

if [ -n "$STAGE" ]; then
  case "$STAGE" in
    intent|summary|optimize|habit-review|test|awaiting-confirmation|approved) ;;
    *) die "未知阶段: $STAGE" 64 ;;
  esac
  stage="$STAGE"
elif [ "$status" = "rejected" ]; then
  warn "候选已否决，不再推进: $NAME"
  printf '\n候选检查完成：FAIL=%s WARN=%s\n' "$FAIL_COUNT" "$WARN_COUNT"
  exit 0
else
  case "$status" in
    intent|summary|optimize|habit-review|test|awaiting-confirmation|approved) stage="$status" ;;
    *) die "STATE.md 的 status 无效或缺失: ${status:-<空>}" 3 ;;
  esac
fi

case "$stage" in
  intent|summary) expected_location="temp" ;;
  optimize|habit-review) expected_location="dev" ;;
  test|awaiting-confirmation|approved) expected_location="test" ;;
esac

if [ "$location" = "$expected_location" ]; then
  pass "阶段与目录一致: $stage / $location"
else
  bad "阶段与目录不一致: $stage 应在 ${expected_location}，实际 ${location:-<空>}"
fi

docs=""
case "$stage" in
  intent) docs="00-intent.md" ;;
  summary) docs="00-intent.md 10-summary.md" ;;
  optimize) docs="00-intent.md 10-summary.md 20-optimize-notes.md" ;;
  habit-review) docs="00-intent.md 10-summary.md 20-optimize-notes.md 30-habit-review.md" ;;
  test) docs="00-intent.md 10-summary.md 20-optimize-notes.md 30-habit-review.md 40-test-report.md" ;;
  awaiting-confirmation|approved) docs="00-intent.md 10-summary.md 20-optimize-notes.md 30-habit-review.md 40-test-report.md 50-confirmation.md" ;;
esac

for doc in $docs; do
  check_placeholders "$candidate/$doc" "$doc"
done

check_necessity "$candidate"
check_necessity_approval "$necessity_approval" "$stage"

case "$stage" in
  optimize|habit-review|test|awaiting-confirmation|approved)
    check_draft "$candidate"
    ;;
esac

if [ "$stage" = "approved" ] && [ "${approval:-}" != "approved" ]; then
  bad "STATUS 为 approved，但 approval 不是 approved"
fi

if [ "$stage" = "approved" ]; then
  confirmation="$candidate/50-confirmation.md"
  if [ -f "$confirmation" ]; then
    approved_boxes="$(grep -cE '^- \[[xX]\] 批准$' "$confirmation" || true)"
    rejected_boxes="$(grep -cE '^- \[[xX]\] (修改后重审|否决)$' "$confirmation" || true)"
    if [ "${approved_boxes:-0}" -eq 1 ] && [ "${rejected_boxes:-0}" -eq 0 ]; then
      pass "确认摘要已勾选批准"
    else
      bad "approved 阶段必须在 50-confirmation.md 中只勾选“批准”"
    fi
  fi
fi

printf '\n候选检查完成：FAIL=%s WARN=%s\n' "$FAIL_COUNT" "$WARN_COUNT"
[ "$FAIL_COUNT" -eq 0 ] || exit 3
exit 0
